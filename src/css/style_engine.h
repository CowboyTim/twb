#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "css/style.h"
#include "css/tokenizer.h"
#include "dom/dom.h"

namespace twb::css {

// Resolves a URL found in a stylesheet. Returns an empty string to ignore it.
using UrlResolver = std::function<std::string(std::string_view)>;

// A parsed stylesheet, independent of any document.
class Stylesheet {
 public:
  struct Import {
    std::string url;    // absolute
    std::string media;  // as written; empty for all
  };

  // Never fails: invalid parts are skipped as CSS prescribes.
  static std::shared_ptr<const Stylesheet> parse(std::string_view utf8, const UrlResolver& resolve);
  ~Stylesheet();

  // The @import rules. Whoever loads them puts the results before this sheet.
  const std::vector<Import>& imports() const;

  struct Rules;
  const Rules& rules() const { return *rules_; }
  // What it was made from.
  const std::string& source() const { return text_->source; }

 private:
  Stylesheet();
  std::unique_ptr<Rules> rules_;
  std::shared_ptr<const TokenText> text_;
};

class Animator;
struct FontFaceRule;  // see font_face.h
struct PropertyRule;  // see registry.h

struct AuthorSheet {
  std::shared_ptr<const Stylesheet> sheet;
  std::string media;  // from the media attribute or @import; empty for all
};

struct Viewport {
  float width = 0, height = 0;  // CSS pixels
  float scale = 1;              // device pixels per CSS pixel
  bool hasScripts = false;
};

// The elements the user is interacting with. :hover and :active also match
// their ancestors.
struct Interaction {
  const dom::Element* hover = nullptr;
  const dom::Element* active = nullptr;
  const dom::Element* focus = nullptr;
  bool showsFocus = false;  // it was reached with the keyboard, or text goes there
};

enum class PseudoElement { Before, After, FileButton };
std::string_view nameOf(PseudoElement e);  // "::before"

// Selects and cascades the rules for the elements of one document: the built-in
// stylesheet, presentational attributes (such as bgcolor), author sheets and
// style attributes.
class StyleEngine {
 public:
  StyleEngine(const dom::Document& document, UrlResolver resolve);
  ~StyleEngine();

  void setViewport(const Viewport& viewport);
  void setInteraction(const Interaction& interaction);
  // In the order of the cascade. Replaces the previous list.
  void setAuthorSheets(std::vector<AuthorSheet> sheets);
  // The same for the shadow trees; those that are not named have none.
  using ShadowSheets = std::vector<std::pair<const dom::DocumentFragment*, std::vector<AuthorSheet>>>;
  void setShadowSheets(ShadowSheets sheets);

  // Asked before a style attribute counts.
  void setStyleFilter(std::function<bool(const dom::Element&)> mayUse);

  // Asked about the style of every element. May be null.
  void setAnimator(Animator* animator);

  // `parent` is the style of the parent in the flat tree, or null for the root element.
  // Reads the document as it is now, and keeps no per-element state itself.
  ComputedStyle styleFor(const dom::Element& element, const ComputedStyle* parent) const;
  // `style` is that of the element itself. Returns nullopt unless the pseudo
  // element generates a box.
  std::optional<ComputedStyle> styleForPseudo(const dom::Element& element, PseudoElement pseudo,
                                              const ComputedStyle& style) const;
  // Whether moving the pointer can change any style, so that a page without
  // :hover rules need not be laid out again.
  bool dependsOnHover() const;

  // For CSS.registerProperty(). False if it was done before.
  bool registerProperty(std::shared_ptr<const PropertyRule> rule);

  // The @font-face rules that apply, in the order of the cascade.
  std::vector<std::shared_ptr<const FontFaceRule>> fontFaces() const;

  // Evaluates a media query list, such as a <link>'s media attribute.
  bool matchesMedia(std::string_view query) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Null if it has none.
std::shared_ptr<const TokenList> customValue(const ComputedStyle& style, const Atom& name);
// Only this one changes, and not what is computed from it.
void setCustomValue(ComputedStyle& style, const Atom& name, std::shared_ptr<const TokenList> value);
// All of them are the same ones.
bool hasSameCustoms(const ComputedStyle& a, const ComputedStyle& b);
// The value of a custom property, or "".
std::string customProperty(const ComputedStyle& style, std::string_view name);

}  // namespace twb::css
