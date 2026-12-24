#include "bindings/sanitizer.h"

#include "base/log.h"
#include "html/parser.h"
#include "html/serialize.h"
#include "url/url.h"

namespace {

using namespace twb;

const std::unordered_set<std::string> kHandlers = {"onclick", "onerror", "onload", "onfocus"};

// All of the elements, those in templates included.
template <typename F>
void forAll(dom::Node& root, F f) {
  for (dom::Node* n = &root; n; n = n->next(&root)) {
    dom::Element* e = dom::asElement(n);
    if (!e) continue;
    f(*e);
    if (e->templateContents()) forAll(*e->templateContents(), f);
  }
}

}  // namespace

// The first byte says what to allow, the second in what to parse. Whatever that is,
// nothing that can run may be left.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  constexpr const char* kContexts[] = {"div", "table", "tr", "select", "template", "p", "svg", "math"};
  constexpr const char* kUnsafe[] = {"script", "iframe", "object", "embed", "base", "frame"};
  if (size < 2) return 0;
  const std::string_view input(reinterpret_cast<const char*>(data + 2), size - 2);
  const uint8_t options = data[0];
  const std::string_view context = kContexts[data[1] % std::size(kContexts)];

  bindings::SanitizerConfig config = bindings::defaultSanitizer();
  if (options & 1) {  // all but what is listed, instead of only that
    config = {};
    config.removeElements.emplace();
    config.removeAttributes.emplace();
    config.removeInstructions.emplace();
  }
  config.comments = (options & 2) != 0;
  config.javascriptUrls = (options & 4) != 0;
  if (config.attributes) config.dataAttributes = (options & 8) != 0;
  const std::string html(dom::kHtmlUri);
  if (options & 16) config.replaceElement({html, "b"});
  if (options & 32) config.replaceElement({html, "table"});
  if (options & 64) config.allowElement({html, "script"}, {});
  if (options & 128) config.allowAttribute({"", "onclick"});
  config.removeUnsafe(kHandlers);

  dom::Document document;
  dom::Element& around = document.createElement(context == "svg"    ? dom::Namespace::Svg
                                                : context == "math" ? dom::Namespace::MathMl
                                                                    : dom::Namespace::Html,
                                                Atom(context));
  dom::DocumentFragment& f = html::parseFragment(around, input, {.scripting = true});
  bindings::sanitize(f, config);
  forAll(f, [&](const dom::Element& e) {
    TWB_CHECK(!e.isScript());
    for (const char* name : kUnsafe) TWB_CHECK(!e.isHtml(name));
    for (const dom::Attribute& a : e.attributes()) {
      TWB_CHECK(!kHandlers.contains(a.name.str()));
      const bool isLink = ((e.isHtml("a") || e.isHtml("area")) && a.name == "href") || (e.isHtml("form") && a.name == "action") ||
                          ((e.isHtml("button") || e.isHtml("input")) && a.name == "formaction") ||
                          (e.ns() == dom::Namespace::Svg && e.name() == "a" && (a.name == "href" || a.name == "xlink:href"));
      const auto u = isLink ? url::Url::parse(a.value) : std::nullopt;
      TWB_CHECK(!u || u->scheme() != "javascript");
    }
  });
  // Doing it again finds nothing more.
  const std::string once = html::serialize(f, false);
  bindings::sanitize(f, config);
  TWB_CHECK(html::serialize(f, false) == once);
  return 0;
}
