add_library(twb_test_main STATIC main.cc)
target_include_directories(twb_test_main PUBLIC .)
target_link_libraries(twb_test_main PUBLIC twb_flags)

function(twb_test name library)
  add_executable(${name} ${ARGN})
  target_link_libraries(${name} PRIVATE twb_test_main ${library})
endfunction()

twb_test(base_test twb_base base/base_test.cc)
add_test(NAME base COMMAND base_test)
twb_test(storage_test twb_storage storage/storage_test.cc)
add_test(NAME storage COMMAND storage_test)
twb_test(alt_svc_test twb_net net/alt_svc_test.cc)
add_test(NAME alt_svc COMMAND alt_svc_test)
twb_test(ipc_test twb_ipc ipc/ipc_test.cc)
add_test(NAME ipc COMMAND ipc_test)
twb_test(sandbox_test twb_sandbox sandbox/sandbox_test.cc)
target_link_libraries(sandbox_test PRIVATE twb_ipc)
add_test(NAME sandbox COMMAND sandbox_test)
# Once more as on a system without Landlock, where namespaces take its place.
add_test(NAME sandbox.namespaces COMMAND sh -c "unshare -Urm true 2>/dev/null || exit 77; exec \"$0\""
  $<TARGET_FILE:sandbox_test>)
set_tests_properties(sandbox.namespaces PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT TWB_TEST_WITHOUT_LANDLOCK=1)
twb_test(gfx_test twb_gfx gfx/gfx_test.cc gfx/path_test.cc)
add_test(NAME gfx COMMAND gfx_test)
twb_test(compositor_test twb_compositor gpu/compositor_test.cc)
add_test(NAME compositor COMMAND compositor_test)
twb_test(painter_test twb_painter gpu/painter_test.cc)
target_link_libraries(painter_test PRIVATE twb_compositor)
add_test(NAME painter COMMAND painter_test)
# Leaks inside the drivers are not ours to fix.
set_tests_properties(painter PROPERTIES
  ENVIRONMENT "TWB_VULKAN_VALIDATION=1;ASAN_OPTIONS=detect_leaks=0")

if(TWB_ALL_MODULES)
  twb_test(browser_model_test twb_browser browser/browser_model_test.cc)
  add_test(NAME browser_model COMMAND browser_model_test)
  twb_test(worker_ports_test twb_browser browser/worker_ports_test.cc)
  add_test(NAME worker_ports COMMAND worker_ports_test)
  twb_test(service_worker_test twb_browser browser/service_worker_test.cc)
  add_test(NAME service_worker COMMAND service_worker_test)
  twb_test(service_workers_test twb_browser browser/service_workers_test.cc)
  add_test(NAME service_workers COMMAND service_workers_test)
  twb_test(service_worker_hosts_test twb_browser browser/service_worker_hosts_test.cc)
  add_test(NAME service_worker_hosts COMMAND service_worker_hosts_test)
  twb_test(service_worker_fetcher_test twb_browser browser/service_worker_fetcher_test.cc)
  add_test(NAME service_worker_fetcher COMMAND service_worker_fetcher_test)
  twb_test(files_test twb_files files/files_test.cc)
  add_test(NAME files COMMAND files_test)

  # One ctest entry per test method, so that they run in parallel.
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS browser/browser_test.py)
  file(STRINGS browser/browser_test.py cases REGEX "^    def test_")
  foreach(case ${cases})
    string(REGEX REPLACE "^    def test_([a-z0-9_]+).*" "\\1" case "${case}")
    add_test(NAME browser.${case} COMMAND Python3::Interpreter
      "${CMAKE_CURRENT_SOURCE_DIR}/browser/browser_test.py" $<TARGET_FILE:twb> ${case})
    set_tests_properties(browser.${case} PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
  endforeach()

  # What someone could smuggle into a page, against every way to keep it out.
  foreach(way none nonce hash strict default header-sandbox sandbox set-html trusted-types trusted-types-write)
    add_test(NAME xss.${way} COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/xss/xss_test.py" $<TARGET_FILE:twb> ${way})
    set_tests_properties(xss.${way} PROPERTIES TIMEOUT 120)
  endforeach()

  # A part of the Web Platform Tests; a sample where everything is slower.
  if(EXISTS "${CMAKE_SOURCE_DIR}/.deps/wpt/dom")
    set(options --limit=15)
    if(CMAKE_BUILD_TYPE STREQUAL "Debug")
      set(options --limit=40)  # the slowest pages take 15 seconds without optimisation
    endif()
    if(TWB_SANITIZE OR TWB_FUZZ)
      set(options --limit=60 --step=10)
    endif()
    foreach(part RANGE 15)
      add_test(NAME wpt.${part} COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/wpt/run.py"
        --shard=${part}/16 ${options} $<TARGET_FILE:twb>)
      set_tests_properties(wpt.${part} PROPERTIES TIMEOUT 600)
    endforeach()
  else()
    message(WARNING "The Web Platform Tests are not run: .deps/wpt is missing. See README.md.")
  endif()

  add_subdirectory(layout)
  add_subdirectory(renderer)
endif()

set(TWB_TEST_PYTHON "${CMAKE_SOURCE_DIR}/.deps/venv/bin/python" CACHE FILEPATH
  "Python with the packages from tests/requirements.txt")
twb_test(transport_test twb_net net/transport_test.cc)
if(EXISTS "${TWB_TEST_PYTHON}")
  # One ctest entry per TEST(), so that they run in parallel.
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS net/transport_test.cc)
  file(STRINGS net/transport_test.cc cases REGEX "^TEST\\(")
  foreach(case ${cases})
    string(REGEX REPLACE "^TEST\\(([a-z0-9_]+)\\).*" "\\1" case "${case}")
    add_test(NAME transport.${case} COMMAND "${TWB_TEST_PYTHON}"
      "${CMAKE_CURRENT_SOURCE_DIR}/net/server.py" $<TARGET_FILE:transport_test> ${case})
    set_tests_properties(transport.${case} PROPERTIES TIMEOUT 60)
  endforeach()
else()
  message(WARNING "Transport tests are disabled: ${TWB_TEST_PYTHON} is missing. See README.md.")
endif()

twb_test(dom_test twb_dom dom/dom_test.cc dom/forms_test.cc)
add_test(NAME dom COMMAND dom_test)

foreach(module ${TWB_BUILT_MODULES})
  add_subdirectory(${module})
endforeach()
