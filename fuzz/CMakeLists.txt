# Each target is built with libFuzzer under TWB_FUZZ, and fuzzed briefly by
# ctest. In other builds it only replays its corpus.
set(TWB_FUZZ_SECONDS 5 CACHE STRING "How long ctest runs each fuzz target")

function(twb_fuzz name library)
  add_executable(fuzz_${name} ${name}.cc $<$<NOT:$<BOOL:${TWB_FUZZ}>>:replay.cc>)
  target_link_libraries(fuzz_${name} PRIVATE ${library})
  set(corpus "${CMAKE_CURRENT_SOURCE_DIR}/corpus/${name}")
  if(TWB_FUZZ)
    target_link_options(fuzz_${name} PRIVATE -fsanitize=fuzzer)
    # libFuzzer adds new inputs to the first directory; keep that in the build.
    set(work "${CMAKE_CURRENT_BINARY_DIR}/${name}")
    file(MAKE_DIRECTORY "${work}")
    add_test(NAME fuzz_${name}
      COMMAND fuzz_${name} -max_total_time=${TWB_FUZZ_SECONDS} -max_len=4096 "-artifact_prefix=${work}/"
        "${work}" "${corpus}")
  else()
    add_test(NAME fuzz_${name} COMMAND fuzz_${name} "${corpus}")
  endif()
endfunction()

twb_fuzz(alt_svc twb_net)
twb_fuzz(messages twb_gfx)
twb_fuzz(frame twb_compositor)
twb_fuzz(font twb_gfx)
twb_fuzz(path twb_gfx)
twb_fuzz(storage twb_storage)

foreach(module ${TWB_BUILT_MODULES})
  include(${module}.cmake OPTIONAL)
endforeach()

if(TWB_ALL_MODULES)
  twb_fuzz(page twb_page)
  twb_fuzz(page_script twb_page)
  twb_fuzz(sanitizer twb_bindings)
  twb_fuzz(clone twb_bindings)
  twb_fuzz(service_worker twb_browser)
  twb_fuzz(cache twb_browser)
endif()
