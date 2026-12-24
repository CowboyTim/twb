#include "html/parser.h"

#include "html/tree_builder.h"

namespace twb::html {

struct Parser::Impl {
  TreeBuilder builder;
};

Parser::Parser(dom::Document& document, ParserOptions options)
    : impl_(new Impl{TreeBuilder(document, options)}) {}
Parser::~Parser() = default;

void Parser::write(std::string_view utf8) { impl_->builder.tokenizer().write(utf8); }
void Parser::finish() { impl_->builder.tokenizer().finish(); }
dom::Element* Parser::takeScript() { return impl_->builder.takeScript(); }
void Parser::resume() { impl_->builder.tokenizer().resume(); }
bool Parser::isPaused() const { return impl_->builder.tokenizer().isPaused(); }
size_t Parser::beginScript() { return impl_->builder.tokenizer().beginScript(); }
void Parser::insert(std::string_view utf8) { impl_->builder.tokenizer().insert(utf8); }
void Parser::resumeInserted() { impl_->builder.tokenizer().resumeInserted(); }
void Parser::endScript(size_t before) { impl_->builder.tokenizer().endScript(before); }
std::vector<dom::Node*> Parser::nodes() const { return impl_->builder.nodes(); }

dom::DocumentFragment& parseFragment(dom::Element& context, std::string_view utf8,
                                     ParserOptions options) {
  TreeBuilder builder(context.document(), options, &context);
  builder.tokenizer().write(utf8);
  builder.tokenizer().finish();
  dom::DocumentFragment& fragment = context.document().createFragment();
  while (dom::Node* child = builder.fragmentRoot().firstChild()) fragment.append(*child);
  return fragment;
}

}  // namespace twb::html
