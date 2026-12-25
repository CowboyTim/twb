#include "html/tree_builder.h"

#include <algorithm>
#include <iterator>
#include <unordered_map>
#include <utility>

#include "base/log.h"
#include "base/strings.h"
#include "html/utf8.h"

namespace twb::html {
namespace {

using dom::asElement;
using dom::Element;
using dom::isHtmlSpace;
using dom::Namespace;
using dom::Node;

constexpr TagSet kHeadings = {Tag::H1, Tag::H2, Tag::H3, Tag::H4, Tag::H5, Tag::H6};
constexpr TagSet kRowGroups = {Tag::Tbody, Tag::Tfoot, Tag::Thead};
constexpr TagSet kCells = {Tag::Td, Tag::Th};
constexpr TagSet kTableParts =
    TagSet{Tag::Caption, Tag::Col, Tag::Colgroup, Tag::Tr} | kRowGroups | kCells;
// Content in these is moved out of the table.
constexpr TagSet kFosterParents = TagSet{Tag::Table, Tag::Tr} | kRowGroups;

constexpr TagSet kSpecial =
    TagSet{Tag::Address,    Tag::Applet,   Tag::Area,       Tag::Article,  Tag::Aside,
           Tag::Base,       Tag::Basefont, Tag::Bgsound,    Tag::Blockquote, Tag::Body,
           Tag::Br,         Tag::Button,   Tag::Center,     Tag::Dd,       Tag::Details,
           Tag::Dir,        Tag::Div,      Tag::Dl,         Tag::Dt,       Tag::Embed,
           Tag::Fieldset,   Tag::Figcaption, Tag::Figure,   Tag::Footer,   Tag::Form,
           Tag::Frame,      Tag::Frameset, Tag::Head,       Tag::Header,   Tag::Hgroup,
           Tag::Hr,         Tag::Html,     Tag::Iframe,     Tag::Img,      Tag::Input,
           Tag::Keygen,     Tag::Li,       Tag::Link,       Tag::Listing,  Tag::Main,
           Tag::Marquee,    Tag::Menu,     Tag::Meta,       Tag::Nav,      Tag::Noembed,
           Tag::Noframes,   Tag::Noscript, Tag::Object,     Tag::Ol,       Tag::P,
           Tag::Param,      Tag::Plaintext, Tag::Pre,       Tag::Script,   Tag::Search,
           Tag::Section,    Tag::Select,   Tag::Source,     Tag::Style,    Tag::Summary,
           Tag::Table,      Tag::Template, Tag::Textarea,   Tag::Title,    Tag::Track,
           Tag::Ul,         Tag::Wbr,      Tag::Xmp} |
    kHeadings | kTableParts;

constexpr TagSet kDefaultScope = {Tag::Applet,  Tag::Caption, Tag::Html,   Tag::Table,
                                  Tag::Td,      Tag::Th,      Tag::Marquee, Tag::Object,
                                  Tag::Select,  Tag::Template};
constexpr TagSet kTableScope = {Tag::Html, Tag::Table, Tag::Template};

constexpr TagSet kImpliedEnd = {Tag::Dd, Tag::Dt, Tag::Li, Tag::Optgroup, Tag::Option,
                                Tag::P,  Tag::Rb, Tag::Rp, Tag::Rt,       Tag::Rtc};
constexpr TagSet kImpliedEndThorough =
    kImpliedEnd | TagSet{Tag::Caption, Tag::Colgroup, Tag::Tr} | kRowGroups | kCells;

// Start tags that "in body" and others hand to "in head".
constexpr TagSet kHeadContent = {Tag::Base,   Tag::Basefont, Tag::Bgsound, Tag::Link,
                                 Tag::Meta,   Tag::Noframes, Tag::Script,  Tag::Style,
                                 Tag::Template, Tag::Title};

// These follow from the insertion mode or determine it, so they stay open when
// there are too many open elements.
constexpr TagSet kStructural =
    TagSet{Tag::Html, Tag::Head, Tag::Body, Tag::Frameset, Tag::Table, Tag::Template} |
    kTableParts;

// Start tags that end foreign content.
constexpr TagSet kBreakout =
    TagSet{Tag::B,       Tag::Big,  Tag::Blockquote, Tag::Body,   Tag::Br,     Tag::Center,
           Tag::Code,    Tag::Dd,   Tag::Div,        Tag::Dl,     Tag::Dt,     Tag::Em,
           Tag::Embed,   Tag::Head, Tag::Hr,         Tag::I,      Tag::Img,    Tag::Li,
           Tag::Listing, Tag::Menu, Tag::Meta,       Tag::Nobr,   Tag::Ol,     Tag::P,
           Tag::Pre,     Tag::Ruby, Tag::S,          Tag::Small,  Tag::Span,   Tag::Strong,
           Tag::Strike,  Tag::Sub,  Tag::Sup,        Tag::Table,  Tag::Tt,     Tag::U,
           Tag::Ul,      Tag::Var} |
    kHeadings;

using NameMap = std::unordered_map<Atom, Atom>;

// From the lower case form to the given one.
NameMap caseMap(std::initializer_list<std::string_view> names) {
  NameMap map;
  for (const std::string_view n : names) map.emplace(Atom(toAsciiLower(n)), Atom(n));
  return map;
}

void adjust(Atom& name, const NameMap& map) {
  if (const auto it = map.find(name); it != map.end()) name = it->second;
}

void adjustSvgTagName(Atom& name) {
  static const NameMap map = caseMap(
      {"altGlyph", "altGlyphDef", "altGlyphItem", "animateColor", "animateMotion",
       "animateTransform", "clipPath", "feBlend", "feColorMatrix", "feComponentTransfer",
       "feComposite", "feConvolveMatrix", "feDiffuseLighting", "feDisplacementMap",
       "feDistantLight", "feDropShadow", "feFlood", "feFuncA", "feFuncB", "feFuncG", "feFuncR",
       "feGaussianBlur", "feImage", "feMerge", "feMergeNode", "feMorphology", "feOffset",
       "fePointLight", "feSpecularLighting", "feSpotLight", "feTile", "feTurbulence",
       "foreignObject", "glyphRef", "linearGradient", "radialGradient", "textPath"});
  adjust(name, map);
}

void adjustSvgAttribute(Atom& name) {
  static const NameMap map = caseMap(
      {"attributeName", "attributeType", "baseFrequency", "baseProfile", "calcMode",
       "clipPathUnits", "diffuseConstant", "edgeMode", "filterUnits", "glyphRef",
       "gradientTransform", "gradientUnits", "kernelMatrix", "kernelUnitLength", "keyPoints",
       "keySplines", "keyTimes", "lengthAdjust", "limitingConeAngle", "markerHeight",
       "markerUnits", "markerWidth", "maskContentUnits", "maskUnits", "numOctaves", "pathLength",
       "patternContentUnits", "patternTransform", "patternUnits", "pointsAtX", "pointsAtY",
       "pointsAtZ", "preserveAlpha", "preserveAspectRatio", "primitiveUnits", "refX", "refY",
       "repeatCount", "repeatDur", "requiredExtensions", "requiredFeatures", "specularConstant",
       "specularExponent", "spreadMethod", "startOffset", "stdDeviation", "stitchTiles",
       "surfaceScale", "systemLanguage", "tableValues", "targetX", "targetY", "textLength",
       "viewBox", "viewTarget", "xChannelSelector", "yChannelSelector", "zoomAndPan"});
  adjust(name, map);
}

// Public identifiers, in lower case, whose start means quirks mode.
constexpr std::string_view kQuirksPrefixes[] = {
    "+//silmaril//dtd html pro v0r11 19970101//",
    "-//as//dtd html 3.0 aswedit + extensions//",
    "-//advasoft ltd//dtd html 3.0 aswedit + extensions//",
    "-//ietf//dtd html 2.0 level 1//",
    "-//ietf//dtd html 2.0 level 2//",
    "-//ietf//dtd html 2.0 strict level 1//",
    "-//ietf//dtd html 2.0 strict level 2//",
    "-//ietf//dtd html 2.0 strict//",
    "-//ietf//dtd html 2.0//",
    "-//ietf//dtd html 2.1e//",
    "-//ietf//dtd html 3.0//",
    "-//ietf//dtd html 3.2 final//",
    "-//ietf//dtd html 3.2//",
    "-//ietf//dtd html 3//",
    "-//ietf//dtd html level 0//",
    "-//ietf//dtd html level 1//",
    "-//ietf//dtd html level 2//",
    "-//ietf//dtd html level 3//",
    "-//ietf//dtd html strict level 0//",
    "-//ietf//dtd html strict level 1//",
    "-//ietf//dtd html strict level 2//",
    "-//ietf//dtd html strict level 3//",
    "-//ietf//dtd html strict//",
    "-//ietf//dtd html//",
    "-//metrius//dtd metrius presentational//",
    "-//microsoft//dtd internet explorer 2.0 html strict//",
    "-//microsoft//dtd internet explorer 2.0 html//",
    "-//microsoft//dtd internet explorer 2.0 tables//",
    "-//microsoft//dtd internet explorer 3.0 html strict//",
    "-//microsoft//dtd internet explorer 3.0 html//",
    "-//microsoft//dtd internet explorer 3.0 tables//",
    "-//netscape comm. corp.//dtd html//",
    "-//netscape comm. corp.//dtd strict html//",
    "-//o'reilly and associates//dtd html 2.0//",
    "-//o'reilly and associates//dtd html extended 1.0//",
    "-//o'reilly and associates//dtd html extended relaxed 1.0//",
    "-//sq//dtd html 2.0 hotmetal + extensions//",
    "-//softquad software//dtd hotmetal pro 6.0::19990601::extensions to html 4.0//",
    "-//softquad//dtd hotmetal pro 4.0::19971010::extensions to html 4.0//",
    "-//spyglass//dtd html 2.0 extended//",
    "-//sun microsystems corp.//dtd hotjava html//",
    "-//sun microsystems corp.//dtd hotjava strict html//",
    "-//w3c//dtd html 3 1995-03-24//",
    "-//w3c//dtd html 3.2 draft//",
    "-//w3c//dtd html 3.2 final//",
    "-//w3c//dtd html 3.2//",
    "-//w3c//dtd html 3.2s draft//",
    "-//w3c//dtd html 4.0 frameset//",
    "-//w3c//dtd html 4.0 transitional//",
    "-//w3c//dtd html experimental 19960712//",
    "-//w3c//dtd html experimental 970421//",
    "-//w3c//dtd w3 html//",
    "-//w3o//dtd w3 html 3.0//",
    "-//webtechs//dtd mozilla html 2.0//",
    "-//webtechs//dtd mozilla html//",
};

dom::QuirksMode quirksMode(const Token& doctype) {
  const std::string publicId = toAsciiLower(doctype.publicId.value_or(""));
  const std::string systemId = toAsciiLower(doctype.systemId.value_or(""));
  const auto starts = [&](std::string_view prefix) { return publicId.starts_with(prefix); };
  const bool html401 = starts("-//w3c//dtd html 4.01 frameset//") ||
                       starts("-//w3c//dtd html 4.01 transitional//");
  if (doctype.forceQuirks || doctype.name != "html" ||
      publicId == "-//w3o//dtd w3 html strict 3.0//en//" ||
      publicId == "-/w3c/dtd html 4.0 transitional/en" || publicId == "html" ||
      systemId == "http://www.ibm.com/data/dtd/v11/ibmxhtml1-transitional.dtd" ||
      std::any_of(std::begin(kQuirksPrefixes), std::end(kQuirksPrefixes), starts) ||
      (html401 && systemId.empty())) {
    return dom::QuirksMode::Full;
  }
  if (html401 || starts("-//w3c//dtd xhtml 1.0 frameset//") ||
      starts("-//w3c//dtd xhtml 1.0 transitional//")) {
    return dom::QuirksMode::Limited;
  }
  return dom::QuirksMode::None;
}

bool sameAttributes(const std::vector<dom::Attribute>& a, const std::vector<dom::Attribute>& b) {
  return a.size() == b.size() && std::all_of(a.begin(), a.end(), [&](const dom::Attribute& x) {
           return std::any_of(b.begin(), b.end(), [&](const dom::Attribute& y) {
             return x.name == y.name && x.value == y.value;
           });
         });
}

}  // namespace

namespace {
constexpr TagSet kFormControls = {Tag::Button, Tag::Fieldset, Tag::Img,    Tag::Input,
                                  Tag::Object, Tag::Select,   Tag::Textarea};
}

TreeBuilder::Open::Open(Element& e) : element(&e) {
  const std::string& name = e.name().str();
  switch (e.ns()) {
    case Namespace::Html:
      tag = tagFromName(e.name());
      special = kSpecial.has(tag);
      break;
    case Namespace::Svg:
      htmlIntegration = name == "foreignObject" || name == "desc" || name == "title";
      special = htmlIntegration;
      break;
    case Namespace::Other: break;
    case Namespace::MathMl:
      mathTextIntegration =
          name == "mi" || name == "mo" || name == "mn" || name == "ms" || name == "mtext";
      mathAnnotation = name == "annotation-xml";
      if (const std::string* encoding = e.attribute("encoding"); mathAnnotation && encoding) {
        htmlIntegration = equalsIgnoreAsciiCase(*encoding, "text/html") ||
                          equalsIgnoreAsciiCase(*encoding, "application/xhtml+xml");
      }
      special = mathTextIntegration || mathAnnotation;
      break;
  }
}

TreeBuilder::TreeBuilder(dom::Document& document, ParserOptions options, Element* context)
    : document_(document), options_(options), tokenizer_(*this), isFragment_(context != nullptr) {
  if (!context) return;
  context_ = Open(*context);
  stackBottom_ = &document_.createElement("html");
  push(*stackBottom_);
  switch (context_.tag) {
    case Tag::Title:
    case Tag::Textarea: tokenizer_.setContent(Tokenizer::Content::Rcdata); break;
    case Tag::Style:
    case Tag::Xmp:
    case Tag::Iframe:
    case Tag::Noembed:
    case Tag::Noframes: tokenizer_.setContent(Tokenizer::Content::Rawtext); break;
    case Tag::Script: tokenizer_.setContent(Tokenizer::Content::ScriptData); break;
    case Tag::Noscript:
      if (options_.scripting) tokenizer_.setContent(Tokenizer::Content::Rawtext);
      break;
    case Tag::Plaintext: tokenizer_.setContent(Tokenizer::Content::Plaintext); break;
    default: break;
  }
  if (context_.tag == Tag::Template) templateModes_.push_back(Mode::InTemplate);
  resetInsertionMode();
  for (Element* e = context; e && !form_; e = e->parentElement()) {
    if (e->isHtml("form")) form_ = e;
  }
}

// ---- Dispatching ----

bool TreeBuilder::allowsCdata() const {
  return !stack_.empty() && adjustedCurrent().element->ns() != Namespace::Html;
}

void TreeBuilder::token(Token& token) {
  if (stopped_) return;
  token_ = &token;
  type_ = token.type;
  if (type_ == Token::Type::Text) {
    processText(token.text);
    return;
  }
  skipNewline_ = false;
  hasDuplicate_ = token.hasDuplicate;
  attributes_.clear();
  if (type_ == Token::Type::StartTag || type_ == Token::Type::EndTag) {
    name_ = Atom(token.name);
    tag_ = tagFromName(name_);
    for (Token::Attribute& a : token.attributes) {
      attributes_.push_back({Atom(a.name), std::move(a.value), Atom()});
    }
  } else {
    tag_ = Tag::Other;
  }
  process();
}

// The specification handles each character on its own. Here, pieces are as long
// as possible while all of their characters are treated alike.
void TreeBuilder::processText(std::string_view text) {
  if (skipNewline_ && text[0] == '\n') text.remove_prefix(1);
  skipNewline_ = false;
  while (!text.empty()) {
    const bool space = isHtmlSpace(text[0]);
    // These handle white space like other text.
    const bool mixed = mode_ == Mode::InBody || mode_ == Mode::Text || mode_ == Mode::InCell ||
                       mode_ == Mode::InCaption || mode_ == Mode::InTemplate ||
                       !usesHtmlRules();
    const auto end = std::find_if(text.begin(), text.end(), [&](char c) {
      if (text[0] == '\0' || c == '\0') return c != text[0];
      return !mixed && isHtmlSpace(c) != space;
    });
    text_ = text.substr(0, static_cast<size_t>(end - text.begin()));
    textKind_ = text[0] == '\0' ? TextKind::Nul
                : space && !mixed ? TextKind::Space
                                  : TextKind::Mixed;
    process();
    text.remove_prefix(text_.size());
  }
}

void TreeBuilder::process() {
  if (stack_.size() >= kMaxOpenElements &&
      isStart(TagSet{Tag::Table, Tag::Template, Tag::Frameset})) {
    return;  // see kStructural
  }
  do {
    reprocess_ = false;
    if (usesHtmlRules()) {
      processByMode(mode_);
    } else {
      foreignContent();
    }
  } while (reprocess_);
}

bool TreeBuilder::usesHtmlRules() const {
  if (stack_.empty() || type_ == Token::Type::Eof) return true;
  const Open& node = adjustedCurrent();
  if (node.element->ns() == Namespace::Html) return true;
  const bool start = type_ == Token::Type::StartTag;
  const bool text = type_ == Token::Type::Text;
  return (node.mathTextIntegration &&
          (text || (start && !(name_ == "mglyph" || name_ == "malignmark")))) ||
         (node.mathAnnotation && isStart(Tag::Svg)) || (node.htmlIntegration && (start || text));
}

void TreeBuilder::processByMode(Mode mode) {
  switch (mode) {
    case Mode::Initial: return initial();
    case Mode::BeforeHtml: return beforeHtml();
    case Mode::BeforeHead: return beforeHead();
    case Mode::InHead: return inHead();
    case Mode::InHeadNoscript: return inHeadNoscript();
    case Mode::AfterHead: return afterHead();
    case Mode::InBody: return inBody();
    case Mode::Text: return textMode();
    case Mode::InTable: return inTable();
    case Mode::InTableText: return inTableText();
    case Mode::InCaption: return inCaption();
    case Mode::InColumnGroup: return inColumnGroup();
    case Mode::InTableBody: return inTableBody();
    case Mode::InRow: return inRow();
    case Mode::InCell: return inCell();
    case Mode::InTemplate: return inTemplate();
    case Mode::AfterBody: return afterBody();
    case Mode::InFrameset: return inFrameset();
    case Mode::AfterFrameset: return afterFrameset();
    case Mode::AfterAfterBody: return afterAfterBody();
    case Mode::AfterAfterFrameset: return afterAfterFrameset();
  }
}

void TreeBuilder::reprocess(Mode mode) {
  mode_ = mode;
  reprocess_ = true;
}

bool TreeBuilder::insertIfComment(Node* parent) {
  Node* node;
  if (type_ == Token::Type::Comment) {
    node = &document_.createComment(std::move(token_->data));
  } else if (type_ == Token::Type::ProcessingInstruction) {
    node = &document_.createProcessingInstruction(std::move(token_->name),
                                                  std::move(token_->data));
  } else {
    return false;
  }
  insertAt(parent ? Place{parent, nullptr} : place(), *node);
  return true;
}

const std::string* TreeBuilder::attribute(std::string_view name) const {
  for (const dom::Attribute& a : attributes_) {
    if (a.name == name) return &a.value;
  }
  return nullptr;
}

void TreeBuilder::addMissingAttributes(Element& to) {
  for (const dom::Attribute& a : attributes_) {
    if (!to.hasAttribute(a.name.str())) to.setAttribute(a.name, a.value);
  }
}

// ---- Inserting ----

// The appropriate place for inserting a node.
TreeBuilder::Place TreeBuilder::place(Element* overrideTarget) const {
  Element* target = overrideTarget ? overrideTarget : current().element;
  if (fosterParenting_ && target->ns() == Namespace::Html &&
      kFosterParents.has(tagFromName(target->name()))) {
    size_t i = stack_.size() - 1;
    while (i > 0 && stack_[i].tag != Tag::Table && stack_[i].tag != Tag::Template) --i;
    if (i == 0) return {stackBottom_, nullptr};  // fragment case
    target = stack_[i].element;
    if (stack_[i].tag == Tag::Table) {
      if (target->parent()) return {target->parent(), target};
      target = stack_[i - 1].element;
    }
  }
  if (target->templateContents()) return {target->templateContents(), nullptr};
  return {target, nullptr};
}

void TreeBuilder::insertAt(Place place, Node& node) {
  // Misnested input must not make a node its own ancestor.
  if (node.firstChild() && node.contains(*place.parent)) return;
  place.parent->insertBefore(node, place.before);
}

void TreeBuilder::insertText(std::string_view text) {
  const Place at = place();
  if (at.parent->type() == dom::NodeType::Document) return;
  Node* before = at.before ? at.before->previousSibling() : at.parent->lastChild();
  if (dom::Text* existing = dom::asText(before)) {
    existing->data += text;
  } else {
    insertAt(at, document_.createText(std::string(text)));
  }
}

Element& TreeBuilder::create(Namespace ns, const Atom& name, const Attributes& attributes) {
  Element& e = document_.createElement(ns, name);
  for (const dom::Attribute& a : attributes) e.setAttribute(a.name, a.value, a.prefix);
  return e;
}

// Inserts an element and opens it.
Element& TreeBuilder::insertElement(Namespace ns, const Atom& name, const Attributes& attributes) {
  if (stack_.size() >= kMaxOpenElements && !kStructural.has(current().tag)) pop();
  // In a template nothing runs.
  dom::Observer* const observer = ns == Namespace::Html && !isFragment_ && dom::isCustomName(name.str()) && !isOpen(Tag::Template) ? document_.observer : nullptr;
  Element* const made = observer ? observer->createCustomElement(name) : nullptr;
  Element& e = made ? *made : create(ns, name, attributes);
  if (made) {
    for (const dom::Attribute& a : attributes) e.setAttribute(a.name, a.value, a.prefix);
  }
  if (e.isScript()) {
    e.isParserInserted = !isFragment_;
    e.isForceAsync = false;
    e.isAlreadyStarted = isFragment_;
    e.hadDuplicateAttribute = hasDuplicate_;
  }
  // One that extends another element says so.
  const std::string* const is = ns == Namespace::Html && !observer ? e.attribute("is") : nullptr;
  if (is) {
    e.setIsValue(Atom(*is));
    if (e.customState == dom::CustomState::None) e.customState = dom::CustomState::Undefined;
  }
  insertAt(place(), e);
  push(e);
  if (observer) observer->customElementInserted(e);
  if (is && !isFragment_ && document_.observer) document_.observer->customElementInserted(e);
  if (form_ && kFormControls.has(current().tag) && !e.hasAttribute("form") && !isOpen(Tag::Template) &&
      !form_->contains(e) && &form_->root() == &e.root()) {
    e.control().parserForm = form_;
  }
  return e;
}

std::vector<dom::Node*> TreeBuilder::nodes() const {
  std::vector<Node*> out{head_, form_, script_, stackBottom_, context_.element};
  for (const Open& o : stack_) out.push_back(o.element);
  for (const Formatting& f : formatting_) out.push_back(f.element);
  return out;
}

void TreeBuilder::insertVoid() {
  insertHtml();
  pop();
}

// The generic raw text and RCDATA element parsing algorithms.
void TreeBuilder::insertAndParseText(Tokenizer::Content content) {
  insertHtml();
  tokenizer_.setContent(content);
  originalMode_ = mode_;
  mode_ = Mode::Text;
}

void TreeBuilder::adjustForeignAttributes(Namespace ns) {
  static const Atom xlink("xlink"), xml("xml"), xmlns("xmlns");
  static const std::unordered_map<Atom, Atom> prefixes = {
      {Atom("xlink:actuate"), xlink}, {Atom("xlink:arcrole"), xlink},
      {Atom("xlink:href"), xlink},    {Atom("xlink:role"), xlink},
      {Atom("xlink:show"), xlink},    {Atom("xlink:title"), xlink},
      {Atom("xlink:type"), xlink},    {Atom("xml:lang"), xml},
      {Atom("xml:space"), xml},       {Atom("xmlns:xlink"), xmlns}};
  static const Atom definitionUrl("definitionURL");
  for (dom::Attribute& a : attributes_) {
    if (ns == Namespace::MathMl && a.name == "definitionurl") a.name = definitionUrl;
    if (ns == Namespace::Svg) adjustSvgAttribute(a.name);
    if (const auto it = prefixes.find(a.name); it != prefixes.end()) a.prefix = it->second;
  }
}

// ---- The stack of open elements ----

const TreeBuilder::Open& TreeBuilder::adjustedCurrent() const {
  return isFragment_ && stack_.size() == 1 ? context_ : current();
}

// The bottom of the stack is never popped, so every loop ends.
void TreeBuilder::popUntil(TagSet tags) {
  while (stack_.size() > 1) {
    const bool found = tags.has(current().tag);
    pop();
    if (found) return;
  }
}

void TreeBuilder::clearBackTo(TagSet context) {
  while (stack_.size() > 1 && !context.has(current().tag)) pop();
}

bool TreeBuilder::isOpen(Tag tag) const {
  return std::any_of(stack_.begin(), stack_.end(), [&](const Open& o) { return o.tag == tag; });
}

size_t TreeBuilder::stackIndex(const Element* e) const {
  for (size_t i = stack_.size(); i-- > 0;) {
    if (stack_[i].element == e) return i;
  }
  return kNone;
}

void TreeBuilder::removeFromStack(const Element* e) {
  std::erase_if(stack_, [&](const Open& o) { return o.element == e; });
}

bool TreeBuilder::boundsScope(const Open& o, Scope scope) {
  if (scope == Scope::Table) return kTableScope.has(o.tag);
  if (o.tag == Tag::Other) return o.special;  // foreign
  return kDefaultScope.has(o.tag) ||
         (scope == Scope::ListItem && (o.tag == Tag::Ol || o.tag == Tag::Ul)) ||
         (scope == Scope::Button && o.tag == Tag::Button);
}

bool TreeBuilder::inScope(TagSet tags, Scope scope) const {
  for (size_t i = stack_.size(); i-- > 0;) {
    if (tags.has(stack_[i].tag)) return true;
    if (boundsScope(stack_[i], scope)) return false;
  }
  return false;
}

bool TreeBuilder::inScope(const Element* e) const {
  for (size_t i = stack_.size(); i-- > 0;) {
    if (stack_[i].element == e) return true;
    if (boundsScope(stack_[i], Scope::Default)) return false;
  }
  return false;
}

void TreeBuilder::generateImpliedEndTags(Tag except) {
  while (kImpliedEnd.has(current().tag) && current().tag != except) pop();
}

// What most end tags do. Returns false if the tag is to be ignored.
bool TreeBuilder::endTagInScope(Scope scope, Tag exceptFromImplied) {
  if (!inScope({tag_}, scope)) return false;
  generateImpliedEndTags(exceptFromImplied);
  popUntil({tag_});
  return true;
}

void TreeBuilder::closeP() {
  generateImpliedEndTags(Tag::P);
  popUntil({Tag::P});
}

void TreeBuilder::closePInButtonScope() {
  if (inScope({Tag::P}, Scope::Button)) closeP();
}

void TreeBuilder::closeCell() {
  generateImpliedEndTags();
  popUntil(kCells);
  clearFormattingToMarker();
  mode_ = Mode::InRow;
}

void TreeBuilder::closeCaption() {
  generateImpliedEndTags();
  popUntil({Tag::Caption});
  clearFormattingToMarker();
  mode_ = Mode::InTable;
}

// A new list item ends an open one.
void TreeBuilder::closeListItem(TagSet items) {
  constexpr TagSet kTransparent = {Tag::Address, Tag::Div, Tag::P};
  for (size_t i = stack_.size(); i-- > 0;) {
    const Open& node = stack_[i];
    if (items.has(node.tag)) {
      const Tag tag = node.tag;
      generateImpliedEndTags(tag);
      popUntil({tag});
      return;
    }
    if (node.special && !kTransparent.has(node.tag)) return;
  }
}

void TreeBuilder::resetInsertionMode() {
  for (size_t i = stack_.size(); i-- > 0;) {
    const bool last = i == 0;
    const Tag tag = last && isFragment_ ? context_.tag : stack_[i].tag;
    if (kCells.has(tag) && !last) return void(mode_ = Mode::InCell);
    if (kRowGroups.has(tag)) return void(mode_ = Mode::InTableBody);
    switch (tag) {
      case Tag::Tr: mode_ = Mode::InRow; return;
      case Tag::Caption: mode_ = Mode::InCaption; return;
      case Tag::Colgroup: mode_ = Mode::InColumnGroup; return;
      case Tag::Table: mode_ = Mode::InTable; return;
      case Tag::Template: mode_ = templateModes_.back(); return;
      case Tag::Body: mode_ = Mode::InBody; return;
      case Tag::Frameset: mode_ = Mode::InFrameset; return;
      case Tag::Html: mode_ = head_ ? Mode::AfterHead : Mode::BeforeHead; return;
      case Tag::Head:
        if (last) break;
        mode_ = Mode::InHead;
        return;
      default: break;
    }
  }
  mode_ = Mode::InBody;
}

bool TreeBuilder::parsingTemplateContents() const {
  return context_.tag == Tag::Template || isOpen(Tag::Template);
}

void TreeBuilder::endTemplate() {
  while (kImpliedEndThorough.has(current().tag)) pop();
  popUntil({Tag::Template});
  clearFormattingToMarker();
  templateModes_.pop_back();
  resetInsertionMode();
}

void TreeBuilder::setTemplateMode(Mode mode) {
  templateModes_.back() = mode;
  reprocess(mode);
}

// ---- The list of active formatting elements ----

void TreeBuilder::pushFormatting(Element& e) {
  // The Noah's Ark clause: at most three of a kind.
  size_t same = 0;
  size_t count = 0;
  size_t earliestSame = 0;
  size_t i = formatting_.size();
  for (; i > 0 && formatting_[i - 1].element; --i, ++count) {
    const Formatting& f = formatting_[i - 1];
    if (f.tag == tag_ && sameAttributes(f.attributes, attributes_)) {
      ++same;
      earliestSame = i - 1;
    }
  }
  if (same >= 3) {
    formatting_.erase(formatting_.begin() + static_cast<ptrdiff_t>(earliestSame));
  } else if (count >= kMaxFormattingElements) {
    formatting_.erase(formatting_.begin() + static_cast<ptrdiff_t>(i));
  }
  formatting_.push_back({&e, tag_, attributes_});
}

void TreeBuilder::reconstructFormatting() {
  size_t i = formatting_.size();
  while (i > 0 && formatting_[i - 1].element && !isOpen(formatting_[i - 1].element)) --i;
  for (; i < formatting_.size(); ++i) {
    Formatting& f = formatting_[i];
    f.element = &insertElement(Namespace::Html, tagName(f.tag), f.attributes);
  }
}

void TreeBuilder::clearFormattingToMarker() {
  while (!formatting_.empty()) {
    const bool marker = !formatting_.back().element;
    formatting_.pop_back();
    if (marker) return;
  }
}

void TreeBuilder::insertFormatting() { pushFormatting(insertHtml()); }

size_t TreeBuilder::formattingIndex(const Element* e) const {
  for (size_t i = formatting_.size(); i-- > 0;) {
    if (formatting_[i].element == e) return i;
  }
  return kNone;
}

void TreeBuilder::removeFormatting(const Element* e) {
  std::erase_if(formatting_, [&](const Formatting& f) { return f.element == e; });
}

// Handles a misnested formatting element such as <b><p></b></p>: closes it
// around the block and reopens it inside.
void TreeBuilder::adoptionAgency() {
  if (current().tag == tag_ && formattingIndex(current().element) == kNone) {
    pop();
    return;
  }
  const auto at = [](size_t i) { return static_cast<ptrdiff_t>(i); };
  for (int outer = 0; outer < 8; ++outer) {
    size_t formatting = formatting_.size();
    do {
      if (formatting == 0 || !formatting_[formatting - 1].element) return anyOtherEndTag();
      --formatting;
    } while (formatting_[formatting].tag != tag_);
    Element* const element = formatting_[formatting].element;
    const size_t position = stackIndex(element);
    if (position == kNone) return removeFormatting(element);
    if (!inScope(element)) return;

    size_t i = position + 1;
    while (i < stack_.size() && !stack_[i].special) ++i;
    if (i == stack_.size()) {
      stack_.erase(stack_.begin() + at(position), stack_.end());
      return removeFormatting(element);
    }
    Element& furthestBlock = *stack_[i].element;
    Element& commonAncestor = *stack_[position - 1].element;

    // Where the reopened element goes in the list, while `element` is still there.
    size_t bookmark = formatting + 1;
    Element* last = &furthestBlock;
    for (int inner = 1;; ++inner) {
      if (--i == position) break;
      const Element* node = stack_[i].element;
      size_t entry = formattingIndex(node);
      if (inner > 3 && entry != kNone) {
        formatting_.erase(formatting_.begin() + at(entry));
        if (entry < bookmark) --bookmark;
        if (entry < formatting) --formatting;
        entry = kNone;
      }
      if (entry == kNone) {
        stack_.erase(stack_.begin() + at(i));
        continue;
      }
      Element& clone = create(Namespace::Html, node->name(), formatting_[entry].attributes);
      formatting_[entry].element = &clone;
      stack_[i] = Open(clone);
      if (last == &furthestBlock) bookmark = entry + 1;
      insertAt({&clone, nullptr}, *last);
      last = &clone;
    }
    insertAt(place(&commonAncestor), *last);

    Formatting reopened = std::move(formatting_[formatting]);
    Element& clone = create(Namespace::Html, element->name(), reopened.attributes);
    while (Node* child = furthestBlock.firstChild()) clone.append(*child);
    furthestBlock.append(clone);
    reopened.element = &clone;
    formatting_.erase(formatting_.begin() + at(formatting));
    if (formatting < bookmark) --bookmark;
    formatting_.insert(formatting_.begin() + at(bookmark), std::move(reopened));
    removeFromStack(element);
    stack_.insert(stack_.begin() + at(stackIndex(&furthestBlock) + 1), Open(clone));
  }
}

// ---- Insertion modes ----

void TreeBuilder::initial() {
  if (isText(TextKind::Space) || insertIfComment(&document_)) return;
  if (type_ == Token::Type::Doctype) {
    document_.quirksMode = quirksMode(*token_);
    document_.append(document_.createDocumentType(token_->name, token_->publicId.value_or(""),
                                                  token_->systemId.value_or("")));
    mode_ = Mode::BeforeHtml;
    return;
  }
  document_.quirksMode = dom::QuirksMode::Full;
  reprocess(Mode::BeforeHtml);
}

void TreeBuilder::beforeHtml() {
  if (isText(TextKind::Space) || insertIfComment(&document_)) return;
  if (type_ == Token::Type::Doctype) return;
  if (type_ == Token::Type::EndTag && !isEnd({Tag::Head, Tag::Body, Tag::Html, Tag::Br})) return;
  const bool explicitTag = isStart(Tag::Html);
  stackBottom_ =
      &create(Namespace::Html, tagName(Tag::Html), explicitTag ? attributes_ : Attributes());
  document_.append(*stackBottom_);
  push(*stackBottom_);
  mode_ = Mode::BeforeHead;
  reprocess_ = !explicitTag;
}

void TreeBuilder::beforeHead() {
  if (isText(TextKind::Space) || insertIfComment()) return;
  if (type_ == Token::Type::Doctype) return;
  if (isStart(Tag::Html)) return inBody();
  if (type_ == Token::Type::EndTag && !isEnd({Tag::Head, Tag::Body, Tag::Html, Tag::Br})) return;
  const bool explicitTag = isStart(Tag::Head);
  head_ = explicitTag ? &insertHtml() : &insertHtml(Tag::Head);
  mode_ = Mode::InHead;
  reprocess_ = !explicitTag;
}

void TreeBuilder::inHead() {
  if (isText(TextKind::Space)) return insertText(text_);
  if (insertIfComment() || type_ == Token::Type::Doctype) return;
  if (type_ == Token::Type::StartTag) {
    switch (tag_) {
      case Tag::Html: return inBody();
      case Tag::Base:
      case Tag::Basefont:
      case Tag::Bgsound:
      case Tag::Link:
      case Tag::Meta: return insertVoid();
      case Tag::Title: return insertAndParseText(Tokenizer::Content::Rcdata);
      case Tag::Noframes:
      case Tag::Style: return insertAndParseText(Tokenizer::Content::Rawtext);
      case Tag::Script: return insertAndParseText(Tokenizer::Content::ScriptData);
      case Tag::Noscript:
        if (options_.scripting) return insertAndParseText(Tokenizer::Content::Rawtext);
        insertHtml();
        mode_ = Mode::InHeadNoscript;
        return;
      case Tag::Template:
        if (!openShadow()) insertHtml();
        pushMarker();
        framesetOk_ = false;
        mode_ = Mode::InTemplate;
        templateModes_.push_back(Mode::InTemplate);
        return;
      case Tag::Head: return;
      default: break;
    }
  }
  if (type_ == Token::Type::EndTag) {
    if (tag_ == Tag::Head) {
      pop();
      mode_ = Mode::AfterHead;
      return;
    }
    if (tag_ == Tag::Template) {
      if (isOpen(Tag::Template)) endTemplate();
      return;
    }
    if (!isEnd({Tag::Body, Tag::Html, Tag::Br})) return;
  }
  pop();
  reprocess(Mode::AfterHead);
}

// A <template> that stands for the shadow root of the element it is in. It is open
// from now on, but not in the tree.
bool TreeBuilder::openShadow() {
  if (!options_.hasShadows || stack_.size() < (isFragment_ ? 2u : 1u)) return false;
  Element& host = *current().element;
  const auto find = [&](std::string_view name) -> const std::string* {
    for (const dom::Attribute& a : attributes_) {
      if (a.name == name) return &a.value;
    }
    return nullptr;
  };
  const std::string* const mode = find("shadowrootmode");
  if (!mode) return false;
  const bool isPublic = equalsIgnoreAsciiCase(*mode, "open");
  if (!isPublic && !equalsIgnoreAsciiCase(*mode, "closed")) return false;
  if (!dom::canHaveShadow(host) || host.shadowRoot() || host.templateContents()) return false;
  if (document_.observer && !document_.observer->mayHaveShadow(host)) return false;
  const std::string* const slots = find("shadowrootslotassignment");
  dom::DocumentFragment& shadow = host.attachShadow({.isOpen = isPublic,
                                                     .delegatesFocus = find("shadowrootdelegatesfocus") != nullptr,
                                                     .isManual = slots && equalsIgnoreAsciiCase(*slots, "manual"),
                                                     .isClonable = find("shadowrootclonable") != nullptr,
                                                     .isSerializable = find("shadowrootserializable") != nullptr});
  shadow.isDeclarative = shadow.isAvailableToInternals = true;
  Element& e = create(Namespace::Html, Atom("template"), attributes_);
  e.setTemplateContents(shadow);
  push(e);
  return true;
}

void TreeBuilder::inHeadNoscript() {
  if (type_ == Token::Type::Doctype) return;
  if (isStart(Tag::Html)) return inBody();
  if (isEnd(Tag::Noscript)) {
    pop();
    mode_ = Mode::InHead;
    return;
  }
  if (isText(TextKind::Space) || type_ == Token::Type::Comment ||
      type_ == Token::Type::ProcessingInstruction ||
      isStart({Tag::Basefont, Tag::Bgsound, Tag::Link, Tag::Meta, Tag::Noframes, Tag::Style})) {
    return inHead();
  }
  if (isStart({Tag::Head, Tag::Noscript})) return;
  if (type_ == Token::Type::EndTag && tag_ != Tag::Br) return;
  pop();
  reprocess(Mode::InHead);
}

void TreeBuilder::afterHead() {
  if (isText(TextKind::Space)) return insertText(text_);
  if (insertIfComment() || type_ == Token::Type::Doctype) return;
  if (type_ == Token::Type::StartTag) {
    if (tag_ == Tag::Html) return inBody();
    if (tag_ == Tag::Body) {
      insertHtml();
      framesetOk_ = false;
      mode_ = Mode::InBody;
      return;
    }
    if (tag_ == Tag::Frameset) {
      insertHtml();
      mode_ = Mode::InFrameset;
      return;
    }
    if (kHeadContent.has(tag_)) {
      push(*head_);
      inHead();
      removeFromStack(head_);
      return;
    }
    if (tag_ == Tag::Head) return;
  }
  if (type_ == Token::Type::EndTag) {
    if (tag_ == Tag::Template) return inHead();
    if (!isEnd({Tag::Body, Tag::Html, Tag::Br})) return;
  }
  insertHtml(Tag::Body);
  framesetOk_ = true;
  reprocess(Mode::InBody);
}

void TreeBuilder::inBodyText(std::string_view text) {
  reconstructFormatting();
  insertText(text);
  if (!std::all_of(text.begin(), text.end(), isHtmlSpace)) framesetOk_ = false;
}

void TreeBuilder::inBody() {
  switch (type_) {
    case Token::Type::Text:
      if (textKind_ != TextKind::Nul) inBodyText(text_);
      return;
    case Token::Type::Comment:
    case Token::Type::ProcessingInstruction: insertIfComment(); return;
    case Token::Type::Doctype: return;
    case Token::Type::StartTag: return inBodyStartTag();
    case Token::Type::EndTag: return inBodyEndTag();
    case Token::Type::Eof:
      if (!templateModes_.empty()) return inTemplate();
      stopped_ = true;
      return;
  }
}

void TreeBuilder::inBodyStartTag() {
  switch (tag_) {
    case Tag::Html:
      if (!isOpen(Tag::Template)) addMissingAttributes(*stackBottom_);
      return;
    case Tag::Base:
    case Tag::Basefont:
    case Tag::Bgsound:
    case Tag::Link:
    case Tag::Meta:
    case Tag::Noframes:
    case Tag::Script:
    case Tag::Style:
    case Tag::Template:
    case Tag::Title: return inHead();
    case Tag::Body:
      if (stack_.size() < 2 || stack_[1].tag != Tag::Body || isOpen(Tag::Template)) return;
      framesetOk_ = false;
      addMissingAttributes(*stack_[1].element);
      return;
    case Tag::Frameset:
      if (stack_.size() < 2 || stack_[1].tag != Tag::Body || !framesetOk_) return;
      stack_[1].element->remove();
      stack_.resize(1);
      insertHtml();
      mode_ = Mode::InFrameset;
      return;

    case Tag::Address:
    case Tag::Article:
    case Tag::Aside:
    case Tag::Blockquote:
    case Tag::Center:
    case Tag::Details:
    case Tag::Dialog:
    case Tag::Dir:
    case Tag::Div:
    case Tag::Dl:
    case Tag::Fieldset:
    case Tag::Figcaption:
    case Tag::Figure:
    case Tag::Footer:
    case Tag::Header:
    case Tag::Hgroup:
    case Tag::Main:
    case Tag::Menu:
    case Tag::Nav:
    case Tag::Ol:
    case Tag::P:
    case Tag::Search:
    case Tag::Section:
    case Tag::Summary:
    case Tag::Ul:
      closePInButtonScope();
      insertHtml();
      return;
    case Tag::H1:
    case Tag::H2:
    case Tag::H3:
    case Tag::H4:
    case Tag::H5:
    case Tag::H6:
      closePInButtonScope();
      if (kHeadings.has(current().tag)) pop();
      insertHtml();
      return;
    case Tag::Pre:
    case Tag::Listing:
      closePInButtonScope();
      insertHtml();
      skipNewline_ = true;
      framesetOk_ = false;
      return;
    case Tag::Form: {
      const bool inTemplate = parsingTemplateContents();
      if (form_ && !inTemplate) return;
      closePInButtonScope();
      Element& form = insertHtml();
      if (!inTemplate) form_ = &form;
      return;
    }
    case Tag::Li:
    case Tag::Dd:
    case Tag::Dt:
      framesetOk_ = false;
      closeListItem(tag_ == Tag::Li ? TagSet{Tag::Li} : TagSet{Tag::Dd, Tag::Dt});
      closePInButtonScope();
      insertHtml();
      return;
    case Tag::Plaintext:
      closePInButtonScope();
      insertHtml();
      tokenizer_.setContent(Tokenizer::Content::Plaintext);
      return;
    case Tag::Button:
      if (inScope({Tag::Button})) {
        generateImpliedEndTags();
        popUntil({Tag::Button});
      }
      reconstructFormatting();
      insertHtml();
      framesetOk_ = false;
      return;

    case Tag::A:
      for (size_t i = formatting_.size(); i > 0 && formatting_[i - 1].element; --i) {
        if (formatting_[i - 1].tag != Tag::A) continue;
        const Element* existing = formatting_[i - 1].element;
        adoptionAgency();
        removeFormatting(existing);
        removeFromStack(existing);
        break;
      }
      reconstructFormatting();
      insertFormatting();
      return;
    case Tag::B:
    case Tag::Big:
    case Tag::Code:
    case Tag::Em:
    case Tag::Font:
    case Tag::I:
    case Tag::S:
    case Tag::Small:
    case Tag::Strike:
    case Tag::Strong:
    case Tag::Tt:
    case Tag::U:
      reconstructFormatting();
      insertFormatting();
      return;
    case Tag::Nobr:
      reconstructFormatting();
      if (inScope({Tag::Nobr})) {
        adoptionAgency();
        reconstructFormatting();
      }
      insertFormatting();
      return;
    case Tag::Applet:
    case Tag::Marquee:
    case Tag::Object:
      reconstructFormatting();
      insertHtml();
      pushMarker();
      framesetOk_ = false;
      return;

    case Tag::Table:
      if (document_.quirksMode != dom::QuirksMode::Full) closePInButtonScope();
      insertHtml();
      framesetOk_ = false;
      mode_ = Mode::InTable;
      return;
    case Tag::Image:
      tag_ = Tag::Img;
      name_ = tagName(tag_);
      [[fallthrough]];
    case Tag::Area:
    case Tag::Br:
    case Tag::Embed:
    case Tag::Img:
    case Tag::Keygen:
    case Tag::Wbr:
      reconstructFormatting();
      insertVoid();
      framesetOk_ = false;
      return;
    case Tag::Input: {
      if (context_.tag == Tag::Select) return;
      if (inScope({Tag::Select})) popUntil({Tag::Select});
      reconstructFormatting();
      insertVoid();
      const std::string* type = attribute("type");
      if (!type || !equalsIgnoreAsciiCase(*type, "hidden")) framesetOk_ = false;
      return;
    }
    case Tag::Param:
    case Tag::Source:
    case Tag::Track: return insertVoid();
    case Tag::Hr:
      closePInButtonScope();
      if (inScope({Tag::Select})) generateImpliedEndTags();
      insertVoid();
      framesetOk_ = false;
      return;

    case Tag::Textarea:
      insertAndParseText(Tokenizer::Content::Rcdata);
      skipNewline_ = true;
      framesetOk_ = false;
      return;
    case Tag::Xmp:
      closePInButtonScope();
      reconstructFormatting();
      framesetOk_ = false;
      return insertAndParseText(Tokenizer::Content::Rawtext);
    case Tag::Iframe:
      framesetOk_ = false;
      return insertAndParseText(Tokenizer::Content::Rawtext);
    case Tag::Noembed: return insertAndParseText(Tokenizer::Content::Rawtext);
    case Tag::Noscript:
      if (options_.scripting) return insertAndParseText(Tokenizer::Content::Rawtext);
      break;

    case Tag::Select:
      if (context_.tag == Tag::Select) return;
      if (inScope({Tag::Select})) return popUntil({Tag::Select});
      reconstructFormatting();
      insertHtml();
      framesetOk_ = false;
      return;
    case Tag::Option:
    case Tag::Optgroup:
      if (inScope({Tag::Select})) {
        generateImpliedEndTags(tag_ == Tag::Option ? Tag::Optgroup : Tag::Other);
      } else if (current().tag == Tag::Option) {
        pop();
      }
      break;
    case Tag::Rb:
    case Tag::Rtc:
    case Tag::Rp:
    case Tag::Rt:
      if (inScope({Tag::Ruby})) {
        generateImpliedEndTags(tag_ == Tag::Rp || tag_ == Tag::Rt ? Tag::Rtc : Tag::Other);
      }
      insertHtml();
      return;

    case Tag::Math:
    case Tag::Svg: {
      const Namespace ns = tag_ == Tag::Svg ? Namespace::Svg : Namespace::MathMl;
      reconstructFormatting();
      adjustForeignAttributes(ns);
      insertElement(ns, name_, attributes_);
      if (token_->selfClosing) pop();
      return;
    }
    case Tag::Caption:
    case Tag::Col:
    case Tag::Colgroup:
    case Tag::Frame:
    case Tag::Head:
    case Tag::Tbody:
    case Tag::Td:
    case Tag::Tfoot:
    case Tag::Th:
    case Tag::Thead:
    case Tag::Tr: return;
    default: break;
  }
  reconstructFormatting();
  insertHtml();
}

void TreeBuilder::inBodyEndTag() {
  switch (tag_) {
    case Tag::Template: return inHead();
    case Tag::Body:
    case Tag::Html:
      if (!inScope({Tag::Body})) return;
      mode_ = Mode::AfterBody;
      reprocess_ = tag_ == Tag::Html;
      return;
    case Tag::Address:
    case Tag::Article:
    case Tag::Aside:
    case Tag::Blockquote:
    case Tag::Button:
    case Tag::Center:
    case Tag::Details:
    case Tag::Dialog:
    case Tag::Dir:
    case Tag::Div:
    case Tag::Dl:
    case Tag::Fieldset:
    case Tag::Figcaption:
    case Tag::Figure:
    case Tag::Footer:
    case Tag::Header:
    case Tag::Hgroup:
    case Tag::Listing:
    case Tag::Main:
    case Tag::Menu:
    case Tag::Nav:
    case Tag::Ol:
    case Tag::Pre:
    case Tag::Search:
    case Tag::Section:
    case Tag::Select:
    case Tag::Summary:
    case Tag::Ul: endTagInScope(Scope::Default, Tag::Other); return;
    case Tag::Form: {
      if (parsingTemplateContents()) {
        endTagInScope(Scope::Default, Tag::Other);
        return;
      }
      const Element* form = std::exchange(form_, nullptr);
      if (!form || !inScope(form)) return;
      generateImpliedEndTags();
      removeFromStack(form);
      return;
    }
    case Tag::P:
      if (!inScope({Tag::P}, Scope::Button)) insertHtml(Tag::P);
      closeP();
      return;
    case Tag::Li: endTagInScope(Scope::ListItem, Tag::Li); return;
    case Tag::Dd:
    case Tag::Dt: endTagInScope(Scope::Default, tag_); return;
    case Tag::H1:
    case Tag::H2:
    case Tag::H3:
    case Tag::H4:
    case Tag::H5:
    case Tag::H6:
      if (!inScope(kHeadings)) return;
      generateImpliedEndTags();
      popUntil(kHeadings);
      return;
    case Tag::A:
    case Tag::B:
    case Tag::Big:
    case Tag::Code:
    case Tag::Em:
    case Tag::Font:
    case Tag::I:
    case Tag::Nobr:
    case Tag::S:
    case Tag::Small:
    case Tag::Strike:
    case Tag::Strong:
    case Tag::Tt:
    case Tag::U: return adoptionAgency();
    case Tag::Applet:
    case Tag::Marquee:
    case Tag::Object:
      if (endTagInScope(Scope::Default, Tag::Other)) clearFormattingToMarker();
      return;
    case Tag::Br:  // as if it were a start tag
      attributes_.clear();
      reconstructFormatting();
      insertVoid();
      framesetOk_ = false;
      return;
    default: return anyOtherEndTag();
  }
}

void TreeBuilder::anyOtherEndTag() {
  for (size_t i = stack_.size(); i-- > 0;) {
    const Open& node = stack_[i];
    if (node.element->ns() == Namespace::Html && node.element->name() == name_) {
      // Implied end tags would only close what is closed here anyway.
      stack_.erase(stack_.begin() + static_cast<ptrdiff_t>(i), stack_.end());
      return;
    }
    if (node.special) return;
  }
}

// The parser waits until the current element, a script, has run.
void TreeBuilder::endScript() {
  if (!options_.scripting || isFragment_) return;
  script_ = current().element;
  tokenizer_.pause();
}

void TreeBuilder::textMode() {
  if (type_ == Token::Type::Text) return insertText(text_);
  if (current().tag == Tag::Script) {
    // One that the file ends in never runs.
    if (type_ == Token::Type::Eof) current().element->isAlreadyStarted = true;
    if (type_ == Token::Type::EndTag) endScript();
  }
  pop();
  mode_ = originalMode_;
  reprocess_ = type_ == Token::Type::Eof;
}

void TreeBuilder::inTable() {
  if (type_ == Token::Type::Text && (kFosterParents | TagSet{Tag::Template}).has(current().tag)) {
    pendingTableText_.clear();
    originalMode_ = mode_;
    return reprocess(Mode::InTableText);
  }
  if (insertIfComment() || type_ == Token::Type::Doctype) return;
  constexpr TagSet kContext = {Tag::Table, Tag::Template, Tag::Html};
  if (type_ == Token::Type::StartTag) {
    switch (tag_) {
      case Tag::Caption:
        clearBackTo(kContext);
        pushMarker();
        insertHtml();
        mode_ = Mode::InCaption;
        return;
      case Tag::Colgroup:
        clearBackTo(kContext);
        insertHtml();
        mode_ = Mode::InColumnGroup;
        return;
      case Tag::Col:
        clearBackTo(kContext);
        insertHtml(Tag::Colgroup);
        return reprocess(Mode::InColumnGroup);
      case Tag::Tbody:
      case Tag::Tfoot:
      case Tag::Thead:
        clearBackTo(kContext);
        insertHtml();
        mode_ = Mode::InTableBody;
        return;
      case Tag::Td:
      case Tag::Th:
      case Tag::Tr:
        clearBackTo(kContext);
        insertHtml(Tag::Tbody);
        return reprocess(Mode::InTableBody);
      case Tag::Table:
        if (!inScope({Tag::Table}, Scope::Table)) return;
        popUntil({Tag::Table});
        resetInsertionMode();
        reprocess_ = true;
        return;
      case Tag::Style:
      case Tag::Script:
      case Tag::Template: return inHead();
      case Tag::Input: {
        const std::string* type = attribute("type");
        if (type && equalsIgnoreAsciiCase(*type, "hidden")) return insertVoid();
        break;
      }
      case Tag::Form: {
        const bool inTemplate = parsingTemplateContents();
        if (form_ && !inTemplate) return;
        Element& form = insertHtml();
        if (!inTemplate) form_ = &form;
        pop();
        return;
      }
      default: break;
    }
  }
  if (type_ == Token::Type::EndTag) {
    if (tag_ == Tag::Table) {
      if (!inScope({Tag::Table}, Scope::Table)) return;
      popUntil({Tag::Table});
      return resetInsertionMode();
    }
    if (tag_ == Tag::Body || tag_ == Tag::Html || kTableParts.has(tag_)) return;
    if (tag_ == Tag::Template) return inHead();
  }
  if (type_ == Token::Type::Eof) return inBody();
  fosterParenting_ = true;
  inBody();
  fosterParenting_ = false;
}

void TreeBuilder::inTableText() {
  if (type_ == Token::Type::Text) {
    if (textKind_ != TextKind::Nul) pendingTableText_ += text_;
    return;
  }
  if (std::all_of(pendingTableText_.begin(), pendingTableText_.end(), isHtmlSpace)) {
    if (!pendingTableText_.empty()) insertText(pendingTableText_);
  } else {
    fosterParenting_ = true;
    inBodyText(pendingTableText_);
    fosterParenting_ = false;
  }
  pendingTableText_.clear();
  reprocess(originalMode_);
}

void TreeBuilder::inCaption() {
  const bool ended = isEnd(Tag::Caption);
  if (ended || isStart(kTableParts) || isEnd(Tag::Table)) {
    if (!inScope({Tag::Caption}, Scope::Table)) return;
    closeCaption();
    reprocess_ = !ended;
    return;
  }
  if (isEnd(TagSet{Tag::Body, Tag::Html} | kTableParts)) return;
  inBody();
}

void TreeBuilder::inColumnGroup() {
  if (isText(TextKind::Space)) return insertText(text_);
  if (insertIfComment() || type_ == Token::Type::Doctype) return;
  if (isStart(Tag::Html) || type_ == Token::Type::Eof) return inBody();
  if (isStart(Tag::Col)) return insertVoid();
  if (isEnd(Tag::Col)) return;
  if (isStart(Tag::Template) || isEnd(Tag::Template)) return inHead();
  if (current().tag != Tag::Colgroup) return;
  pop();
  mode_ = Mode::InTable;
  reprocess_ = !isEnd(Tag::Colgroup);
}

void TreeBuilder::inTableBody() {
  constexpr TagSet kContext = kRowGroups | TagSet{Tag::Template, Tag::Html};
  if (isStart(Tag::Tr)) {
    clearBackTo(kContext);
    insertHtml();
    mode_ = Mode::InRow;
    return;
  }
  if (isStart(kCells)) {
    clearBackTo(kContext);
    insertHtml(Tag::Tr);
    return reprocess(Mode::InRow);
  }
  const bool ended = isEnd(kRowGroups);
  if (ended || isStart(kTableParts) || isEnd(Tag::Table)) {
    if (!inScope(ended ? TagSet{tag_} : kRowGroups, Scope::Table)) return;
    clearBackTo(kContext);
    pop();
    mode_ = Mode::InTable;
    reprocess_ = !ended;
    return;
  }
  if (isEnd(TagSet{Tag::Body, Tag::Html} | kTableParts)) return;
  inTable();
}

void TreeBuilder::inRow() {
  constexpr TagSet kContext = {Tag::Tr, Tag::Template, Tag::Html};
  if (isStart(kCells)) {
    clearBackTo(kContext);
    insertHtml();
    mode_ = Mode::InCell;
    return pushMarker();
  }
  const bool ended = isEnd(Tag::Tr);
  if (ended || isStart(kTableParts) || isEnd(kRowGroups | TagSet{Tag::Table})) {
    if (isEnd(kRowGroups) && !inScope({tag_}, Scope::Table)) return;
    if (!inScope({Tag::Tr}, Scope::Table)) return;
    clearBackTo(kContext);
    pop();
    mode_ = Mode::InTableBody;
    reprocess_ = !ended;
    return;
  }
  if (isEnd(TagSet{Tag::Body, Tag::Html} | kTableParts)) return;
  inTable();
}

void TreeBuilder::inCell() {
  if (isEnd(kCells)) {
    if (!inScope({tag_}, Scope::Table)) return;
    generateImpliedEndTags();
    popUntil({tag_});
    clearFormattingToMarker();
    mode_ = Mode::InRow;
    return;
  }
  if (isStart(kTableParts)) {
    closeCell();
    reprocess_ = true;
    return;
  }
  if (isEnd({Tag::Body, Tag::Caption, Tag::Col, Tag::Colgroup, Tag::Html})) return;
  if (isEnd(kRowGroups | TagSet{Tag::Table, Tag::Tr})) {
    if (!inScope({tag_}, Scope::Table)) return;
    closeCell();
    reprocess_ = true;
    return;
  }
  inBody();
}

void TreeBuilder::inTemplate() {
  switch (type_) {
    case Token::Type::StartTag:
      if (kHeadContent.has(tag_)) return inHead();
      if (kRowGroups.has(tag_) || tag_ == Tag::Caption || tag_ == Tag::Colgroup) {
        return setTemplateMode(Mode::InTable);
      }
      if (tag_ == Tag::Col) return setTemplateMode(Mode::InColumnGroup);
      if (tag_ == Tag::Tr) return setTemplateMode(Mode::InTableBody);
      if (kCells.has(tag_)) return setTemplateMode(Mode::InRow);
      return setTemplateMode(Mode::InBody);
    case Token::Type::EndTag:
      if (tag_ == Tag::Template) inHead();
      return;
    case Token::Type::Eof:
      if (!isOpen(Tag::Template)) {  // fragment case
        stopped_ = true;
        return;
      }
      popUntil({Tag::Template});
      clearFormattingToMarker();
      templateModes_.pop_back();
      resetInsertionMode();
      reprocess_ = true;
      return;
    default: return inBody();
  }
}

void TreeBuilder::afterBody() {
  if (insertIfComment(stackBottom_) || type_ == Token::Type::Doctype) return;
  if (isText(TextKind::Space) || isStart(Tag::Html)) return inBody();
  if (isEnd(Tag::Html)) {
    if (!isFragment_) mode_ = Mode::AfterAfterBody;
    return;
  }
  if (type_ == Token::Type::Eof) {
    stopped_ = true;
    return;
  }
  reprocess(Mode::InBody);
}

void TreeBuilder::inFrameset() {
  if (isText(TextKind::Space)) return insertText(text_);
  if (insertIfComment()) return;
  if (isStart(Tag::Html)) return inBody();
  if (isStart(Tag::Frameset)) return void(insertHtml());
  if (isStart(Tag::Frame)) return insertVoid();
  if (isStart(Tag::Noframes)) return inHead();
  if (isEnd(Tag::Frameset) && stack_.size() > 1) {
    pop();
    if (!isFragment_ && current().tag != Tag::Frameset) mode_ = Mode::AfterFrameset;
  }
  if (type_ == Token::Type::Eof) stopped_ = true;
}

void TreeBuilder::afterFrameset() {
  if (isText(TextKind::Space)) return insertText(text_);
  if (insertIfComment()) return;
  if (isStart(Tag::Html)) return inBody();
  if (isStart(Tag::Noframes)) return inHead();
  if (isEnd(Tag::Html)) mode_ = Mode::AfterAfterFrameset;
  if (type_ == Token::Type::Eof) stopped_ = true;
}

void TreeBuilder::afterAfterBody() {
  if (insertIfComment(&document_) || type_ == Token::Type::Doctype) return;
  if (isText(TextKind::Space) || isStart(Tag::Html)) return inBody();
  if (type_ == Token::Type::Eof) {
    stopped_ = true;
    return;
  }
  reprocess(Mode::InBody);
}

void TreeBuilder::afterAfterFrameset() {
  if (insertIfComment(&document_)) return;
  if (isText(TextKind::Space) || isStart(Tag::Html)) return inBody();
  if (isStart(Tag::Noframes)) return inHead();
  if (type_ == Token::Type::Eof) stopped_ = true;
}

// ---- Foreign content ----

void TreeBuilder::foreignContent() {
  switch (type_) {
    case Token::Type::Text:
      if (textKind_ == TextKind::Nul) {
        std::string replaced;
        for (size_t i = 0; i < text_.size(); ++i) replaced += kReplacement;
        return insertText(replaced);
      }
      insertText(text_);
      if (!std::all_of(text_.begin(), text_.end(), isHtmlSpace)) framesetOk_ = false;
      return;
    case Token::Type::Comment:
    case Token::Type::ProcessingInstruction: insertIfComment(); return;
    case Token::Type::Doctype:
    case Token::Type::Eof: return;
    case Token::Type::StartTag:
    case Token::Type::EndTag: break;
  }
  if (isStart(kBreakout) || isEnd({Tag::Br, Tag::P}) ||
      (isStart(Tag::Font) && (attribute("color") || attribute("face") || attribute("size")))) {
    while (current().element->ns() != Namespace::Html && !current().mathTextIntegration &&
           !current().htmlIntegration) {
      pop();
    }
    return processByMode(mode_);
  }
  if (type_ == Token::Type::StartTag) return foreignStartTag();
  if (name_ == "script" && current().element->isScript()) {
    endScript();
    return pop();
  }

  for (size_t i = stack_.size(); i-- > 1;) {
    if (equalsIgnoreAsciiCase(stack_[i].element->name().str(), name_.str())) {
      stack_.erase(stack_.begin() + static_cast<ptrdiff_t>(i), stack_.end());
      return;
    }
    if (stack_[i - 1].element->ns() == Namespace::Html) return processByMode(mode_);
  }
}

void TreeBuilder::foreignStartTag() {
  const Namespace ns = adjustedCurrent().element->ns();
  if (ns == Namespace::Svg) adjustSvgTagName(name_);
  adjustForeignAttributes(ns);
  insertElement(ns, name_, attributes_);
  if (!token_->selfClosing) return;
  if (current().element->isScript()) endScript();
  pop();
}

}  // namespace twb::html
