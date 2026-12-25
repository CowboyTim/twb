#include "gpu/painter.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <list>
#include <optional>
#include <string>
#include <unordered_map>

#include "base/log.h"

#define VK_CHECK(call)                                        \
  do {                                                        \
    const VkResult vkResult = (call);                         \
    TWB_CHECK(vkResult == VK_SUCCESS) << #call " returned " << vkResult; \
  } while (0)

namespace twb::gpu {
namespace {

constexpr uint32_t kVertexShader[] =
#include "quad.vert.inc"
    ;
constexpr uint32_t kFragmentShader[] =
#include "quad.frag.inc"
    ;

constexpr VkFormat kCanvasFormat = VK_FORMAT_R8G8B8A8_UNORM;
constexpr uint32_t kMaxTextures = 16384;
constexpr int kMaxIdleFrames = 30;
constexpr VkShaderStageFlags kPushStages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
constexpr uint64_t kAcquireTimeoutNs = 100'000'000;
constexpr VkColorComponentFlags kAllChannels = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                               VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

VKAPI_ATTR VkBool32 VKAPI_CALL onValidation(VkDebugUtilsMessageSeverityFlagBitsEXT,
                                            VkDebugUtilsMessageTypeFlagsEXT,
                                            const VkDebugUtilsMessengerCallbackDataEXT* data,
                                            void*) {
  TWB_LOG(Fatal) << "Vulkan validation: " << data->pMessage;
  return VK_FALSE;
}

// Everything runs in lockstep: draw() waits for the previous frame before it
// touches shared resources, so none need more than one copy. Vulkan objects
// that live as long as the process are left to the driver to clean up.
class VulkanPainter final : public Painter {
 public:
  explicit VulkanPainter(const WindowHooks* window) {
    createInstance(window);
    if (window) {
      surface_ = window->createSurface(instance_);
      TWB_CHECK(surface_);
    }
    pickDevice();
    createDevice();
    createPipeline();
    const uint8_t white[4] = {255, 255, 255, 255};
    white_ = create(1, 1, TextureFormat::Rgba);
    update(white_, 0, 0, 1, 1, white);
  }

  ~VulkanPainter() override {
    vkDeviceWaitIdle(device_);
  }

  // ---- Textures ----

