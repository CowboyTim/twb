cmake_minimum_required(VERSION 3.28)
project(twb VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(TWB_SANITIZE "Build with AddressSanitizer and UBSan" OFF)
option(TWB_TSAN "Build with ThreadSanitizer, for what workers and pages have together" OFF)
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
  # GCC 13 finds overflows in std::vector::insert() that are not there, and
  # uninitialised members in a std::variant that holds something else.
  $<$<CXX_COMPILER_ID:GNU>:-Wno-stringop-overflow;-Wno-maybe-uninitialized>
  -fno-exceptions -fstack-protector-strong
  # On ARM it would be unsigned.
  -fsigned-char
  $<$<AND:$<CONFIG:Release,RelWithDebInfo>,$<NOT:$<BOOL:${TWB_SANITIZE}>>,$<NOT:$<BOOL:${TWB_TSAN}>>>:-U_FORTIFY_SOURCE;-D_FORTIFY_SOURCE=2>)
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
if(TWB_TSAN)
  # GCC warns about fences, which it does not know. There are none in what threads share.
  target_compile_options(twb_flags INTERFACE -fsanitize=thread -fno-omit-frame-pointer $<$<CXX_COMPILER_ID:GNU>:-Wno-tsan>)
  target_link_options(twb_flags INTERFACE -fsanitize=thread)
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

add_library(twb_base STATIC src/base/atom.cc src/base/content.cc src/base/event_loop.cc src/base/form_header.cc src/base/log.cc src/base/sha2.cc src/base/strings.cc)
target_link_libraries(twb_base PUBLIC twb_flags Threads::Threads)

add_library(icu INTERFACE)
target_include_directories(icu SYSTEM INTERFACE "${TWB_DEPS}/include")
target_compile_definitions(icu INTERFACE U_STATIC_IMPLEMENTATION)
target_link_libraries(icu INTERFACE "${TWB_DEPS}/lib/libicui18n.a" "${TWB_DEPS}/lib/libicuuc.a"
  "${TWB_DEPS}/lib/libicudata.a" Threads::Threads ${CMAKE_DL_LIBS})

add_library(twb_dom STATIC src/dom/dom.cc src/dom/editing.cc src/dom/forms.cc src/dom/range.cc)
target_link_libraries(twb_dom PUBLIC twb_base)

add_library(twb_ipc STATIC src/ipc/channel.cc src/ipc/request_body.cc src/ipc/shared_blob.cc)
target_link_libraries(twb_ipc PUBLIC twb_base)

add_subdirectory(src/storage)

add_library(twb_sandbox STATIC src/sandbox/process.cc src/sandbox/sandbox.cc
  src/sandbox/view.cc)
target_link_libraries(twb_sandbox PUBLIC twb_base)

add_library(twb_net STATIC src/net/alt_svc.cc src/net/curl_common.cc src/net/curl_stream.cc src/net/curl_transport.cc)
target_link_libraries(twb_net PUBLIC twb_base PRIVATE curl)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_package(Vulkan REQUIRED COMPONENTS glslc)

add_library(twb_path STATIC src/gfx/path.cc src/gfx/path_data.cc)
target_link_libraries(twb_path PUBLIC twb_base)
add_library(twb_gfx STATIC src/gfx/canvas.cc src/gfx/display_list.cc src/gfx/font.cc src/gfx/frame_check.cc src/gfx/png.cc src/gfx/raster.cc)
target_link_libraries(twb_gfx PUBLIC twb_ipc twb_path)
target_include_directories(twb_gfx SYSTEM PRIVATE "${TWB_DEPS}/include"
  "${TWB_DEPS}/include/freetype2" "${TWB_DEPS}/include/harfbuzz")
target_link_libraries(twb_gfx PRIVATE "${TWB_DEPS}/lib/libharfbuzz.a"
  "${TWB_DEPS}/lib/libfreetype.a" "${TWB_DEPS}/lib/libz.a"
  "${TWB_DEPS}/lib/libbrotlidec.a" "${TWB_DEPS}/lib/libbrotlicommon.a")

add_library(twb_layout STATIC src/layout/svg_build.cc src/layout/svg_filter.cc src/layout/svg_paint.cc src/layout/svg_text.cc src/layout/block.cc src/layout/box_builder.cc
  src/layout/control_text.cc src/layout/flex.cc src/layout/grid.cc src/layout/inline.cc src/layout/layout.cc src/layout/paint.cc src/layout/text_places.cc
  src/layout/decorate.cc src/layout/paint_values.cc src/layout/placed.cc src/layout/table.cc)
target_link_libraries(twb_layout PUBLIC twb_css twb_dom twb_gfx PRIVATE icu)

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
add_library(twb_compositor STATIC src/gpu/composer.cc src/gpu/compositor.cc)
target_link_libraries(twb_compositor PUBLIC twb_gfx)
add_library(twb_painter STATIC src/gpu/painter.cc ${shaders})
target_include_directories(twb_painter PRIVATE "${CMAKE_BINARY_DIR}/shaders")
target_link_libraries(twb_painter PUBLIC twb_gfx Vulkan::Vulkan)

