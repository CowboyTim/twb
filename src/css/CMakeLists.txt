add_library(twb_css STATIC animation.cc animator.cc color.cc font_face.cc grid_values.cc matrix.cc media.cc mix.cc parser.cc presentation.cc properties.cc serialize.cc rule_text.cc rule_tree.cc selector.cc
  registry.cc style_engine.cc terms.cc tokenizer.cc ua_stylesheet.cc values.cc variables.cc)
target_link_libraries(twb_css PUBLIC twb_dom twb_base twb_path)
