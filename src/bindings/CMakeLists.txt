# The interfaces that scripts see are described in IDL files, from which a script
# makes the tables and the code that converts arguments.
set(generated "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(idl)
foreach(name events animations dom cssom ranges geometry canvas stylesheets html components svg window worker fetch streams trusted service_worker service_worker_clients caches)
  list(APPEND idl "${CMAKE_CURRENT_SOURCE_DIR}/idl/${name}.idl")
endforeach()
add_custom_command(OUTPUT "${generated}/bindings/interfaces.h" "${generated}/bindings/interfaces.cc"
  DEPENDS generate.py ${idl} VERBATIM
  COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/generate.py" "${generated}/bindings" ${idl})

add_library(twb_bindings STATIC animations.cc canvas.cc canvas_path.cc canvas_text.cc clipboard.cc clone.cc collection.cc commands.cc console.cc context.cc custom_elements.cc editor.cc editor_blocks.cc editor_look.cc editor_text.cc element.cc events.cc fetch.cc fetch_event.cc fonts.cc
  form_elements.cc frames.cc geometry.cc glue.cc html.cc image_data.cc import_map.cc messages.cc mutation.cc node.cc null_client.cc observers.cc range.cc sanitizer.cc scripts.cc service_worker.cc service_worker_clients.cc cache_details.cc caches.cc shadow.cc style.cc shown_text.cc streams.cc stylesheets.cc svg.cc transfer_stream.cc transform_stream.cc trusted.cc url.cc web_socket.cc window.cc worker.cc wrapper.cc writable_stream.cc
  "${generated}/bindings/interfaces.h" "${generated}/bindings/interfaces.cc")
target_include_directories(twb_bindings PUBLIC "${generated}")
target_link_libraries(twb_bindings PUBLIC twb_csp twb_css twb_dom twb_gfx twb_html twb_js twb_url)
target_include_directories(twb_bindings SYSTEM PRIVATE "${TWB_DEPS}/include")
target_link_libraries(twb_bindings PRIVATE "${TWB_DEPS}/lib/libz.a" icu)
