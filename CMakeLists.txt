cmake_minimum_required(VERSION 3.28)
project(twb VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(TWB_SANITIZE "Build with AddressSanitizer and UBSan" OFF)
option(TWB_FUZZ "Build fuzz targets with libFuzzer (needs Clang)" OFF)
option(TWB_WERROR "Treat warnings as errors" ON)
set(TWB_DEPS "${CMAKE_SOURCE_DIR}/.deps/prefix" CACHE PATH "Prefix built from third_party/")

if(NOT EXISTS "${TWB_DEPS}/lib/libcurl.a")
  message(FATAL_ERROR "Dependencies not found in ${TWB_DEPS}. Build them first:\n"
    "  cmake -S third_party -B .deps/build -G Ninja && cmake --build .deps/build")
endif()

# Flags for all TWB code.
add_library(twb_flags INTERFACE)
target_include_directories(twb_flags INTERFACE src)
target_compile_options(twb_flags INTERFACE
  -Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor -Wno-missing-field-initializers $<$<BOOL:${TWB_WERROR}>:-Werror>
  -fno-exceptions -fstack-protector-strong
  $<$<AND:$<CONFIG:Release,RelWithDebInfo>,$<NOT:$<BOOL:${TWB_SANITIZE}>>>:-U_FORTIFY_SOURCE;-D_FORTIFY_SOURCE=2>)
# Bounds checks in span, vector and string_view, in every build type.
target_compile_definitions(twb_flags INTERFACE _GLIBCXX_ASSERTIONS)
target_link_options(twb_flags INTERFACE -Wl,-z,relro,-z,now)
if(TWB_SANITIZE OR TWB_FUZZ)
  # UBSan's vptr check needs RTTI, which TWB does not use.
  set(san -fsanitize=address,undefined -fno-sanitize=vptr -fno-sanitize-recover=all
    -fno-omit-frame-pointer)
  target_compile_options(twb_flags INTERFACE ${san})
  target_link_options(twb_flags INTERFACE ${san})
endif()
target_compile_options(twb_flags INTERFACE -fno-rtti)
if(TWB_FUZZ)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES Clang)
    message(FATAL_ERROR "TWB_FUZZ needs Clang")
  endif()
  target_compile_options(twb_flags INTERFACE -fsanitize=fuzzer-no-link)
endif()

find_package(Threads REQUIRED)
add_library(curl INTERFACE)
target_include_directories(curl SYSTEM INTERFACE "${TWB_DEPS}/include")
target_compile_definitions(curl INTERFACE CURL_STATICLIB)
# Static archives, dependents first.
foreach(lib curl ngtcp2_crypto_ossl ngtcp2 nghttp3 nghttp2 ssl crypto brotlidec brotlicommon
    zstd z)
  target_link_libraries(curl INTERFACE "${TWB_DEPS}/lib/lib${lib}.a")
endforeach()
target_link_libraries(curl INTERFACE Threads::Threads ${CMAKE_DL_LIBS})

add_library(twb_base STATIC src/base/event_loop.cc src/base/log.cc src/base/strings.cc)
target_link_libraries(twb_base PUBLIC twb_flags Threads::Threads)

add_library(twb_ipc STATIC src/ipc/channel.cc src/ipc/shared_blob.cc)
target_link_libraries(twb_ipc PUBLIC twb_base)

add_library(twb_sandbox STATIC src/sandbox/process.cc src/sandbox/sandbox.cc)
target_link_libraries(twb_sandbox PUBLIC twb_base)

add_library(twb_net STATIC src/net/alt_svc.cc src/net/curl_transport.cc)
target_link_libraries(twb_net PUBLIC twb_base PRIVATE curl)

find_package(Vulkan REQUIRED COMPONENTS glslc)

add_library(twb_gfx STATIC src/gfx/canvas.cc src/gfx/display_list.cc src/gfx/font.cc src/gfx/png.cc)
target_link_libraries(twb_gfx PUBLIC twb_ipc)
target_include_directories(twb_gfx SYSTEM PRIVATE "${TWB_DEPS}/include"
  "${TWB_DEPS}/include/freetype2" "${TWB_DEPS}/include/harfbuzz")
target_link_libraries(twb_gfx PRIVATE "${TWB_DEPS}/lib/libharfbuzz.a"
  "${TWB_DEPS}/lib/libfreetype.a" "${TWB_DEPS}/lib/libz.a")

# Shaders become C initialiser lists.
set(shaders)
foreach(shader quad.vert quad.frag)
  set(out "${CMAKE_BINARY_DIR}/shaders/${shader}.inc")
  add_custom_command(OUTPUT "${out}" DEPENDS "src/gpu/${shader}" VERBATIM
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/shaders"
    COMMAND Vulkan::glslc --target-env=vulkan1.3 -O -mfmt=c -Werror
      -o "${out}" "${CMAKE_SOURCE_DIR}/src/gpu/${shader}")
  list(APPEND shaders "${out}")
endforeach()
add_library(twb_compositor STATIC src/gpu/compositor.cc)
target_link_libraries(twb_compositor PUBLIC twb_gfx)
add_library(twb_painter STATIC src/gpu/painter.cc ${shaders})
target_include_directories(twb_painter PRIVATE "${CMAKE_BINARY_DIR}/shaders")
target_link_libraries(twb_painter PUBLIC twb_gfx Vulkan::Vulkan)

# The browser and its child processes. They must stay in one directory.
add_executable(twb src/browser/browser.cc src/browser/main.cc)
target_link_libraries(twb PRIVATE twb_gfx twb_sandbox)
add_executable(twb-renderer src/renderer/main.cc src/renderer/test_page.cc)
target_link_libraries(twb-renderer PRIVATE twb_gfx twb_sandbox)
add_executable(twb-gpu src/gpu/main.cc)
target_include_directories(twb-gpu SYSTEM PRIVATE "${TWB_DEPS}/include")
target_link_libraries(twb-gpu PRIVATE twb_compositor twb_painter twb_sandbox
  "${TWB_DEPS}/lib/libSDL3.a" m)
add_dependencies(twb twb-gpu twb-renderer)

add_executable(twb-fetch src/tools/fetch.cc)
target_link_libraries(twb-fetch PRIVATE twb_net)

include(CTest)
if(BUILD_TESTING)
  add_subdirectory(tests)
  add_subdirectory(fuzz)
endif()
