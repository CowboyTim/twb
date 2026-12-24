#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace twb::html {

struct Token {
  enum class Type { Doctype, StartTag, EndTag, Comment, ProcessingInstruction, Text, Eof };
  struct Attribute {
    std::string name, value;
  };

  Type type = Type::Eof;
  std::string name;  // of a tag (lower case) or DOCTYPE, or a processing instruction's target
  std::string data;  // of a comment or processing instruction
  std::vector<Attribute> attributes;  // names are unique
  bool hasDuplicate = false;  // attribute, which was dropped
  bool selfClosing = false;
  std::optional<std::string> publicId, systemId;
  bool forceQuirks = false;
  std::string_view text;  // valid during TokenSink::token()

  // Starts a token of another kind, keeping allocated memory.
  void reset(Type newType);
};

class TokenSink {
 public:
  virtual ~TokenSink() = default;
  // Text comes in pieces of any size, never empty, which may end within a UTF-8
  // sequence. The sink may take the contents of the token.
  virtual void token(Token& token) = 0;
  // Whether "<![CDATA[" starts a CDATA section at this point.
  virtual bool allowsCdata() const = 0;
};

// The WHATWG tokenizer. Works on bytes: everything it looks for is ASCII, so
// other bytes pass through as they are.
class Tokenizer {
 public:
  // The states that the tree builder can switch to.
  enum class Content { Data, Rcdata, Rawtext, ScriptData, Plaintext, Cdata };

  // More attributes on one tag than this are dropped, as finding duplicates
  // takes quadratic time.
  static constexpr size_t kMaxAttributes = 1024;

  explicit Tokenizer(TokenSink& sink) : sink_(sink) {}

  void write(std::string_view utf8);
  void finish();

  // Called by the sink: stops after the current token. What is written waits
  // until resume().
  void pause() { isPaused_ = true; }
  void resume();
  bool isPaused() const { return isPaused_; }

  // Around the script that the tokenizer has paused for. In between, insert()
  // adds text before what is still waiting, after what it has added already, and
  // takes it in unless that leads to another pause. resumeInserted() ends that
  // pause and goes on with that text only. Scripts nest, so endScript() needs
  // what beginScript() has returned.
  size_t beginScript();
  void insert(std::string_view utf8);
  void resumeInserted();
  void endScript(size_t before) { tail_ = before; }

  // May be called from TokenSink::token() for a start tag.
  void setContent(Content content);
  // For tests. The end tag that ends Rcdata, Rawtext and ScriptData; normally
  // the last start tag.
  void setLastStartTag(std::string_view name) { lastStartTag_ = name; }

 private:
  enum class State : uint8_t {
    Data,
    Rcdata,
    Rawtext,
    ScriptData,
    Plaintext,
    TagOpen,
    EndTagOpen,
    TagName,
    // These three serve Rcdata, Rawtext, ScriptData and ScriptEscaped, whichever
    // textState_ says.
    TextLessThan,
    TextEndTagOpen,
    TextEndTagName,
    ScriptEscapeStart,
    ScriptEscapeStartDash,
    ScriptEscaped,
    ScriptEscapedDash,
    ScriptEscapedDashDash,
    ScriptDoubleEscapeStart,
    ScriptDoubleEscaped,
    ScriptDoubleEscapedDash,
    ScriptDoubleEscapedDashDash,
    ScriptDoubleEscapedLessThan,
    ScriptDoubleEscapeEnd,
    BeforeAttributeName,
    AttributeName,
    AfterAttributeName,
    BeforeAttributeValue,
    AttributeValueDouble,
    AttributeValueSingle,
    AttributeValueUnquoted,
    AfterAttributeValue,
    SelfClosingStartTag,
    BogusComment,
    MarkupDeclarationOpen,
    CommentStart,
    CommentStartDash,
    Comment,
    CommentLessThan,
    CommentLessThanBang,
    CommentLessThanBangDash,
    CommentLessThanBangDashDash,
    CommentEndDash,
    CommentEnd,
    CommentEndBang,
    Doctype,
    BeforeDoctypeName,
    DoctypeName,
    AfterDoctypeName,
    AfterDoctypePublicKeyword,
    BeforeDoctypePublicId,
    DoctypePublicIdDouble,
    DoctypePublicIdSingle,
    AfterDoctypePublicId,
    BetweenDoctypeIds,
    AfterDoctypeSystemKeyword,
    BeforeDoctypeSystemId,
    DoctypeSystemIdDouble,
    DoctypeSystemIdSingle,
    AfterDoctypeSystemId,
    BogusDoctype,
    Cdata,
    CdataBracket,
    CdataEnd,
    PiOpen,
    PiTarget,
    AfterPiTarget,
    PiData,
    PiQuestionable,
    CharacterReference,
    NumericReference,
    HexReferenceStart,
    HexReference,
    DecimalReference,
  };
  enum class Match { No, Yes, NeedMore };

  void runInserted();
  void run();
  void addInput(std::string_view utf8);
  bool step();  // false if more input is needed
  void copyUntil(std::string& out, std::string_view stops);
  Match lookAhead(std::string_view upperCase, bool ignoreCase) const;
  bool namedReference();
  void endNumericReference();
  std::string& referenceTarget();
  bool inAttribute() const;

  void startAttribute();
  void endAttributeName();
  std::string& attributeValue();
  void beginComment(std::string_view data);
  void emit();  // the current token, then goes to Data
  void flushText();

  TokenSink& sink_;
  std::string input_;  // newlines are normalised
  size_t pos_ = 0;
  bool lastWasCr_ = false;
  bool eof_ = false;
  bool isPaused_ = false;
  size_t tail_ = 0;  // how much of input_ comes after what insert() adds
  bool done_ = false;

  State state_ = State::Data;
  State textState_ = State::Rcdata;
  State returnState_ = State::Data;  // after a character reference
  std::string text_;                 // not yet emitted
  std::string temporary_;            // the specification's temporary buffer
  uint32_t code_ = 0;                // of a numeric character reference
  Token token_;
  bool skipAttribute_ = false;  // the current one is a duplicate
  std::string attributeName_, droppedValue_;
  std::string lastStartTag_;
};

}  // namespace twb::html
