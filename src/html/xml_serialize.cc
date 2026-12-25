#include <algorithm>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "html/serialize.h"

// https://w3c.github.io/DOM-Parsing/#xml-serialization
namespace twb::html {
namespace {

using dom::Node;
using dom::NodeType;

void addEscaped(std::string& out, std::string_view text, bool inAttribute) {
  for (const char c : text) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += inAttribute ? "&quot;" : "\""; break;
      case '\t': out += inAttribute ? "&#x9;" : "\t"; break;
      case '\n': out += inAttribute ? "&#xA;" : "\n"; break;
      case '\r': out += "&#xD;"; break;
      default: out += c;
    }
  }
}

class Writer {
 public:
  std::string take() { return std::move(out_); }

  void contents(const Node& n, const std::string& inherited, int depth) {
    constexpr int kMaxDepth = 2000;
    if (depth > kMaxDepth) return;
    const dom::Element* e = dom::asElement(&n);
    const Node& from = e && e->templateContents() ? static_cast<const Node&>(*e->templateContents()) : n;
    for (const Node* child = from.firstChild(); child; child = child->nextSibling()) node(*child, inherited, depth);
  }

  void node(const Node& n, const std::string& inherited, int depth) {
    switch (n.type()) {
      case NodeType::Element: element(static_cast<const dom::Element&>(n), inherited, depth); return;
      case NodeType::Text:
        if (static_cast<const dom::Text&>(n).isCData) {
          out_ += "<![CDATA[" + *n.characterData() + "]]>";
        } else {
          addEscaped(out_, *n.characterData(), false);
        }
        return;
      case NodeType::Comment: out_ += "<!--" + *n.characterData() + "-->"; return;
      case NodeType::ProcessingInstruction:
        out_ += "<?" + static_cast<const dom::ProcessingInstruction&>(n).target + " " + *n.characterData() + "?>";
        return;
      case NodeType::DocumentType: {
        const auto& t = static_cast<const dom::DocumentType&>(n);
        out_ += "<!DOCTYPE " + t.name;
        if (!t.publicId.empty()) {
          out_ += " PUBLIC \"" + t.publicId + "\"";
        } else if (!t.systemId.empty()) {
          out_ += " SYSTEM";
        }
        if (!t.systemId.empty()) out_ += " \"" + t.systemId + "\"";
        out_ += ">";
        return;
      }
      default: contents(n, inherited, depth); return;
    }
  }

 private:
  struct Prefix {
    std::string uri, name;
  };

  static bool isDeclaration(const dom::Attribute& a) { return a.ns() == dom::kXmlnsUri; }
  static std::string localOf(const dom::Attribute& a) { return a.prefix.empty() ? a.name.str() : a.name.str().substr(a.prefix.str().size() + 1); }

  const std::string* prefixFor(std::string_view uri, std::string_view preferred) const {
    const std::string* last = nullptr;
    for (size_t i = known_.size(); i-- > 0;) {
      if (known_[i].uri != uri) continue;
      if (known_[i].name == preferred) return &known_[i].name;
      if (!last) last = &known_[i].name;
    }
    return last;
  }
  bool isKnown(std::string_view uri, std::string_view name) const {
    return std::any_of(known_.begin(), known_.end(), [&](const Prefix& p) { return p.uri == uri && p.name == name; });
  }
  std::string newPrefix(const std::string& uri) {
    std::string name = "ns" + std::to_string(++made_);
    known_.push_back({uri, name});
    return name;
  }
  void declare(const std::string& name, const std::string& uri) {
    out_ += name.empty() ? " xmlns=\"" : " xmlns:" + name + "=\"";
    addEscaped(out_, uri, true);
    out_ += '"';
  }