add_executable(twb-fetch src/tools/fetch.cc)
target_link_libraries(twb-fetch PRIVATE twb_net)

# Each module has its own CMakeLists.txt in src/, tests/ and, for fuzz targets,
# a file in fuzz/. Leaving some out allows building others on their own.
set(TWB_EVERY_MODULE url csp html css js bindings network decoder)
set(TWB_ONLY_MODULES "" CACHE STRING "Modules to build; empty for all")
set(TWB_BUILT_MODULES ${TWB_EVERY_MODULE})
if(TWB_ONLY_MODULES)
  set(TWB_BUILT_MODULES ${TWB_ONLY_MODULES})
endif()
foreach(module ${TWB_BUILT_MODULES})
  add_subdirectory(src/${module})
endforeach()
set(TWB_ALL_MODULES ON)
foreach(module ${TWB_EVERY_MODULE})
  if(NOT module IN_LIST TWB_BUILT_MODULES)
    set(TWB_ALL_MODULES OFF)
  endif()
endforeach()

if(TWB_ALL_MODULES)
  # The browser and its child processes. They must stay in one directory.
  add_library(twb_browser STATIC src/browser/address.cc src/browser/bookmarks.cc src/browser/display.cc
    src/browser/history.cc
    src/browser/icons.cc src/browser/internal_pages.cc src/browser/profile.cc src/browser/settings.cc
    src/browser/site_storage.cc src/browser/text_field.cc src/browser/ui_text.cc src/browser/worker_ports.cc src/browser/worker_script.cc
    src/browser/cache_match.cc src/browser/cache_store.cc src/browser/cache_storage.cc src/browser/cache_hosts.cc
    src/browser/service_worker_state.cc src/browser/service_worker_store.cc src/browser/service_workers.cc src/browser/service_fetches.cc src/browser/navigation_answers.cc
    src/browser/service_worker_fetcher.cc src/browser/port_router.cc src/browser/worker_processes.cc src/browser/service_worker_hosts.cc src/browser/session.cc)
  target_link_libraries(twb_browser PUBLIC twb_sandbox twb_font_matcher twb_gfx twb_storage twb_url)
  add_library(twb_files STATIC src/files/desktop.cc src/files/folder.cc src/files/names.cc src/files/user_dirs.cc)
  target_link_libraries(twb_files PUBLIC twb_storage twb_url ${CMAKE_DL_LIBS})
  add_executable(twb-files src/files/main.cc)
  target_link_libraries(twb-files PRIVATE twb_files twb_ipc twb_sandbox)
  add_executable(twb src/browser/browser.cc src/browser/downloads.cc src/browser/uploads.cc src/browser/files.cc src/browser/main.cc src/browser/network.cc src/browser/tab.cc
    src/browser/window.cc src/browser/worker_hosts.cc)
  target_link_libraries(twb PRIVATE twb_browser twb_files twb_sandbox)
  add_library(twb_page STATIC src/renderer/child_frame.cc src/renderer/data_url.cc src/renderer/font_set.cc
    src/renderer/image_store.cc src/renderer/svg_file.cc src/renderer/page.cc src/renderer/page_edit.cc src/renderer/page_input.cc src/renderer/page_policy.cc src/renderer/page_scroll.cc src/renderer/page_scripts.cc src/renderer/page_select.cc src/renderer/page_workers.cc src/renderer/page_service_workers.cc src/renderer/service_worker_host.cc src/renderer/cache_router.cc src/renderer/fetch_router.cc src/renderer/remote_ports.cc src/renderer/script_fetch.cc src/renderer/violations.cc src/renderer/worker_thread.cc
    src/renderer/storage_copy.cc src/renderer/text_edit.cc src/renderer/web_fonts.cc)
  target_link_libraries(twb_page PUBLIC twb_bindings twb_css twb_html twb_layout twb_url PRIVATE icu)
  add_executable(twb-renderer src/renderer/main.cc)
  target_link_libraries(twb-renderer PRIVATE twb_page twb_sandbox)
  add_executable(twb-gpu src/gpu/main.cc)
  target_include_directories(twb-gpu SYSTEM PRIVATE "${TWB_DEPS}/include")
  target_link_libraries(twb-gpu PRIVATE twb_compositor twb_painter twb_sandbox
    "${TWB_DEPS}/lib/libSDL3.a" m)
  add_dependencies(twb twb-decoder twb-files twb-gpu twb-network twb-renderer)
endif()

include(CTest)
if(BUILD_TESTING)
  add_subdirectory(tests)
  add_subdirectory(fuzz)
endif()
