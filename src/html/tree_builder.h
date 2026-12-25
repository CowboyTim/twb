#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "dom/dom.h"
#include "html/parser.h"
#include "html/tags.h"
#include "html/tokenizer.h"

namespace twb::html {

// The WHATWG tree construction stage. Function names and structure follow the
// specification, so that the two can be compared.
//
// Two limits keep hostile input from taking quadratic time and from building
// trees too deep for later recursive code. They exceed anything seen in real
// pages; beyond them the result differs from the specification.
class TreeBuilder final : private TokenSink {
 public:
  // An element inserted when this many are open closes the current one first,
  // so further nesting becomes a list of siblings.
  static constexpr size_t kMaxOpenElements = 512;
  // Formatting elements to reopen in every new block. The oldest are dropped.
  static constexpr size_t kMaxFormattingElements = 64;

  // With a context, parses a fragment.
  TreeBuilder(dom::Document& document, ParserOptions options, dom::Element* context = nullptr);

  TreeBuilder(const TreeBuilder&) = delete;
  TreeBuilder& operator=(const TreeBuilder&) = delete;

  void write(std::string_view utf8) { tokenizer_.write(utf8); }
  void finish() { tokenizer_.finish(); }
  Tokenizer& tokenizer() { return tokenizer_; }
  // The script that the tokenizer has paused for; only once.
  dom::Element* takeScript() { return std::exchange(script_, nullptr); }
  // Every node that is still needed, whether or not it is in the tree.
  std::vector<dom::Node*> nodes() const;

  // The element whose children are the parsed fragment.
  dom::Element& fragmentRoot() const { return *stackBottom_; }

 private:
  enum class Mode {
    Initial,
    BeforeHtml,
    BeforeHead,
    InHead,
    InHeadNoscript,
    AfterHead,
    InBody,
    Text,
    InTable,
    InTableText,
    InCaption,
    InColumnGroup,
    InTableBody,
    InRow,
    InCell,
    InTemplate,
    AfterBody,
    InFrameset,
    AfterFrameset,
    AfterAfterBody,
    AfterAfterFrameset,
  };
  enum class Scope { Default, ListItem, Button, Table };
  enum class TextKind { Space, Nul, Mixed };
  using Attributes = std::vector<dom::Attribute>;

  struct Open {
    Open() = default;
    explicit Open(dom::Element& e);
    dom::Element* element = nullptr;
    Tag tag = Tag::Other;
    bool special = false;  // for foreign elements also: bounds scopes
    bool mathTextIntegration = false;
    bool htmlIntegration = false;
    bool mathAnnotation = false;
  };
  struct Formatting {
    dom::Element* element = nullptr;  // null for a marker
    Tag tag = Tag::Other;
    Attributes attributes;
  };
  struct Place {
    dom::Node* parent;
    dom::Node* before;
  };

  void token(Token& token) override;
  bool allowsCdata() const override;
  void processText(std::string_view text);
  void process();
  void processByMode(Mode mode);
  bool usesHtmlRules() const;

  void initial();
  void beforeHtml();
  void beforeHead();
  void inHead();
  bool openShadow();
  void inHeadNoscript();
  void afterHead();
  void inBody();
  void inBodyText(std::string_view text);
  void inBodyStartTag();
  void inBodyEndTag();
  void anyOtherEndTag();
  void textMode();
  void inTable();
  void inTableText();
  void inCaption();
  void inColumnGroup();
  void inTableBody();
  void inRow();
  void inCell();
  void inTemplate();
  void afterBody();
  void inFrameset();
  void afterFrameset();
  void afterAfterBody();
  void afterAfterFrameset();
  void endScript();
  void foreignContent();
  void foreignStartTag();

