#include "html/xml_parser.h"

#include <algorithm>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/strings.h"
#include "html/entities.h"
#include "html/utf8.h"

// https://www.w3.org/TR/xml/ and https://www.w3.org/TR/xml-names/
namespace twb::html {
namespace {

constexpr size_t kMaxDepth = 400;            // of elements
constexpr int kMaxNesting = 8;               // of entities
constexpr size_t kMaxExpanded = 1u << 20;    // that entities may add in all

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
bool isNameStart(char c) { return (isAsciiAlnum(c) && !isAsciiDigit(c)) || c == '_' || c == ':' || static_cast<unsigned char>(c) >= 0x80; }
bool isNamePart(char c) { return isNameStart(c) || isAsciiDigit(c) || c == '-' || c == '.'; }
bool isXmlChar(uint32_t c) {
  return c == 9 || c == 10 || c == 13 || (c >= 0x20 && c < 0xD800) || (c >= 0xE000 && c < 0xFFFE) || (c >= 0x10000 && c <= 0x10FFFF);
}

}  // namespace

struct XmlParser::Impl {
  Impl(dom::Document& d, bool scripting) : d_(d), top_(&d), scripting_(scripting) {}

  void run() {
    if (isDone_) return;
    if (!isStarted_) {
      isStarted_ = true;
      text_ = s_;
      if (text_.starts_with("\xEF\xBB\xBF")) text_.remove_prefix(3);
    }
    contents();
    if (!scripts_.empty() && error_.empty()) return;
    isDone_ = true;
    if (error_.empty() && top_ == &d_ && !d_.documentElement()) fail("there is no element");
    if (error_.empty()) return;
    XmlError e{std::move(error_)};
    const std::string_view before = std::string_view(s_).substr(0, errorAt_);
    e.line += static_cast<size_t>(std::count(before.begin(), before.end(), '\n'));
    e.column += before.size() - (before.rfind('\n') + 1);
    found_ = std::move(e);
  }

  struct Open {
    dom::Element* element;
    std::string name;    // as written
    size_t namespaces;   // how many there were outside of it
    int nesting;         // of the entity that it started in
  };
  struct Binding {
    std::string prefix, uri;
  };

  bool fail(std::string message) {
    if (!error_.empty()) return false;
    error_ = std::move(message);
    errorAt_ = nesting_ > 0 ? outside_ : at_;
    return false;
  }

  // ---- What is read; the replacement of an entity while that is ----

  bool atEnd() const { return at_ >= text_.size(); }
  char peek() const { return atEnd() ? '\0' : text_[at_]; }
  bool consume(std::string_view what) {
    if (!text_.substr(at_).starts_with(what)) return false;
    at_ += what.size();
    return true;
  }
  bool skipSpace() {
    const size_t before = at_;
    while (!atEnd() && isSpace(text_[at_])) ++at_;
    return at_ > before;
  }
  std::string_view name() {
    if (atEnd() || !isNameStart(peek())) return {};
    const size_t from = at_;
    while (!atEnd() && isNamePart(text_[at_])) ++at_;
    return text_.substr(from, at_ - from);
  }
  // Everything up to the end mark, which is consumed.
  std::optional<std::string_view> until(std::string_view end) {
    const size_t found = text_.find(end, at_);
    if (found == std::string_view::npos) return fail("'" + std::string(end) + "' is missing"), std::nullopt;
    const std::string_view out = text_.substr(at_, found - at_);
    at_ = found + end.size();
    return out;
  }
  std::optional<std::string_view> quoted() {
    const char quote = peek();
    if (quote != '"' && quote != '\'') return fail("a quoted value is expected"), std::nullopt;
    ++at_;
    return until(std::string_view(&quote, 1));
  }

  // Line ends are always one \n.
  static void addText(std::string& out, std::string_view s) {
    for (size_t i = 0; i < s.size(); ++i) {
      if (s[i] != '\r') {
        out += s[i];
      } else if (i + 1 == s.size() || s[i + 1] != '\n') {
        out += '\n';
      }
    }
  }

