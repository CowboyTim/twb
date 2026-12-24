#include "../tests/html/dump.h"
#include "base/log.h"
#include "html/parser.h"
#include "html/tree_builder.h"

namespace {

using namespace twb;

void checkTree(const dom::Node& root) {
  constexpr size_t kMaxDepth = 4 * html::TreeBuilder::kMaxOpenElements;
  size_t depth = 0;
  const dom::Node* n = &root;
  while (n) {
    const dom::Node* previous = nullptr;
    for (const dom::Node* child = n->firstChild(); child; child = child->nextSibling()) {
      TWB_CHECK(child->parent() == n && child->previousSibling() == previous);
      previous = child;
    }
    TWB_CHECK(n->lastChild() == previous);
    const dom::Text* text = dom::asText(n);
    TWB_CHECK(!text || !text->data.empty());
    if (const dom::Element* e = dom::asElement(n); e && e->templateContents()) {
      TWB_CHECK(!e->templateContents()->parent());
      checkTree(*e->templateContents());
    }
    if (n->firstChild()) {
      n = n->firstChild();
      TWB_CHECK(++depth <= kMaxDepth);
      continue;
    }
    while (n != &root && !n->nextSibling()) {
      n = n->parent();
      --depth;
    }
    n = n == &root ? nullptr : n->nextSibling();
  }
}

}  // namespace

// The first byte holds options, the second the size of the pieces for a second
// run, which must build the same tree.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  constexpr const char* kContexts[] = {"div", "table", "tr",       "td",     "select", "template",
                                       "svg", "math",  "textarea", "script", "html",   "frameset"};
  if (size < 2) return 0;
  const std::string_view input(reinterpret_cast<const char*>(data + 2), size - 2);
  const html::ParserOptions options{.scripting = (data[0] & 1) != 0};
  const size_t context = data[0] >> 1;
  const size_t step = data[1] % 32 + size_t{1};

  const auto parse = [&](size_t pieceSize) {
    dom::Document document;
    dom::Element* element = nullptr;
    if (context < std::size(kContexts)) {
      const std::string_view name = kContexts[context];
      element = &document.createElement(name == "svg"    ? dom::Namespace::Svg
                                        : name == "math" ? dom::Namespace::MathMl
                                                         : dom::Namespace::Html,
                                        Atom(name));
    }
    html::TreeBuilder builder(document, options, element);
    // Every script writes its own text.
    const auto runScripts = [&] {
      while (dom::Element* script = builder.takeScript()) {
        const size_t before = builder.tokenizer().beginScript();
        builder.tokenizer().insert(script->textContent());
        builder.tokenizer().endScript(before);
        if (!builder.tokenizer().isPaused()) builder.tokenizer().resume();
      }
    };
    for (size_t i = 0; i < input.size(); i += pieceSize) {
      builder.write(input.substr(i, pieceSize));
      runScripts();
    }
    builder.finish();
    runScripts();
    // What a script writes may end in the middle of a tag.
    const dom::Node& root = element ? builder.fragmentRoot() : static_cast<dom::Node&>(document);
    checkTree(root);
    TWB_CHECK(element || (document.head() && document.body()));
    return html::test::dump(root);
  };
  TWB_CHECK(parse(input.size() + 1) == parse(step));
  return 0;
}
