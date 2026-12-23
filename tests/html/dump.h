#pragma once

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "dom/dom.h"

namespace twb::html::test {

inline std::string dumpName(dom::Namespace ns, const std::string& name) {
  return ns == dom::Namespace::Svg      ? "svg " + name
         : ns == dom::Namespace::MathMl ? "math " + name
                                        : name;
}

// Appends the children of a node in the format of the html5lib tree tests.
inline void dumpChildren(const dom::Node& parent, int depth, std::string& out) {
  const auto line = [&](int at) -> std::string& {
    return out.append("| ").append(static_cast<size_t>(at) * 2, ' ');
  };
  for (const dom::Node* n = parent.firstChild(); n; n = n->nextSibling()) {
    line(depth);
    switch (n->type()) {
      case dom::NodeType::DocumentType: {
        const auto& t = static_cast<const dom::DocumentType&>(*n);
        out += "<!DOCTYPE " + t.name;
        if (!t.publicId.empty() || !t.systemId.empty()) {
          out += " \"" + t.publicId + "\" \"" + t.systemId + "\"";
        }
        out += ">\n";
        break;
      }
      case dom::NodeType::Text: out += '"' + dom::asText(n)->data + "\"\n"; break;
      case dom::NodeType::Comment:
        out += "<!-- " + static_cast<const dom::Comment&>(*n).data + " -->\n";
        break;
      case dom::NodeType::ProcessingInstruction: {
        const auto& p = static_cast<const dom::ProcessingInstruction&>(*n);
        out += "<?" + p.target + " " + p.data + "?>\n";
        break;
      }
      case dom::NodeType::Element: {
        const dom::Element& e = *dom::asElement(n);
        out += "<" + dumpName(e.ns(), e.name().str()) + ">\n";
        std::vector<std::pair<std::string, std::string>> attributes;
        for (const dom::Attribute& a : e.attributes()) {
          const std::string& prefix = a.prefix.str();
          attributes.emplace_back(
              prefix.empty() ? a.name.str() : prefix + " " + a.name.str().substr(prefix.size() + 1),
              a.value);
        }
        std::sort(attributes.begin(), attributes.end());
        for (const auto& [name, value] : attributes) {
          line(depth + 1) += name + "=\"" + value + "\"\n";
        }
        if (e.templateContents()) {
          line(depth + 1) += "content\n";
          dumpChildren(*e.templateContents(), depth + 2, out);
        }
        break;
      }
      case dom::NodeType::Document:
      case dom::NodeType::DocumentFragment: out += "misplaced node\n"; break;
    }
    dumpChildren(*n, depth + 1, out);
  }
}

inline std::string dump(const dom::Node& root) {
  std::string out;
  dumpChildren(root, 0, out);
  return out;
}

}  // namespace twb::html::test
