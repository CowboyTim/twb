add_library(twb_network STATIC client.cc cookies.cc cors.cc disposition.cc download.cc hsts.cc http.cc http_cache.cc http_date.cc loader.cc mime.cc service.cc web_socket.cc web_socket_frames.cc)
target_link_libraries(twb_network PUBLIC twb_csp twb_ipc twb_net twb_storage twb_url)

add_executable(twb-network main.cc)
set_target_properties(twb-network PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
target_link_libraries(twb-network PRIVATE twb_network twb_sandbox)
