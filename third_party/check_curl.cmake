# Fails the build if curl silently lost a protocol or encoding TWB relies on.
cmake_minimum_required(VERSION 3.28)
execute_process(COMMAND sh ${CURL_CONFIG} --features --protocols
  OUTPUT_VARIABLE out COMMAND_ERROR_IS_FATAL ANY)
string(REGEX REPLACE "[ \n]+" ";" have "${out}")
foreach(f HTTP2 HTTP3 SSL alt-svc brotli libz zstd HTTPS WSS)
  if(NOT f IN_LIST have)
    message(FATAL_ERROR "curl was built without ${f}. It has: ${out}")
  endif()
endforeach()
