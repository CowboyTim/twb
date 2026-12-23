#include "html/parser.h"

#include "html/tree_builder.h"

namespace twb::html {

struct Parser::Impl {
  TreeBuilder builder;
};

Parser::Parser(dom::Document& document, ParserOptions options)
    : impl_(new Impl{TreeBuilder(document, options)}) {}
Parser::~Parser() = default;

void Parser::write(std::string_view utf8) { impl_->builder.write(utf8); }
void Parser::finish() { impl_->builder.finish(); }

dom::DocumentFragment& parseFragment(dom::Element& context, std::string_view utf8,
                                     ParserOptions options) {
  TreeBuilder builder(context.document(), options, &context);
  builder.write(utf8);
  builder.finish();
  dom::DocumentFragment& fragment = context.document().createFragment();
  while (dom::Node* child = builder.fragmentRoot().firstChild()) fragment.append(*child);
  return fragment;
}

}  // namespace twb::html
