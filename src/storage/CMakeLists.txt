add_library(twb_storage STATIC file.cc json.cc record_log.cc)
target_link_libraries(twb_storage PUBLIC twb_base)
