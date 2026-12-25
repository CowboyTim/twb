add_library(twb_html STATIC encoding.cc entities.cc parser.cc serialize.cc tags.cc tokenizer.cc tree_builder.cc xml_parser.cc xml_serialize.cc)
target_link_libraries(twb_html PUBLIC twb_dom twb_base PRIVATE icu)