  // After "&". Characters go to `out`; the name of an entity is returned.
  std::optional<std::string_view> reference(std::string& out) {
    if (consume("#")) {
      const bool isHex = consume("x");
      const size_t from = at_;
      uint32_t c = 0;
      while (!atEnd() && peek() != ';') {
        const char digit = asciiLower(peek());
        const int v = isAsciiDigit(digit) ? digit - '0' : isHex && digit >= 'a' && digit <= 'f' ? digit - 'a' + 10 : -1;
        if (v < 0) return fail("this is no number of a character"), std::nullopt;
        c = std::min(c * (isHex ? 16u : 10u) + static_cast<uint32_t>(v), 0x110000u);
        ++at_;
      }
      if (at_ == from || !consume(";") || !isXmlChar(c)) return fail("there is no such character"), std::nullopt;
      appendUtf8(out, c);
      return std::string_view();
    }
    const std::string_view n = name();
    if (n.empty() || !consume(";")) return fail("'&' has no name and ';' after it"), std::nullopt;
    static constexpr std::pair<std::string_view, char> kBuiltIn[] = {{"lt", '<'}, {"gt", '>'}, {"amp", '&'}, {"quot", '"'}, {"apos", '\''}};
    for (const auto& [known, c] : kBuiltIn) {
      if (n != known) continue;
      out += c;
      return std::string_view();
    }
    return n;
  }

  // Runs `read` with the replacement of an entity as the text.
  template <typename Read>
  bool replaced(std::string_view n, std::string& out, Read read) {
    const auto it = entities_.find(std::string(n));
    if (it == entities_.end()) {
      // Those of HTML are in the document types of XHTML.
      if (hasDocumentType_) {
        const std::string wanted = std::string(n) + ";";
        const EntityMatch m = matchEntity(wanted);
        if (m.entity && m.length == wanted.size()) {
          addEntity(out, *m.entity);
          return true;
        }
      }
      return fail("there is no entity '" + std::string(n) + "'");
    }
    if (nesting_ >= kMaxNesting) return fail("the entities are nested too deep");
    expanded_ += it->second.size();
    if (expanded_ > kMaxExpanded) return fail("the entities are too large");
    if (nesting_ == 0) outside_ = at_;
    const std::string_view text = std::exchange(text_, it->second);
    const size_t at = std::exchange(at_, 0);
    ++nesting_;
    const bool isGood = read();
    --nesting_;
    text_ = text;
    at_ = at;
    return isGood;
  }

  // ---- Markup ----

  dom::Node& inside() {
    if (open_.empty()) return *top_;
    dom::Element& e = *open_.back().element;
    return e.templateContents() ? static_cast<dom::Node&>(*e.templateContents()) : e;
  }

  // Where a document has its one element, and no text.
  bool isOutside() const { return open_.empty() && top_ == &d_; }

  bool flush() {
    if (pending_.empty()) return true;
    if (isOutside()) {
      const bool isBlank = std::all_of(pending_.begin(), pending_.end(), isSpace);
      pending_.clear();
      return isBlank || fail("there is text outside of the element");
    }
    inside().append(d_.createText(std::exchange(pending_, {})));
    return true;
  }

  // Until the end of the text, or of an entity.
  bool contents() {
    const size_t depth = open_.size();
    while (!atEnd() && (nesting_ > 0 || scripts_.empty())) {
      const size_t next = std::min(text_.find_first_of("<&", at_), text_.size());
      const std::string_view plain = text_.substr(at_, next - at_);
      if (plain.find("]]>") != std::string_view::npos) return fail("']]>' must not be in text");
      for (const char c : plain) {
        if (static_cast<unsigned char>(c) < 0x20 && !isSpace(c)) return fail("there is a character that must not be there");
      }
      addText(pending_, plain);
      at_ = next;
      if (atEnd()) break;
      if (consume("&")) {
        const auto n = reference(pending_);
        if (!n) return false;
        if (!n->empty() && !replaced(*n, pending_, [&] { return contents(); })) return false;
        continue;
      }
      if (consume("<![CDATA[")) {
        if (isOutside()) return fail("there is text outside of the element");
        const auto s = until("]]>");
        if (!s) return false;
        if (!flush()) return false;
        std::string data;
        addText(data, *s);
        inside().append(d_.createCData(std::move(data)));
        continue;
      }
      if (!flush() || !markup()) return false;
    }
    if (nesting_ == 0 && !flush()) return false;
    if (nesting_ > 0 ? open_.size() != depth : atEnd() && scripts_.empty()) {
      if (!open_.empty()) return fail("<" + open_.back().name + "> is not closed");
    }
    return true;
  }

