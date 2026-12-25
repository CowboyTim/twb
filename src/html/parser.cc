#include "html/parser.h"

#include "html/tree_builder.h"
#include "html/xml_parser.h"

namespace twb::html {

struct Parser::Impl {
  std::unique_ptr<TreeBuilder> html;
  std::unique_ptr<XmlParser> xml;
};

Parser::Parser(dom::Document& document, ParserOptions options) : impl_(new Impl) {
  if (options.isXml) {
    impl_->xml = std::make_unique<XmlParser>(document, options.scripting);
  } else {
    impl_->html = std::make_unique<TreeBuilder>(document, options);
  }
}
Parser::~Parser() = default;

void Parser::write(std::string_view utf8) { impl_->xml ? impl_->xml->write(utf8) : impl_->html->tokenizer().write(utf8); }
void Parser::finish() { impl_->xml ? impl_->xml->finish() : impl_->html->tokenizer().finish(); }
dom::Element* Parser::takeScript() { return impl_->xml ? impl_->xml->takeScript() : impl_->html->takeScript(); }
void Parser::resume() { impl_->xml ? impl_->xml->resume() : impl_->html->tokenizer().resume(); }
bool Parser::isPaused() const { return impl_->xml ? impl_->xml->isPaused() : impl_->html->tokenizer().isPaused(); }
size_t Parser::beginScript() { return impl_->xml ? 0 : impl_->html->tokenizer().beginScript(); }
void Parser::insert(std::string_view utf8) {
  if (impl_->html) impl_->html->tokenizer().insert(utf8);
}
void Parser::resumeInserted() {
  if (impl_->html) impl_->html->tokenizer().resumeInserted();
}
void Parser::endScript(size_t before) {
  if (impl_->html) impl_->html->tokenizer().endScript(before);
}
const XmlParser* Parser::xml() const { return impl_->xml.get(); }
std::vector<dom::Node*> Parser::nodes() const { return impl_->xml ? impl_->xml->nodes() : impl_->html->nodes(); }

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
