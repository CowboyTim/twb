add_library(twb_csp STATIC policy.cc sandbox.cc)
target_link_libraries(twb_csp PUBLIC twb_base twb_url)