  bool markup() {
    if (consume("<!--")) {
      const auto s = until("-->");
      if (!s) return false;
      std::string data;
      addText(data, *s);
      inside().append(d_.createComment(std::move(data)));
      return true;
    }
    if (consume("<!DOCTYPE")) return documentType();
    if (consume("<?")) {
      const bool isFirst = at_ == 2 && nesting_ == 0;
      const std::string target(name());
      const auto s = until("?>");
      if (!s) return false;
      if (target.empty()) return fail("an instruction has no name");
      if (equalsIgnoreAsciiCase(target, "xml")) return isFirst || fail("the XML declaration must come first");
      std::string_view data = *s;
      while (!data.empty() && isSpace(data.front())) data.remove_prefix(1);
      inside().append(d_.createProcessingInstruction(target, std::string(data)));
      return true;
    }
    if (consume("</")) {
      const std::string_view n = name();
      skipSpace();
      if (open_.empty() || open_.back().name != n || open_.back().nesting != nesting_) return fail("</" + std::string(n) + "> closes nothing");
      if (!consume(">")) return fail("'>' is missing");
      bindings_.resize(open_.back().namespaces);
      ended(*open_.back().element);
      open_.pop_back();
      return true;
    }
    ++at_;
    return startTag();
  }

  void ended(dom::Element& e) {
    if (scripting_ && e.isScript()) scripts_.push_back(&e);
  }

  const std::string* uriOf(std::string_view prefix) const {
    static const std::string kXml(dom::kXmlUri);
    if (prefix == "xml") return &kXml;
    for (size_t i = bindings_.size(); i-- > 0;) {
      if (bindings_[i].prefix == prefix) return &bindings_[i].uri;
    }
    return nullptr;
  }

  // Into the prefix and the rest.
  static std::pair<std::string_view, std::string_view> split(std::string_view n) {
    const size_t colon = n.find(':');
    return colon == std::string_view::npos ? std::pair{std::string_view(), n} : std::pair{n.substr(0, colon), n.substr(colon + 1)};
  }
  static bool isQualified(std::string_view n) {
    const auto [prefix, local] = split(n);
    return !local.empty() && local.find(':') == std::string_view::npos && isNameStart(local[0]) && (n[0] != ':');
  }

  bool startTag() {
    const std::string tag(name());
    if (tag.empty() || !isQualified(tag)) return fail("the name of an element is expected");
    if (isOutside() && d_.documentElement()) return fail("there must be only one element outside of all others");
    if (open_.size() >= kMaxDepth) return fail("the elements are nested too deep");
    const size_t outside = bindings_.size();
    std::vector<std::pair<std::string, std::string>> attributes;
    bool isEmpty = false;
    while (true) {
      const bool hadSpace = skipSpace();
      if (consume(">")) break;
      if (consume("/>")) {
        isEmpty = true;
        break;
      }
      const std::string n(name());
      if (!hadSpace || n.empty() || !isQualified(n)) return fail("the name of an attribute is expected");
      skipSpace();
      if (!consume("=")) return fail("an attribute has no value");
      skipSpace();
      std::string value;
      if (!attributeValue(value)) return false;
      const auto [prefix, local] = split(n);
      if (n == "xmlns" || prefix == "xmlns") {
        if (prefix == "xmlns" && value.empty()) return fail("a prefix has no namespace");
        // These two belong to their own prefixes, and to nothing else.
        const std::string_view own = prefix == "xmlns" ? std::string_view(local) : std::string_view();
        if (value == dom::kXmlnsUri || own == "xmlns" || (value == dom::kXmlUri) != (own == "xml")) {
          return fail("this namespace belongs to another prefix");
        }
        bindings_.push_back({prefix.empty() ? std::string() : std::string(local), value});
      }
      attributes.emplace_back(n, std::move(value));
    }

    const auto [prefix, local] = split(tag);
    const std::string* uri = uriOf(prefix);
    if (!uri && !prefix.empty()) return fail("the prefix '" + std::string(prefix) + "' has no namespace");
    dom::Element& e = d_.createElement(uri ? std::string_view(*uri) : std::string_view(), Atom(prefix), Atom(local));
    for (auto& [n, value] : attributes) {
      const auto [p, l] = split(n);
      dom::Attribute a{Atom(n), std::move(value), Atom(p)};
      if (n == "xmlns" || p == "xmlns") {
        a.nsUri = Atom(dom::kXmlnsUri);
      } else if (!p.empty()) {
        const std::string* of = uriOf(p);
        if (!of) return fail("the prefix '" + std::string(p) + "' has no namespace");
        a.nsUri = Atom(*of);
      }
      if (e.hasAttribute(n)) return fail("the attribute '" + n + "' is there twice");
      e.setAttribute(std::move(a));
    }
    if (e.isScript()) {
      e.isParserInserted = scripting_;
      e.isAlreadyStarted = !scripting_;
    }
    inside().append(e);
    if (isEmpty) {
      bindings_.resize(outside);
      ended(e);
    } else {
      open_.push_back({&e, tag, outside, nesting_});
    }
    return true;
  }