  TextureId create(uint32_t width, uint32_t height, TextureFormat format) override {
    Texture t;
    t.bytesPerPixel = format == TextureFormat::Rgba ? 4 : 1;
    t.image = makeImage(width, height,
                        format == TextureFormat::Rgba ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R8_UNORM,
                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                        // Smaller copies, so that photos look smooth when scaled down.
                        format == TextureFormat::Rgba ? std::bit_width(std::max(width, height)) : 1);
    t.width = width;
    t.height = height;

    t.set = makeSet(t.image.view);

    // New memory may hold another program's data; never show it.
    runNow([&](VkCommandBuffer cmd) {
      barrier(cmd, t.image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      const VkClearColorValue zero{};
      vkCmdClearColorImage(cmd, t.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &kWhole);
      barrier(cmd, t.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    });
    const TextureId id = nextTexture_++;
    textures_.emplace(id, t);
    return id;
  }

  void update(TextureId id, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
              std::span<const uint8_t> pixels) override {
    const Texture& t = textures_.at(id);
    TWB_CHECK(pixels.size() == size_t{width} * height * t.bytesPerPixel);
    waitForFrame();
    reserve(staging_, pixels.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    std::memcpy(staging_.mapped, pixels.data(), pixels.size());
    runNow([&](VkCommandBuffer cmd) {
      barrier(cmd, t.image.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      VkBufferImageCopy copy{};
      copy.imageSubresource = kLayer;
      copy.imageOffset = {static_cast<int32_t>(x), static_cast<int32_t>(y), 0};
      copy.imageExtent = {width, height, 1};
      vkCmdCopyBufferToImage(cmd, staging_.buffer, t.image.image,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
      scaleDown(cmd, t);
      barrier(cmd, t.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    });
  }

  void destroy(TextureId id) override {
    const auto it = textures_.find(id);
    TWB_CHECK(it != textures_.end());
    waitForFrame();
    vkFreeDescriptorSets(device_, descriptorPool_, 1, &it->second.set);
    freeImage(it->second.image);
    textures_.erase(it);
  }

  // ---- Painter ----

  void draw(uint32_t width, uint32_t height, const DrawList& list) override {
    if (width == 0 || height == 0) return;
    waitForFrame();
    if (width != width_ || height != height_) {
      freeSurface(canvas_);
      canvas_ = makeSurface(width, height);
      width_ = width;
      height_ = height;
    }
    findTargets(list);
    const size_t bytes = list.quads.size() * sizeof(Quad);
    if (bytes) {
      reserve(vertices_, bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
      std::memcpy(vertices_.mapped, list.quads.data(), bytes);
    }
    storeData(list);

    uint32_t swapIndex = 0;
    const bool present = surface_ && acquire(swapIndex);

    begin(frameCommands_);
    recordPasses(frameCommands_, list);
    if (present) recordCopyToWindow(frameCommands_, swapchain_.images[swapIndex]);
    VK_CHECK(vkEndCommandBuffer(frameCommands_));

    VkCommandBufferSubmitInfo commands{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    commands.commandBuffer = frameCommands_;
    VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    wait.semaphore = acquired_;
    wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkSemaphoreSubmitInfo signal = wait;
    VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submit.commandBufferInfoCount = 1;
    submit.pCommandBufferInfos = &commands;
    if (present) {
      signal.semaphore = swapchain_.rendered[swapIndex];
      submit.waitSemaphoreInfoCount = submit.signalSemaphoreInfoCount = 1;
      submit.pWaitSemaphoreInfos = &wait;
      submit.pSignalSemaphoreInfos = &signal;
    }
    VK_CHECK(vkQueueSubmit2(queue_, 1, &submit, frameFence_));
    framePending_ = true;

    if (present) {
      VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
      info.waitSemaphoreCount = 1;
      info.pWaitSemaphores = &swapchain_.rendered[swapIndex];
      info.swapchainCount = 1;
      info.pSwapchains = &swapchain_.handle;
      info.pImageIndices = &swapIndex;
      const VkResult r = vkQueuePresentKHR(queue_, &info);
      if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) {
        swapchain_.stale = true;
      } else {
        VK_CHECK(r);
      }
    }
  }

  std::vector<uint8_t> readback(uint32_t& width, uint32_t& height) override {
    width = width_;
    height = height_;
    if (width_ == 0) return {};
    waitForFrame();
    const size_t size = size_t{width_} * height_ * 4;
    reserve(staging_, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    runNow([&](VkCommandBuffer cmd) {
      // draw() leaves the canvas ready to be copied from.
      VkBufferImageCopy copy{};
      copy.imageSubresource = kLayer;
      copy.imageExtent = {width_, height_, 1};
      vkCmdCopyImageToBuffer(cmd, canvas_.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             staging_.buffer, 1, &copy);
      VkMemoryBarrier2 toHost{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
      toHost.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
      toHost.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
      toHost.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
      toHost.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
      VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
      dep.memoryBarrierCount = 1;
      dep.pMemoryBarriers = &toHost;
      vkCmdPipelineBarrier2(cmd, &dep);
    });
    const auto* p = static_cast<const uint8_t*>(staging_.mapped);
    return {p, p + size};
  }

 private:
  static constexpr VkImageSubresourceRange kWhole{VK_IMAGE_ASPECT_COLOR_BIT, 0,
                                                  VK_REMAINING_MIP_LEVELS, 0, 1};
  static constexpr VkImageSubresourceLayers kLayer{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};

  struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint32_t levels = 1;
  };
  struct Texture {
    Image image;
    VkDescriptorSet set = VK_NULL_HANDLE;
    uint32_t bytesPerPixel = 4;
    uint32_t width = 0, height = 0;
  };
  // Something that is drawn into, and then used like a texture.
  struct Surface {
    Image image;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t width = 0, height = 0;
    int idleFrames = 0;
  };
  struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkBufferUsageFlags usage = 0;
    size_t size = 0;
    void* mapped = nullptr;
  };
  struct Swapchain {
    VkSwapchainKHR handle = VK_NULL_HANDLE;
    std::vector<VkImage> images;
    std::vector<VkSemaphore> rendered;  // one per image, as presents overlap
    uint32_t width = 0, height = 0;
    bool stale = true;
  };

  // ---- Setup ----

  void createInstance(const WindowHooks* window) {
    std::vector<const char*> extensions;
    std::vector<const char*> layers;
    if (window) extensions = window->extensions;
    // Any validation message ends the process, so tests cannot miss one.
    const bool validate = std::getenv("TWB_VULKAN_VALIDATION") != nullptr;
    if (validate) {
      extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
      layers.push_back("VK_LAYER_KHRONOS_validation");
    }
    VkDebugUtilsMessengerCreateInfoEXT debug{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    debug.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    debug.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
    debug.pfnUserCallback = onValidation;

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "TWB";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pNext = validate ? &debug : nullptr;
    info.pApplicationInfo = &app;
    info.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
    info.ppEnabledExtensionNames = extensions.data();
    info.enabledLayerCount = static_cast<uint32_t>(layers.size());
    info.ppEnabledLayerNames = layers.data();
    VK_CHECK(vkCreateInstance(&info, nullptr, &instance_));

    if (validate) {
      const auto createMessenger = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
          vkGetInstanceProcAddr(instance_, "vkCreateDebugUtilsMessengerEXT"));
      VkDebugUtilsMessengerEXT messenger;
      VK_CHECK(createMessenger(instance_, &debug, nullptr, &messenger));
    }
  }

  // Finds a queue family that can draw, and present if there is a window.
  std::optional<uint32_t> findQueueFamily(VkPhysicalDevice device) const {
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, families.data());
    for (uint32_t i = 0; i < count; ++i) {
      if (!(families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
      VkBool32 canPresent = VK_TRUE;
      if (surface_) vkGetPhysicalDeviceSurfaceSupportKHR(device, i, surface_, &canPresent);
      if (canPresent) return i;
    }
    return std::nullopt;
  }

  void pickDevice() {
    uint32_t count = 0;
    VK_CHECK(vkEnumeratePhysicalDevices(instance_, &count, nullptr));
    std::vector<VkPhysicalDevice> devices(count);
    if (count) VK_CHECK(vkEnumeratePhysicalDevices(instance_, &count, devices.data()));
    int best = -1;
    for (const VkPhysicalDevice d : devices) {
      VkPhysicalDeviceProperties p;
      vkGetPhysicalDeviceProperties(d, &p);
      const auto family = findQueueFamily(d);
      if (p.apiVersion < VK_API_VERSION_1_3 || !family) continue;
      // Integrated first: ample for this work, and it saves power.
      const int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 3
                        : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2
                        : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU          ? 0
                                                                               : 1;
      if (score <= best) continue;
      best = score;
      physical_ = d;
      queueFamily_ = *family;
      deviceName_ = p.deviceName;
    }
    TWB_CHECK(best >= 0) << "no usable device with Vulkan 1.3 among " << count;
    TWB_LOG(Info) << "drawing with " << deviceName_;
    vkGetPhysicalDeviceMemoryProperties(physical_, &memory_);
  }

  void createDevice() {
    const float priority = 1;
    VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queue.queueFamilyIndex = queueFamily_;
    queue.queueCount = 1;
    queue.pQueuePriorities = &priority;
    VkPhysicalDeviceVulkan13Features features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    features.dynamicRendering = VK_TRUE;
    features.synchronization2 = VK_TRUE;
    const char* swapchain = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    info.pNext = &features;
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queue;
    info.enabledExtensionCount = surface_ ? 1 : 0;
    info.ppEnabledExtensionNames = &swapchain;
    VK_CHECK(vkCreateDevice(physical_, &info, nullptr, &device_));
    vkGetDeviceQueue(device_, queueFamily_, 0, &queue_);

    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = queueFamily_;
    VK_CHECK(vkCreateCommandPool(device_, &pool, nullptr, &commandPool_));
    VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = commandPool_;
    alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc.commandBufferCount = 1;
    VK_CHECK(vkAllocateCommandBuffers(device_, &alloc, &frameCommands_));
    VK_CHECK(vkAllocateCommandBuffers(device_, &alloc, &uploadCommands_));

    const VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK_CHECK(vkCreateFence(device_, &fence, nullptr, &frameFence_));
    acquired_ = makeSemaphore();
  }

  void createPipeline() {
    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.magFilter = sampler.minFilter = VK_FILTER_LINEAR;
    sampler.addressModeU = sampler.addressModeV = sampler.addressModeW =
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sampler.maxLod = VK_LOD_CLAMP_NONE;
    VK_CHECK(vkCreateSampler(device_, &sampler, nullptr, &sampler_));

    VkDescriptorSetLayoutBinding binding{};
    binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    setInfo.bindingCount = 1;
    setInfo.pBindings = &binding;
    VK_CHECK(vkCreateDescriptorSetLayout(device_, &setInfo, nullptr, &setLayout_));
    binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    binding.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    VK_CHECK(vkCreateDescriptorSetLayout(device_, &setInfo, nullptr, &dataLayout_));

    const std::array<VkDescriptorPoolSize, 2> poolSizes{{{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kMaxTextures},
                                                         {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}}};
    VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    pool.maxSets = kMaxTextures + 1;
    pool.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
    pool.pPoolSizes = poolSizes.data();
    VK_CHECK(vkCreateDescriptorPool(device_, &pool, nullptr, &descriptorPool_));
    dataSet_ = allocateSet(dataLayout_);

    const std::array<VkDescriptorSetLayout, 3> sets{setLayout_, setLayout_, dataLayout_};
    const VkPushConstantRange push{kPushStages, 0, 4 * sizeof(float)};
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = static_cast<uint32_t>(sets.size());
    layout.pSetLayouts = sets.data();
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &push;
    VK_CHECK(vkCreatePipelineLayout(device_, &layout, nullptr, &pipelineLayout_));

    const auto shader = [&](std::span<const uint32_t> code) {
      VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      info.codeSize = code.size_bytes();
      info.pCode = code.data();
      VkShaderModule module;
      VK_CHECK(vkCreateShaderModule(device_, &info, nullptr, &module));
      return module;
    };
    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = shader(kVertexShader);
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = shader(kFragmentShader);
    stages[0].pName = stages[1].pName = "main";

    const VkVertexInputBindingDescription stride{0, sizeof(Quad), VK_VERTEX_INPUT_RATE_INSTANCE};
    const std::array<VkVertexInputAttributeDescription, 9> attributes{{
        {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Quad, rect)},
        {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Quad, uv)},
        {2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Quad, clip)},
        {3, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(Quad, color)},
        {4, 0, VK_FORMAT_R32_UINT, offsetof(Quad, kind)},
        {5, 0, VK_FORMAT_R32_UINT, offsetof(Quad, transform)},
        {6, 0, VK_FORMAT_R32_UINT, offsetof(Quad, shape)},
        {7, 0, VK_FORMAT_R32_UINT, offsetof(Quad, paint)},
        {8, 0, VK_FORMAT_R32_UINT, offsetof(Quad, clips)},
    }};
    VkPipelineVertexInputStateCreateInfo vertex{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertex.vertexBindingDescriptionCount = 1;
    vertex.pVertexBindingDescriptions = &stride;
    vertex.vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size());
    vertex.pVertexAttributeDescriptions = attributes.data();

    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState blend{};
    blend.blendEnable = VK_TRUE;  // premultiplied "over"
    blend.srcColorBlendFactor = blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    blend.dstColorBlendFactor = blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend.colorWriteMask = kAllChannels;
    VkPipelineColorBlendStateCreateInfo blending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blending.attachmentCount = 1;
    blending.pAttachments = &blend;
    const std::array<VkDynamicState, 2> dynamicStates{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = static_cast<uint32_t>(dynamicStates.size());
    dynamic.pDynamicStates = dynamicStates.data();
    VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &kCanvasFormat;

    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.pNext = &rendering;
    info.stageCount = static_cast<uint32_t>(stages.size());
    info.pStages = stages.data();
    info.pVertexInputState = &vertex;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &multisample;
    info.pColorBlendState = &blending;
    info.pDynamicState = &dynamic;
    info.layout = pipelineLayout_;
    // In the order of Mixing.
    VK_CHECK(vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &info, nullptr, &pipelines_[0]));
    blend.blendEnable = VK_FALSE;
    VK_CHECK(vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &info, nullptr, &pipelines_[1]));
    blend.blendEnable = VK_TRUE;  // keeps as much as the source is opaque
    blend.srcColorBlendFactor = blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    blend.dstColorBlendFactor = blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    VK_CHECK(vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &info, nullptr, &pipelines_[2]));
    for (const auto& stage : stages) vkDestroyShaderModule(device_, stage.module, nullptr);
  }

  // ---- Memory ----

  VkDeviceMemory allocate(const VkMemoryRequirements& need, VkMemoryPropertyFlags wanted) {
    for (uint32_t i = 0; i < memory_.memoryTypeCount; ++i) {
      if (!(need.memoryTypeBits & (1u << i)) ||
          (memory_.memoryTypes[i].propertyFlags & wanted) != wanted) {
        continue;
      }
      VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      info.allocationSize = need.size;
      info.memoryTypeIndex = i;
      VkDeviceMemory memory;
      VK_CHECK(vkAllocateMemory(device_, &info, nullptr, &memory));
      return memory;
    }
    TWB_LOG(Fatal) << "no memory type with properties " << wanted;
    return VK_NULL_HANDLE;
  }

  Image makeImage(uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage,
                  uint32_t levels = 1) {
    Image out;
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {width, height, 1};
    info.mipLevels = levels;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.usage = usage;
    VK_CHECK(vkCreateImage(device_, &info, nullptr, &out.image));
    VkMemoryRequirements need;
    vkGetImageMemoryRequirements(device_, out.image, &need);
    out.memory = allocate(need, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK_CHECK(vkBindImageMemory(device_, out.image, out.memory, 0));
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = out.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    view.subresourceRange = kWhole;
    VK_CHECK(vkCreateImageView(device_, &view, nullptr, &out.view));
    out.levels = levels;
    return out;
  }

  void freeImage(Image& i) {
    vkDestroyImageView(device_, i.view, nullptr);
    vkDestroyImage(device_, i.image, nullptr);
    vkFreeMemory(device_, i.memory, nullptr);
    i = {};
  }

  VkDescriptorSet allocateSet(VkDescriptorSetLayout layout) {
    VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc.descriptorPool = descriptorPool_;
    alloc.descriptorSetCount = 1;
    alloc.pSetLayouts = &layout;
    VkDescriptorSet set;
    VK_CHECK(vkAllocateDescriptorSets(device_, &alloc, &set));
    return set;
  }

  VkDescriptorSet makeSet(VkImageView view) {
    const VkDescriptorSet set = allocateSet(setLayout_);
    const VkDescriptorImageInfo info{sampler_, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = set;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &info;
    vkUpdateDescriptorSets(device_, 1, &write, 0, nullptr);
    return set;
  }

  Surface makeSurface(uint32_t width, uint32_t height) {
    Surface s;
    s.image = makeImage(width, height, kCanvasFormat,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    s.set = makeSet(s.image.view);
    s.width = width;
    s.height = height;
    return s;
  }

  void freeSurface(Surface& s) {
    if (s.set) vkFreeDescriptorSets(device_, descriptorPool_, 1, &s.set);
    freeImage(s.image);
    s = {};
  }

  // Picks surfaces for the targets of a frame, and forgets those without use.
  void findTargets(const DrawList& list) {
    inUse_.clear();
    for (Surface& s : targets_) ++s.idleFrames;
    for (const Target& t : list.targets) {
      auto it = std::find_if(targets_.begin(), targets_.end(), [&](const Surface& s) {
        return s.idleFrames > 0 && s.width == t.width && s.height == t.height;
      });
      if (it == targets_.end()) {
        targets_.push_back(makeSurface(t.width, t.height));
        it = std::prev(targets_.end());
      }
      it->idleFrames = 0;
      inUse_.push_back(&*it);
    }
    for (auto it = targets_.begin(); it != targets_.end();) {
      if (it->idleFrames <= kMaxIdleFrames) {
        ++it;
        continue;
      }
      freeSurface(*it);
      it = targets_.erase(it);
    }
  }

  void storeData(const DrawList& list) {
    const size_t bytes = std::max<size_t>(1, list.data.size()) * sizeof(Vec4);
    const VkBuffer before = data_.buffer;
    reserve(data_, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    if (!list.data.empty()) std::memcpy(data_.mapped, list.data.data(), bytes);
    if (data_.buffer == before) return;
    const VkDescriptorBufferInfo info{data_.buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = dataSet_;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo = &info;
    vkUpdateDescriptorSets(device_, 1, &write, 0, nullptr);
  }

  // Makes the buffer large enough. Its contents are lost, and the GPU must be
  // done with it.
  void reserve(Buffer& b, size_t size, VkBufferUsageFlags usage) {
    if (b.size >= size && (b.usage & usage) == usage) return;
    vkDestroyBuffer(device_, b.buffer, nullptr);
    vkFreeMemory(device_, b.memory, nullptr);  // also unmaps
    b.size = std::max(size, std::max<size_t>(b.size, 64 * 1024));
    b.usage |= usage;
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = b.size;
    info.usage = b.usage;
    VK_CHECK(vkCreateBuffer(device_, &info, nullptr, &b.buffer));
    VkMemoryRequirements need;
    vkGetBufferMemoryRequirements(device_, b.buffer, &need);
    b.memory = allocate(need, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK_CHECK(vkBindBufferMemory(device_, b.buffer, b.memory, 0));
    VK_CHECK(vkMapMemory(device_, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped));
  }

  // ---- Commands ----

  VkSemaphore makeSemaphore() {
    const VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore s;
    VK_CHECK(vkCreateSemaphore(device_, &info, nullptr, &s));
    return s;
  }

  static void begin(VkCommandBuffer cmd) {
    VkCommandBufferBeginInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(cmd, &info));
  }

  void waitForFrame() {
    if (!framePending_) return;
    VK_CHECK(vkWaitForFences(device_, 1, &frameFence_, VK_TRUE, UINT64_MAX));
    VK_CHECK(vkResetFences(device_, 1, &frameFence_));
    framePending_ = false;
  }

  template <typename Record>
  void runNow(Record record) {
    begin(uploadCommands_);
    record(uploadCommands_);
    VK_CHECK(vkEndCommandBuffer(uploadCommands_));
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &uploadCommands_;
    VK_CHECK(vkQueueSubmit(queue_, 1, &submit, VK_NULL_HANDLE));
    VK_CHECK(vkQueueWaitIdle(queue_));
  }

  // Fills every level but the first. All are in the layout for being written to.
  static void scaleDown(VkCommandBuffer cmd, const Texture& t) {
    const auto size = [](uint32_t full, uint32_t level) {
      return static_cast<int32_t>(std::max(1u, full >> level));
    };
    for (uint32_t level = 1; level < t.image.levels; ++level) {
      const VkImageSubresourceRange from{VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 1, 0, 1};
      barrier(cmd, t.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, from);
      VkImageBlit blit{};
      blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 0, 1};
      blit.srcOffsets[1] = {size(t.width, level - 1), size(t.height, level - 1), 1};
      blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1};
      blit.dstOffsets[1] = {size(t.width, level), size(t.height, level), 1};
      vkCmdBlitImage(cmd, t.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.image.image,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
      barrier(cmd, t.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, from);
    }
  }

  // A full barrier. There are only a handful per frame.
  static void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                      const VkImageSubresourceRange& range = kWhole) {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = range;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &dep);
  }

  Surface& surface(uint32_t target) { return target == Pass::kCanvas ? canvas_ : *inUse_.at(target); }

  void change(VkCommandBuffer cmd, Surface& s, VkImageLayout to) {
    if (s.layout == to) return;
    barrier(cmd, s.image.image, s.layout, to);
    s.layout = to;
  }

  VkDescriptorSet setOf(TextureId id) {
    if (id == 0) return textures_.at(white_).set;
    return id & kTargetBit ? surface(id == Pass::kCanvas ? id : id & ~kTargetBit).set : textures_.at(id).set;
  }

  void recordPasses(VkCommandBuffer cmd, const DrawList& list) {
    canvas_.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    for (const Pass& pass : list.passes) {
      if (pass.count == 0 && !pass.clears) continue;
      Surface& s = surface(pass.target);
      const auto batches = std::span(list.batches).subspan(pass.first, pass.count);
      for (const Batch& b : batches) {
        for (const TextureId id : {b.texture, b.backdrop}) {
          if (!(id & kTargetBit)) continue;
          Surface& from = surface(id == Pass::kCanvas ? id : id & ~kTargetBit);
          TWB_CHECK(&from != &s) << "a pass that reads what it draws";
          change(cmd, from, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
      }
      if (pass.clears) s.layout = VK_IMAGE_LAYOUT_UNDEFINED;
      if (s.layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
        barrier(cmd, s.image.image, s.layout, s.layout);  // after what was drawn before
      } else {
        change(cmd, s, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      }
      recordPass(cmd, pass, s, batches);
    }
    change(cmd, canvas_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
  }

  void recordPass(VkCommandBuffer cmd, const Pass& pass, const Surface& s, std::span<const Batch> batches) {
    VkRenderingAttachmentInfo target{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    target.imageView = s.image.view;
    target.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    target.loadOp = pass.clears ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    target.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    if (pass.target == Pass::kCanvas) target.clearValue.color = {{1, 1, 1, 1}};
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea.extent = {s.width, s.height};
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &target;
    vkCmdBeginRendering(cmd, &rendering);
    if (!batches.empty()) {
      const float push[4] = {pass.x, pass.y, static_cast<float>(s.width), static_cast<float>(s.height)};
      const VkViewport viewport{0, 0, push[2], push[3], 0, 1};
      const VkRect2D scissor{{0, 0}, {s.width, s.height}};
      const VkDeviceSize offset = 0;
      vkCmdSetViewport(cmd, 0, 1, &viewport);
      vkCmdSetScissor(cmd, 0, 1, &scissor);
      vkCmdPushConstants(cmd, pipelineLayout_, kPushStages, 0, sizeof push, push);
      vkCmdBindVertexBuffers(cmd, 0, 1, &vertices_.buffer, &offset);
      std::optional<Mixing> mixing;
      for (const Batch& b : batches) {
        if (mixing != b.mixing) {
          mixing = b.mixing;
          vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_[static_cast<size_t>(b.mixing)]);
        }
        const std::array<VkDescriptorSet, 3> sets{setOf(b.texture), setOf(b.backdrop), dataSet_};
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout_, 0,
                                static_cast<uint32_t>(sets.size()), sets.data(), 0, nullptr);
        vkCmdDraw(cmd, 4, b.count, 0, b.first);
      }
    }
    vkCmdEndRendering(cmd);
  }

  // ---- Window ----

  bool acquire(uint32_t& index) {
    for (int attempt = 0; attempt < 3; ++attempt) {
      if ((swapchain_.stale || swapchain_.width != width_ || swapchain_.height != height_) &&
          !createSwapchain()) {
        return false;
      }
      const VkResult r = vkAcquireNextImageKHR(device_, swapchain_.handle, kAcquireTimeoutNs, acquired_,
                                               VK_NULL_HANDLE, &index);
      if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) return true;
      // Some systems hand out no images for a hidden window. It is drawn again
      // when it becomes visible.
      if (r == VK_TIMEOUT) return false;
      TWB_CHECK(r == VK_ERROR_OUT_OF_DATE_KHR) << "acquire returned " << r;
      swapchain_.stale = true;
    }
    return false;  // still resizing; a later frame will succeed
  }

  bool createSwapchain() {
    vkDeviceWaitIdle(device_);
    VkSurfaceCapabilitiesKHR caps;
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_, surface_, &caps));
    if (caps.maxImageExtent.width == 0 || caps.maxImageExtent.height == 0) return false;  // minimised

    uint32_t count = 0;
    VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, surface_, &count, nullptr));
    std::vector<VkSurfaceFormatKHR> formats(count);
    VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, surface_, &count, formats.data()));
    TWB_CHECK(count > 0);
    // Colours are already in sRGB, so an _SRGB format would convert them twice.
    const auto format = std::find_if(formats.begin(), formats.end(), [](const VkSurfaceFormatKHR& f) {
      return f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM;
    });
    TWB_CHECK(format != formats.end()) << "no 8-bit UNORM window format";

    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface = surface_;
    info.minImageCount = std::max(caps.minImageCount, 2u);
    if (caps.maxImageCount) info.minImageCount = std::min(info.minImageCount, caps.maxImageCount);
    info.imageFormat = format->format;
    info.imageColorSpace = format->colorSpace;
    info.imageExtent = {std::clamp(width_, caps.minImageExtent.width, caps.maxImageExtent.width),
                        std::clamp(height_, caps.minImageExtent.height, caps.maxImageExtent.height)};
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.preTransform = caps.currentTransform;
    info.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                              ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                              : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    info.clipped = VK_TRUE;
    info.oldSwapchain = swapchain_.handle;
    VkSwapchainKHR handle;
    VK_CHECK(vkCreateSwapchainKHR(device_, &info, nullptr, &handle));

    vkDestroySwapchainKHR(device_, swapchain_.handle, nullptr);
    for (const VkSemaphore s : swapchain_.rendered) vkDestroySemaphore(device_, s, nullptr);
    swapchain_ = {};
    swapchain_.handle = handle;
    VK_CHECK(vkGetSwapchainImagesKHR(device_, handle, &count, nullptr));
    swapchain_.images.resize(count);
    VK_CHECK(vkGetSwapchainImagesKHR(device_, handle, &count, swapchain_.images.data()));
    for (uint32_t i = 0; i < count; ++i) swapchain_.rendered.push_back(makeSemaphore());
    swapchain_.width = width_;
    swapchain_.height = height_;
    swapchainExtent_ = info.imageExtent;
    swapchain_.stale = false;
    return true;
  }

  void recordCopyToWindow(VkCommandBuffer cmd, VkImage image) {
    barrier(cmd, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    // A blit converts between channel orders, which a copy does not. The
    // extents differ only for a moment while the window is being resized.
    const auto w = static_cast<int32_t>(std::min(width_, swapchainExtent_.width));
    const auto h = static_cast<int32_t>(std::min(height_, swapchainExtent_.height));
    VkImageBlit blit{};
    blit.srcSubresource = blit.dstSubresource = kLayer;
    blit.srcOffsets[1] = blit.dstOffsets[1] = {w, h, 1};
    vkCmdBlitImage(cmd, canvas_.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
    barrier(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
  }

  VkInstance instance_ = VK_NULL_HANDLE;
  VkSurfaceKHR surface_ = VK_NULL_HANDLE;
  VkPhysicalDevice physical_ = VK_NULL_HANDLE;
  VkPhysicalDeviceMemoryProperties memory_{};
  std::string deviceName_;
  uint32_t queueFamily_ = 0;
  VkDevice device_ = VK_NULL_HANDLE;
  VkQueue queue_ = VK_NULL_HANDLE;

  VkCommandPool commandPool_ = VK_NULL_HANDLE;
  VkCommandBuffer frameCommands_ = VK_NULL_HANDLE;
  VkCommandBuffer uploadCommands_ = VK_NULL_HANDLE;
  VkFence frameFence_ = VK_NULL_HANDLE;
  VkSemaphore acquired_ = VK_NULL_HANDLE;
  bool framePending_ = false;

  VkSampler sampler_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
  VkDescriptorPool descriptorPool_ = VK_NULL_HANDLE;
  VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
  VkPipeline pipelines_[3] = {};
  VkDescriptorSetLayout dataLayout_ = VK_NULL_HANDLE;
  VkDescriptorSet dataSet_ = VK_NULL_HANDLE;

  Buffer staging_, vertices_, data_;
  Surface canvas_;
  std::list<Surface> targets_;     // kept for later frames
  std::vector<Surface*> inUse_;    // those of this frame, by their index
  uint32_t width_ = 0, height_ = 0;
  Swapchain swapchain_;
  VkExtent2D swapchainExtent_{};

  std::unordered_map<TextureId, Texture> textures_;
  TextureId nextTexture_ = 1;
  TextureId white_ = 0;
};

}  // namespace

std::unique_ptr<Painter> Painter::open(const WindowHooks* window) {
  return std::make_unique<VulkanPainter>(window);
}

}  // namespace twb::gpu
