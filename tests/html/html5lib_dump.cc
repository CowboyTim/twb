// Parses test cases for html5lib_test.py. Reads one per line from standard input
// and writes one line of results for each. The fields of a line are separated by
// tabs; strings are in hexadecimal.
//
// Every case runs with the input whole, in single bytes, and divided in two at
// every position (almost, if it is long). If those differ, the result is "split".

#include <cstdint>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "dump.h"
#include "html/encoding.h"
#include "html/parser.h"
#include "html/tokenizer.h"
#include "html/tree_builder.h"

namespace {

using namespace twb;
using namespace twb::html;
using Fields = std::vector<std::string>;
using Pieces = std::vector<std::string_view>;

std::string toHex(std::string_view s) {
  constexpr char kDigits[] = "0123456789abcdef";
  std::string out;
  for (const char c : s) {
    out += kDigits[static_cast<uint8_t>(c) >> 4];
    out += kDigits[c & 15];
  }
  return out;
}

std::string fromHex(std::string_view s) {
  std::string out;
  for (size_t i = 0; i + 1 < s.size(); i += 2) {
    out += static_cast<char>(std::stoi(std::string(s.substr(i, 2)), nullptr, 16));
  }
  return out;
}

// scripting (0 or 1), context element ("" for a document, "svg g"), input
std::string parseTree(const Fields& fields, const Pieces& pieces) {
  dom::Document document;
  const ParserOptions options{.scripting = fields[0] == "1"};
  const std::string context = fromHex(fields[1]);
  if (context.empty()) {
    Parser parser(document, options);
    for (const std::string_view p : pieces) parser.write(p);
    parser.finish();
    while (parser.isPaused()) parser.resume();  // after each script
    return toHex(test::dump(document));
  }
  const size_t space = context.find(' ');
  const dom::Namespace ns = context.starts_with("svg ")    ? dom::Namespace::Svg
                            : context.starts_with("math ") ? dom::Namespace::MathMl
                                                           : dom::Namespace::Html;
  dom::Element& element = document.createElement(
      ns, Atom(ns == dom::Namespace::Html ? context : context.substr(space + 1)));
  if (pieces.size() == 1) return toHex(test::dump(parseFragment(element, pieces[0], options)));
  // The public function takes only whole input.
  TreeBuilder builder(document, options, &element);
  for (const std::string_view p : pieces) builder.write(p);
  builder.finish();
  return toHex(test::dump(builder.fragmentRoot()));
}

class Tokens final : public TokenSink {
 public:
  void token(Token& t) override {
    if (t.type == Token::Type::Text) {
      text_ += t.text;
      return;
    }
    if (!text_.empty()) out_ += " text:" + toHex(text_);
    text_.clear();
    const auto id = [](const std::optional<std::string>& s) { return s ? toHex(*s) : "null"; };
    switch (t.type) {
      case Token::Type::Doctype:
        // The tests distinguish a missing name; here it is empty.
        out_ += " doctype:" + toHex(t.name) + ":" + id(t.publicId) + ":" + id(t.systemId) +
                (t.forceQuirks ? ":quirks" : "");
        break;
      case Token::Type::StartTag:
        out_ += " start:" + toHex(t.name) + (t.selfClosing ? "/" : "");
        for (const auto& a : t.attributes) out_ += ":" + toHex(a.name) + "=" + toHex(a.value);
        break;
      case Token::Type::EndTag: out_ += " end:" + toHex(t.name); break;
      case Token::Type::Comment: out_ += " comment:" + toHex(t.data); break;
      case Token::Type::ProcessingInstruction:
        out_ += " pi:" + toHex(t.name) + ":" + toHex(t.data);
        break;
      case Token::Type::Text:
      case Token::Type::Eof: break;
    }
  }
  bool allowsCdata() const override { return false; }
  const std::string& result() const { return out_; }

 private:
  std::string text_, out_;
};

// initial state, last start tag, input
std::string tokenize(const Fields& fields, const Pieces& pieces) {
  using Content = Tokenizer::Content;
  Tokens tokens;
  Tokenizer tokenizer(tokens);
  tokenizer.setContent(fields[0] == "RCDATA"          ? Content::Rcdata
                       : fields[0] == "RAWTEXT"       ? Content::Rawtext
                       : fields[0] == "Script data"   ? Content::ScriptData
                       : fields[0] == "PLAINTEXT"     ? Content::Plaintext
                       : fields[0] == "CDATA section" ? Content::Cdata
                                                      : Content::Data);
  tokenizer.setLastStartTag(fromHex(fields[1]));
  for (const std::string_view p : pieces) tokenizer.write(p);
  tokenizer.finish();
  return tokens.result();
}

// input
std::string findEncoding(const Fields&, const Pieces& pieces) {
  DocumentDecoder decoder("");
  std::string text;
  const auto bytes = [](std::string_view s) {
    return std::span(reinterpret_cast<const uint8_t*>(s.data()), s.size());
  };
  for (const std::string_view p : pieces) text += decoder.write(bytes(p));
  text += decoder.finish();
  return decoder.encoding() + " " + toHex(text);
}

std::string run(std::string (*parse)(const Fields&, const Pieces&), const Fields& fields) {
  const std::string input = fromHex(fields.back());
  const std::string_view all = input;
  const std::string whole = parse(fields, {all});
  Pieces bytes;
  for (size_t i = 0; i < all.size(); ++i) bytes.push_back(all.substr(i, 1));
  if (parse(fields, bytes) != whole) return "split";
  // A few inputs are too long to try every position.
  const size_t step = all.size() < 2000 ? 1 : 97;
  for (size_t i = 1; i < all.size(); i += step) {
    if (parse(fields, {all.substr(0, i), all.substr(i)}) != whole) return "split";
  }
  return whole;
}

}  // namespace

int main(int argc, char** argv) {
  const std::string_view mode = argc > 1 ? argv[1] : "";
  const auto parse = mode == "tree"        ? parseTree
                     : mode == "tokenizer" ? tokenize
                     : mode == "encoding"  ? findEncoding
                                           : nullptr;
  if (!parse) {
    std::cerr << "usage: html5lib_dump tree|tokenizer|encoding\n";
    return 2;
  }
  for (std::string line; std::getline(std::cin, line);) {
    Fields fields(1);
    for (const char c : line) {
      if (c == '\t') {
        fields.emplace_back();
      } else {
        fields.back() += c;
      }
    }
    std::cout << run(parse, fields) << '\n';
  }
}