  bool attributeValue(std::string& out) {
    const char quote = peek();
    if (quote != '"' && quote != '\'') return fail("a quoted value is expected");
    ++at_;
    return attributeText(out, quote);
  }
  // To the quote, or, if that is 0, to the end.
  bool attributeText(std::string& out, char quote) {
    while (!atEnd()) {
      const char c = text_[at_++];
      if (c == quote && quote != 0) return true;
      if (c == '<') return fail("'<' must not be in a value");
      if (c == '&') {
        const auto n = reference(out);
        if (!n) return false;
        if (!n->empty() && !replaced(*n, out, [&] { return attributeText(out, 0); })) return false;
      } else if (isSpace(c)) {
        if (c == '\r' && peek() == '\n') ++at_;
        out += ' ';
      } else if (static_cast<unsigned char>(c) < 0x20) {
        return fail("there is a character that must not be there");
      } else {
        out += c;
      }
    }
    return quote == 0 || fail("a value does not end");
  }

  bool documentType() {
    if (hasDocumentType_ || !isOutside() || d_.documentElement()) return fail("the document type is in the wrong place");
    hasDocumentType_ = true;
    skipSpace();
    const std::string n(name());
    if (n.empty()) return fail("the document type has no name");
    skipSpace();
    std::string publicId, systemId;
    const bool isPublic = consume("PUBLIC");
    if (isPublic || consume("SYSTEM")) {
      skipSpace();
      if (isPublic) {
        const auto s = quoted();
        if (!s) return false;
        publicId = *s;
        constexpr std::string_view kAllowed =
            " \r\nabcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-'()+,./:=?;!*#@$_%";
        if (publicId.find_first_not_of(kAllowed) != std::string::npos) return fail("a public identifier has wrong characters");
        skipSpace();
      }
      const auto s = quoted();
      if (!s) return false;
      systemId = *s;
      skipSpace();
    }
    if (consume("[") && !declarations()) return false;
    skipSpace();
    if (!consume(">")) return fail("'>' is missing");
    d_.append(d_.createDocumentType(n, std::move(publicId), std::move(systemId)));
    return true;
  }

  // Up to the "]". Only entities matter here.
  bool declarations() {
    while (true) {
      skipSpace();
      if (consume("]")) return true;
      if (consume("<!--")) {
        if (!until("-->")) return false;
      } else if (consume("<?")) {
        if (!until("?>")) return false;
      } else if (consume("<!ENTITY")) {
        if (!entity()) return false;
      } else if (consume("<!")) {
        if (!skipDeclaration()) return false;
      } else if (consume("%")) {
        if (!until(";")) return false;  // something that would have to be loaded
      } else {
        return fail("a declaration is expected");
      }
    }
  }
  bool skipDeclaration() {
    while (!atEnd()) {
      if (peek() == '"' || peek() == '\'') {
        if (!quoted()) return false;
      } else if (text_[at_++] == '>') {
        return true;
      }
    }
    return fail("a declaration does not end");
  }
  bool entity() {
    skipSpace();
    const bool isParameter = consume("%");
    skipSpace();
    const std::string n(name());
    if (n.empty()) return fail("an entity has no name");
    skipSpace();
    if (peek() == '"' || peek() == '\'') {
      const auto s = quoted();
      if (!s) return false;
      // Characters are replaced now, other entities where it is used.
      std::string value;
      const std::string_view text = std::exchange(text_, *s);
      const size_t at = std::exchange(at_, 0);
      while (!atEnd()) {
        if (text_.substr(at_).starts_with("&#")) {
          ++at_;
          if (!reference(value)) return false;
        } else {
          value += text_[at_++];
        }
      }
      text_ = text;
      at_ = at;
      if (!isParameter) entities_.try_emplace(n, std::move(value));
    }
    return skipDeclaration();
  }

