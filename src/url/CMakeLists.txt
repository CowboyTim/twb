add_library(twb_url STATIC public_suffix.cc url.cc)
target_link_libraries(twb_url PUBLIC twb_base PRIVATE icu)