  void element(const dom::Element& e, std::string inherited, int depth) {
    const size_t before = known_.size();
    std::vector<Prefix> own;  // what this element declares
    const auto ownUri = [&](std::string_view name) -> const std::string* {
      for (const Prefix& p : own) {
        if (p.name == name) return &p.uri;
      }
      return nullptr;
    };
    std::optional<std::string> ownDefault;
    for (const dom::Attribute& a : e.attributes()) {
      if (!isDeclaration(a)) continue;
      if (a.prefix.empty()) {
        ownDefault = a.value;
      } else if (a.value != dom::kXmlUri && !isKnown(a.value, localOf(a))) {
        known_.push_back({a.value, localOf(a)});
        own.push_back({a.value, localOf(a)});
      }
    }

    const std::string uri(e.nsUri());
    std::string name = e.name().str();
    bool ignoresDefault = false;
    out_ += '<';
    if (inherited == uri) {
      ignoresDefault = ownDefault.has_value();
      if (uri == dom::kXmlUri) name = "xml:" + name;
      out_ += name;
    } else {
      std::string prefix = e.prefix().str();
      const std::string* const candidate = prefixFor(uri, prefix);
      if (candidate) {
        name = *candidate + ":" + name;
        if (ownDefault && *ownDefault != dom::kXmlUri) inherited = *ownDefault;
        out_ += name;
      } else if (!prefix.empty()) {
        if (ownUri(prefix)) {
          prefix = newPrefix(uri);
        } else {
          known_.push_back({uri, prefix});
          own.push_back({uri, prefix});
        }
        name = prefix + ":" + name;
        out_ += name;
        declare(prefix, uri);
        if (ownDefault) inherited = *ownDefault;
      } else {
        out_ += name;
        if (!ownDefault || *ownDefault != uri) {
          ignoresDefault = true;
          declare("", uri);
        }
        inherited = uri;
      }
    }

    for (const dom::Attribute& a : e.attributes()) {
      const std::string of(a.ns()), local = localOf(a);
      std::string prefix;
      if (of == dom::kXmlnsUri) {
        if (a.value == dom::kXmlUri || (a.prefix.empty() && ignoresDefault)) continue;
        if (!a.prefix.empty()) {
          const std::string* const given = ownUri(local);
          if ((!given || *given != a.value) && isKnown(a.value, local)) continue;
          prefix = "xmlns";
        }
      } else if (of == dom::kXmlUri) {
        prefix = "xml";
      } else if (!of.empty()) {
        if (const std::string* const candidate = prefixFor(of, a.prefix.str())) {
          prefix = *candidate;
        } else {
          const std::string* const given = ownUri(a.prefix.str());
          if (!a.prefix.empty() && (!given || *given == of)) {
            prefix = a.prefix.str();
            known_.push_back({of, prefix});
            own.push_back({of, prefix});
          } else {
            prefix = newPrefix(of);
          }
          declare(prefix, of);
        }
      } else if (local == "xmlns") {
        continue;  // from HTML, where it means nothing
      }
      out_ += ' ';
      if (!prefix.empty()) out_ += prefix + ":";
      out_ += local + "=\"";
      addEscaped(out_, a.value, true);
      out_ += '"';
    }

    const bool isHtml = e.ns() == dom::Namespace::Html;
    const bool isEmpty = !e.firstChild() && !(e.templateContents() && e.templateContents()->firstChild());
    if (isEmpty && (!isHtml || isVoidElement(e))) {
      out_ += isHtml ? " />" : "/>";
    } else {
      out_ += '>';
      contents(e, inherited, depth + 1);
      out_ += "</" + name + ">";
    }
    known_.resize(before);
  }

  std::string out_;
  std::vector<Prefix> known_;  // in the order in which they were declared
  int made_ = 0;
};

}  // namespace

std::string serializeXml(const Node& node, bool includeSelf) {
  Writer w;
  if (includeSelf) {
    w.node(node, "", 0);
  } else {
    // What the element itself makes known does not have to be said again.
    w.contents(node, dom::asElement(&node) ? std::string(dom::asElement(&node)->nsUri()) : "", 0);
  }
  return w.take();
}

}  // namespace twb::html
