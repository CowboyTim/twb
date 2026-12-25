add_library(twb_css STATIC color.cc font_face.cc grid_values.cc media.cc parser.cc presentation.cc properties.cc serialize.cc selector.cc
  style_engine.cc tokenizer.cc ua_stylesheet.cc values.cc variables.cc)
target_link_libraries(twb_css PUBLIC twb_dom twb_base)