  // The current token.
  bool isText(TextKind kind) const { return type_ == Token::Type::Text && kind == textKind_; }
  bool isStart(Tag tag) const { return type_ == Token::Type::StartTag && tag_ == tag; }
  bool isStart(TagSet tags) const { return type_ == Token::Type::StartTag && tags.has(tag_); }
  bool isEnd(Tag tag) const { return type_ == Token::Type::EndTag && tag_ == tag; }
  bool isEnd(TagSet tags) const { return type_ == Token::Type::EndTag && tags.has(tag_); }
  // If it is a comment or processing instruction, inserts it, at the end of the
  // parent if one is given.
  bool insertIfComment(dom::Node* parent = nullptr);
  const std::string* attribute(std::string_view name) const;
  void addMissingAttributes(dom::Element& to);
  void reprocess(Mode mode);

  // Inserting.
  Place place(dom::Element* overrideTarget = nullptr) const;
  static void insertAt(Place place, dom::Node& node);
  void insertText(std::string_view text);
  dom::Element& create(dom::Namespace ns, const Atom& name, const Attributes& attributes);
  dom::Element& insertElement(dom::Namespace ns, const Atom& name, const Attributes& attributes);
  dom::Element& insertHtml() { return insertElement(dom::Namespace::Html, name_, attributes_); }
  dom::Element& insertHtml(Tag tag) {
    return insertElement(dom::Namespace::Html, tagName(tag), {});
  }
  void insertVoid();
  void insertAndParseText(Tokenizer::Content content);
  void adjustForeignAttributes(dom::Namespace ns);

  // The stack of open elements.
  const Open& current() const { return stack_.back(); }
  const Open& adjustedCurrent() const;
  void push(dom::Element& e) { stack_.emplace_back(e); }
  void pop() { stack_.pop_back(); }
  void popUntil(TagSet tags);  // including it
  void clearBackTo(TagSet context);
  bool isOpen(Tag tag) const;
  bool isOpen(const dom::Element* e) const { return stackIndex(e) != kNone; }
  size_t stackIndex(const dom::Element* e) const;
  void removeFromStack(const dom::Element* e);
  bool inScope(TagSet tags, Scope scope = Scope::Default) const;
  bool inScope(const dom::Element* e) const;
  static bool boundsScope(const Open& o, Scope scope);
  void generateImpliedEndTags(Tag except = Tag::Other);
  bool endTagInScope(Scope scope, Tag exceptFromImplied);
  void closeP();
  void closePInButtonScope();
  void closeCell();
  void closeCaption();
  void closeListItem(TagSet items);
  void resetInsertionMode();
  bool parsingTemplateContents() const;
  void endTemplate();
  void setTemplateMode(Mode mode);

  // The list of active formatting elements.
  void pushFormatting(dom::Element& e);
  void pushMarker() { formatting_.emplace_back(); }
  void reconstructFormatting();
  void clearFormattingToMarker();
  void insertFormatting();
  size_t formattingIndex(const dom::Element* e) const;
  void removeFormatting(const dom::Element* e);
  void adoptionAgency();

  static constexpr size_t kNone = static_cast<size_t>(-1);

  dom::Document& document_;
  const ParserOptions options_;
  Tokenizer tokenizer_;
  const bool isFragment_;
  Open context_;  // fragment case only

  Mode mode_ = Mode::Initial;
  Mode originalMode_ = Mode::Initial;
  std::vector<Mode> templateModes_;
  std::vector<Open> stack_;
  dom::Element* stackBottom_ = nullptr;
  std::vector<Formatting> formatting_;
  dom::Element* head_ = nullptr;
  dom::Element* form_ = nullptr;
  dom::Element* script_ = nullptr;
  bool framesetOk_ = true;
  bool fosterParenting_ = false;
  bool skipNewline_ = false;
  bool stopped_ = false;
  std::string pendingTableText_;

  // The current token.
  Token* token_ = nullptr;
  Token::Type type_ = Token::Type::Eof;
  Atom name_;
  Tag tag_ = Tag::Other;
  Attributes attributes_;
  bool hasDuplicate_ = false;  // in the current token
  std::string_view text_;
  TextKind textKind_ = TextKind::Mixed;
  bool reprocess_ = false;
};

}  // namespace twb::html