  static void addEntity(std::string& out, const Entity& e) {
    appendUtf8(out, e.first);
    if (e.second) appendUtf8(out, e.second);
  }

  dom::Document& d_;
  dom::Node* top_;  // the document, or a fragment
  bool scripting_;
  std::string s_;
  std::string_view text_;  // what is read now: s_ or an entity
  bool isStarted_ = false, isDone_ = false;
  bool isTaken_ = false;                // the first of these, which runs
  std::vector<dom::Element*> scripts_;  // that have ended and have not been taken
  std::optional<XmlError> found_;
  size_t at_ = 0, outside_ = 0;
  int nesting_ = 0;
  size_t expanded_ = 0;
  std::string pending_;  // text that has not become a node
  std::vector<Open> open_;
  std::vector<Binding> bindings_;
  std::unordered_map<std::string, std::string> entities_;
  bool hasDocumentType_ = false;
  std::string error_;
  size_t errorAt_ = 0;
};

XmlParser::XmlParser(dom::Document& document, bool scripting) : impl_(new Impl(document, scripting)) { document.isHtml = false; }
XmlParser::XmlParser(const dom::Element& context, dom::DocumentFragment& into) : impl_(new Impl(into.document(), false)) {
  impl_->top_ = &into;
  std::vector<const dom::Element*> around;
  for (const dom::Element* e = &context; e; e = e->parentElement()) around.push_back(e);
  for (size_t i = around.size(); i-- > 0;) {
    const dom::Element& e = *around[i];
    impl_->bindings_.push_back({e.prefix().str(), std::string(e.nsUri())});
    for (const dom::Attribute& a : e.attributes()) {
      if (a.name == "xmlns") impl_->bindings_.push_back({"", a.value});
      if (a.name.str().starts_with("xmlns:")) impl_->bindings_.push_back({a.name.str().substr(6), a.value});
    }
  }
}
XmlParser::~XmlParser() = default;

void XmlParser::write(std::string_view utf8) {
  if (!impl_->isStarted_) impl_->s_ += utf8;
}
void XmlParser::finish() { impl_->run(); }
dom::Element* XmlParser::takeScript() {
  if (impl_->scripts_.empty() || impl_->isTaken_) return nullptr;
  impl_->isTaken_ = true;
  return impl_->scripts_.front();
}
void XmlParser::resume() {
  if (!impl_->isTaken_) return;
  impl_->isTaken_ = false;
  impl_->scripts_.erase(impl_->scripts_.begin());
  if (impl_->scripts_.empty()) impl_->run();
}
bool XmlParser::isPaused() const { return !impl_->scripts_.empty(); }
std::vector<dom::Node*> XmlParser::nodes() const {
  std::vector<dom::Node*> out(impl_->scripts_.begin(), impl_->scripts_.end());
  for (const auto& o : impl_->open_) out.push_back(o.element);
  return out;
}
const std::string& XmlParser::text() const { return impl_->s_; }
const std::optional<XmlError>& XmlParser::error() const { return impl_->found_; }

std::optional<XmlError> parseXml(dom::Document& document, std::string_view utf8) {
  XmlParser parser(document);
  parser.write(utf8);
  parser.finish();
  return parser.error();
}

void replaceWithError(dom::Document& document, const XmlError& error) {
  dom::Element& e = document.createElement("http://www.mozilla.org/newlayout/xml/parsererror.xml", Atom(), Atom("parsererror"));
  e.setAttribute({Atom("xmlns"), std::string(e.nsUri()), Atom(), Atom(dom::kXmlnsUri)});
  e.append(document.createText("XML error in line " + std::to_string(error.line) + ", column " + std::to_string(error.column) + ": " + error.message));
  document.replaceChildren(&e);
}

}  // namespace twb::html
