#include "html/tokenizer.h"

#include <algorithm>
#include <utility>

#include "base/log.h"
#include "base/strings.h"
#include "html/entities.h"
#include "html/utf8.h"

namespace twb::html {
namespace {

constexpr int kEof = -1;

// There is no CR: write() normalises newlines.
constexpr bool isSpace(int c) { return c == ' ' || c == '\n' || c == '\t' || c == '\f'; }
constexpr bool isAlpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
constexpr bool isDigit(int c) { return c >= '0' && c <= '9'; }
constexpr bool endsTagName(int c) { return isSpace(c) || c == '/' || c == '>'; }

constexpr int hexDigit(int c) {
  if (isDigit(c)) return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// What numeric references to U+0080 to U+009F mean: windows-1252. 0 leaves the
// code point as it is.
constexpr char16_t kC1Replacements[32] = {
    0x20AC, 0,      0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160,
    0x2039, 0x0152, 0,      0x017D, 0,      0,      0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
    0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0,      0x017E, 0x0178};

}  // namespace

void Token::reset(Type newType) {
  type = newType;
  name.clear();
  data.clear();
  attributes.clear();
  hasDuplicate = false;
  selfClosing = false;
  publicId.reset();
  systemId.reset();
  forceQuirks = false;
  text = {};
}

void Tokenizer::write(std::string_view utf8) {
  if (done_) return;
  addInput(utf8);
  run();
}

void Tokenizer::addInput(std::string_view utf8) {
  input_.reserve(input_.size() + utf8.size());
  while (!utf8.empty()) {
    if (lastWasCr_ && utf8[0] == '\n') utf8.remove_prefix(1);
    const size_t cr = utf8.find('\r');
    lastWasCr_ = cr != std::string_view::npos;
    input_ += utf8.substr(0, cr);
    if (!lastWasCr_) break;
    input_ += '\n';
    utf8.remove_prefix(cr + 1);
  }
}

void Tokenizer::resume() {
  isPaused_ = false;
  run();
}

size_t Tokenizer::beginScript() {
  isPaused_ = false;
  return std::exchange(tail_, input_.size());
}

void Tokenizer::insert(std::string_view utf8) {
  if (done_) return;
  const std::string rest = input_.substr(input_.size() - tail_);
  input_.resize(input_.size() - tail_);
  const bool wasCr = std::exchange(lastWasCr_, false);
  addInput(utf8);
  lastWasCr_ = wasCr;
  input_ += rest;
  runInserted();
}

void Tokenizer::resumeInserted() {
  isPaused_ = false;
  runInserted();
}

void Tokenizer::runInserted() {
  if (done_ || isPaused_) return;
  const std::string rest = input_.substr(input_.size() - tail_);
  input_.resize(input_.size() - tail_);
  const bool wasEof = std::exchange(eof_, false);
  run();
  input_ += rest;
  eof_ = wasEof;
}

void Tokenizer::finish() {
  if (done_) return;
  eof_ = true;
  run();
}

void Tokenizer::setContent(Content content) {
  switch (content) {
    case Content::Data: state_ = State::Data; break;
    case Content::Rcdata: state_ = State::Rcdata; break;
    case Content::Rawtext: state_ = State::Rawtext; break;
    case Content::ScriptData: state_ = State::ScriptData; break;
    case Content::Plaintext: state_ = State::Plaintext; break;
    case Content::Cdata: state_ = State::Cdata; break;
  }
}

void Tokenizer::run() {
  while (!done_ && !isPaused_ && step()) {
  }
  // Only a lookahead that needs more input leaves something.
  input_.erase(0, pos_);
  pos_ = 0;
  if (!done_) flushText();
}

void Tokenizer::flushText() {
  if (text_.empty()) return;
  Token token;
  token.type = Token::Type::Text;
  token.text = text_;
  sink_.token(token);
  text_.clear();
}

void Tokenizer::emit() {
  flushText();
  state_ = State::Data;
  if (token_.type == Token::Type::StartTag) lastStartTag_ = token_.name;
  if (token_.type == Token::Type::Eof) done_ = true;
  sink_.token(token_);
}

void Tokenizer::copyUntil(std::string& out, std::string_view stops) {
  const size_t end = std::min(input_.find_first_of(stops, pos_), input_.size());
  out.append(input_, pos_, end - pos_);
  pos_ = end;
}

Tokenizer::Match Tokenizer::lookAhead(std::string_view upperCase, bool ignoreCase) const {
  const std::string_view next = std::string_view(input_).substr(pos_, upperCase.size());
  const std::string_view expected = upperCase.substr(0, next.size());
  if (ignoreCase ? !equalsIgnoreAsciiCase(next, expected) : next != expected) return Match::No;
  if (next.size() == upperCase.size()) return Match::Yes;
  return eof_ ? Match::No : Match::NeedMore;
}

void Tokenizer::startAttribute() {
  attributeName_.clear();
  droppedValue_.clear();
}

// Attributes are added once their name is complete, and their value later.
void Tokenizer::endAttributeName() {
  auto& all = token_.attributes;
  skipAttribute_ = token_.type == Token::Type::EndTag || all.size() >= kMaxAttributes ||
                   std::any_of(all.begin(), all.end(),
                               [&](const auto& a) { return a.name == attributeName_; });
  token_.hasDuplicate |= skipAttribute_;
  if (!skipAttribute_) all.push_back({attributeName_, {}});
}

// Where the value of the current attribute goes. That of a dropped one is
// collected too, and ignored.
std::string& Tokenizer::attributeValue() {
  return skipAttribute_ ? droppedValue_ : token_.attributes.back().value;
}

void Tokenizer::beginComment(std::string_view data) {
  token_.reset(Token::Type::Comment);
  token_.data = data;
}

bool Tokenizer::inAttribute() const {
  return returnState_ == State::AttributeValueDouble ||
         returnState_ == State::AttributeValueSingle ||
         returnState_ == State::AttributeValueUnquoted;
}

std::string& Tokenizer::referenceTarget() {
  return inAttribute() ? attributeValue() : text_;
}

// The input is at the first character after the ampersand. Returns false if more
// is needed to decide.
bool Tokenizer::namedReference() {
  const std::string_view rest = std::string_view(input_).substr(pos_);
  const EntityMatch match = matchEntity(rest);
  if (match.incomplete && !eof_) return false;
  state_ = returnState_;
  if (!match.entity) {
    // The specification's ambiguous ampersand state matters only for errors.
    referenceTarget() += '&';
    return true;
  }
  if (inAttribute() && rest[match.length - 1] != ';') {
    // URLs such as "?a=1&copy=2" are left alone.
    if (match.length == rest.size() && !eof_) {
      state_ = State::CharacterReference;
      return false;
    }
    if (match.length < rest.size() &&
        (rest[match.length] == '=' || isAsciiAlnum(rest[match.length]))) {
      referenceTarget() += '&';
      return true;
    }
  }
  appendUtf8(referenceTarget(), match.entity->first);
  if (match.entity->second) appendUtf8(referenceTarget(), match.entity->second);
  pos_ += match.length;
  return true;
}

void Tokenizer::endNumericReference() {
  char32_t c = code_;
  if (c == 0 || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) c = 0xFFFD;
  if (c >= 0x80 && c < 0xA0 && kC1Replacements[c - 0x80]) c = kC1Replacements[c - 0x80];
  appendUtf8(referenceTarget(), c);
  state_ = returnState_;
}

bool Tokenizer::step() {
  if (pos_ == input_.size() && !eof_) return false;
  const int c = pos_ < input_.size() ? static_cast<unsigned char>(input_[pos_]) : kEof;
  const char ch = static_cast<char>(c);

  const auto endOfFile = [&] {
    token_.reset(Token::Type::Eof);
    emit();
    return true;
  };
  // Consumes the character, unless it is the end of the file.
  const auto to = [&](State next) {
    if (c != kEof) ++pos_;
    state_ = next;
    return true;
  };
  const auto reconsume = [&](State next) {
    state_ = next;
    return true;
  };
  const auto consumeAndEmit = [&] {
    if (c != kEof) ++pos_;
    emit();  // the sink may change the state
    return true;
  };
  const auto startReference = [&](State from) {
    returnState_ = from;
    return to(State::CharacterReference);
  };
  // Text states that replace NUL.
  const auto textRun = [&](std::string_view stops) {
    if (c == 0) {
      text_ += kReplacement;
      ++pos_;
    } else {
      copyUntil(text_, stops);
    }
    return true;
  };
  const auto emitDoctypeQuirks = [&] {
    token_.forceQuirks = true;
    return consumeAndEmit();
  };

  switch (state_) {
    case State::Data:
      if (c == '&') return startReference(State::Data);
      if (c == '<') return to(State::TagOpen);
      if (c == kEof) return endOfFile();
      copyUntil(text_, "&<");
      return true;
    case State::Rcdata:
      if (c == '&') return startReference(State::Rcdata);
      if (c == '<') return textState_ = State::Rcdata, to(State::TextLessThan);
      if (c == kEof) return endOfFile();
      return textRun(std::string_view("&<\0", 3));
    case State::Rawtext:
    case State::ScriptData:
      if (c == '<') return textState_ = state_, to(State::TextLessThan);
      if (c == kEof) return endOfFile();
      return textRun(std::string_view("<\0", 2));
    case State::Plaintext:
      if (c == kEof) return endOfFile();
      return textRun(std::string_view("\0", 1));

    // ---- Tags ----
    case State::TagOpen:
      if (c == '!') return to(State::MarkupDeclarationOpen);
      if (c == '/') return to(State::EndTagOpen);
      if (c == '?') return temporary_ = "?", to(State::PiOpen);
      if (isAlpha(c)) return token_.reset(Token::Type::StartTag), reconsume(State::TagName);
      text_ += '<';
      return reconsume(State::Data);
    case State::EndTagOpen:
      if (isAlpha(c)) return token_.reset(Token::Type::EndTag), reconsume(State::TagName);
      if (c == '>') return to(State::Data);
      if (c == kEof) return text_ += "</", reconsume(State::Data);
      beginComment({});
      return reconsume(State::BogusComment);
    case State::TagName:
      if (isSpace(c)) return to(State::BeforeAttributeName);
      if (c == '/') return to(State::SelfClosingStartTag);
      if (c == '>') return consumeAndEmit();
      if (c == kEof) return endOfFile();
      if (c == 0) {
        token_.name += kReplacement;
      } else {
        token_.name += asciiLower(ch);
      }
      return to(State::TagName);

    // ---- End tags in text ----
    case State::TextLessThan:
      if (c == '/') return to(State::TextEndTagOpen);
      text_ += '<';
      if (textState_ == State::ScriptData && c == '!') {
        text_ += '!';
        return to(State::ScriptEscapeStart);
      }
      if (textState_ == State::ScriptEscaped && isAlpha(c)) {
        temporary_.clear();
        return reconsume(State::ScriptDoubleEscapeStart);
      }
      return reconsume(textState_);
    case State::TextEndTagOpen:
      if (isAlpha(c)) {
        token_.reset(Token::Type::EndTag);
        temporary_.clear();
        return reconsume(State::TextEndTagName);
      }
      text_ += "</";
      return reconsume(textState_);
    case State::TextEndTagName:
      if (isAlpha(c)) {
        token_.name += asciiLower(ch);
        temporary_ += ch;
        return to(State::TextEndTagName);
      }
      if (endsTagName(c) && token_.name == lastStartTag_) {
        if (c == '/') return to(State::SelfClosingStartTag);
        if (c == '>') return consumeAndEmit();
        return to(State::BeforeAttributeName);
      }
      text_ += "</";
      text_ += temporary_;
      return reconsume(textState_);

    // ---- "<!--" in scripts ----
    case State::ScriptEscapeStart:
    case State::ScriptEscapeStartDash:
      if (c != '-') return reconsume(State::ScriptData);
      text_ += '-';
      return to(state_ == State::ScriptEscapeStart ? State::ScriptEscapeStartDash
                                                   : State::ScriptEscapedDashDash);
    case State::ScriptEscaped:
    case State::ScriptEscapedDash:
    case State::ScriptEscapedDashDash:
      if (c == kEof) return endOfFile();
      if (c == '-') {
        text_ += '-';
        return to(state_ == State::ScriptEscaped ? State::ScriptEscapedDash
                                                 : State::ScriptEscapedDashDash);
      }
      if (c == '<') return textState_ = State::ScriptEscaped, to(State::TextLessThan);
      if (c == '>' && state_ == State::ScriptEscapedDashDash) {
        text_ += '>';
        return to(State::ScriptData);
      }
      state_ = State::ScriptEscaped;
      return textRun(std::string_view("-<\0", 3));
    case State::ScriptDoubleEscapeStart:
    case State::ScriptDoubleEscapeEnd: {
      const bool start = state_ == State::ScriptDoubleEscapeStart;
      const State before = start ? State::ScriptEscaped : State::ScriptDoubleEscaped;
      const State after = start ? State::ScriptDoubleEscaped : State::ScriptEscaped;
      if (endsTagName(c)) {
        text_ += ch;
        return to(temporary_ == "script" ? after : before);
      }
      if (!isAlpha(c)) return reconsume(before);
      temporary_ += asciiLower(ch);
      text_ += ch;
      return to(state_);
    }
    case State::ScriptDoubleEscaped:
    case State::ScriptDoubleEscapedDash:
    case State::ScriptDoubleEscapedDashDash:
      if (c == kEof) return endOfFile();
      if (c == '-') {
        text_ += '-';
        return to(state_ == State::ScriptDoubleEscaped ? State::ScriptDoubleEscapedDash
                                                       : State::ScriptDoubleEscapedDashDash);
      }
      if (c == '<') return text_ += '<', to(State::ScriptDoubleEscapedLessThan);
      if (c == '>' && state_ == State::ScriptDoubleEscapedDashDash) {
        text_ += '>';
        return to(State::ScriptData);
      }
      state_ = State::ScriptDoubleEscaped;
      return textRun(std::string_view("-<\0", 3));
    case State::ScriptDoubleEscapedLessThan:
      if (c != '/') return reconsume(State::ScriptDoubleEscaped);
      text_ += '/';
      temporary_.clear();
      return to(State::ScriptDoubleEscapeEnd);

    // ---- Attributes ----
    case State::BeforeAttributeName:
      if (isSpace(c)) return to(State::BeforeAttributeName);
      if (c == '/' || c == '>' || c == kEof) return reconsume(State::AfterAttributeName);
      startAttribute();
      if (c == '=') return attributeName_ = '=', to(State::AttributeName);
      return reconsume(State::AttributeName);
    case State::AttributeName:
      if (endsTagName(c) || c == kEof) {
        endAttributeName();
        return reconsume(State::AfterAttributeName);
      }
      if (c == '=') return endAttributeName(), to(State::BeforeAttributeValue);
      if (c == 0) {
        attributeName_ += kReplacement;
      } else {
        attributeName_ += asciiLower(ch);
      }
      return to(State::AttributeName);
    case State::AfterAttributeName:
      if (isSpace(c)) return to(State::AfterAttributeName);
      if (c == '/') return to(State::SelfClosingStartTag);
      if (c == '=') return to(State::BeforeAttributeValue);
      if (c == '>') return consumeAndEmit();
      if (c == kEof) return endOfFile();
      startAttribute();
      return reconsume(State::AttributeName);
    case State::BeforeAttributeValue:
      if (isSpace(c)) return to(State::BeforeAttributeValue);
      if (c == '"') return to(State::AttributeValueDouble);
      if (c == '\'') return to(State::AttributeValueSingle);
      if (c == '>') return consumeAndEmit();
      return reconsume(State::AttributeValueUnquoted);
    case State::AttributeValueDouble:
    case State::AttributeValueSingle: {
      const bool isDouble = state_ == State::AttributeValueDouble;
      if (c == (isDouble ? '"' : '\'')) return to(State::AfterAttributeValue);
      if (c == '&') return startReference(state_);
      if (c == kEof) return endOfFile();
      std::string& value = attributeValue();
      if (c == 0) return value += kReplacement, to(state_);
      copyUntil(value, isDouble ? std::string_view("\"&\0", 3) : std::string_view("'&\0", 3));
      return true;
    }
    case State::AttributeValueUnquoted:
      if (isSpace(c)) return to(State::BeforeAttributeName);
      if (c == '&') return startReference(state_);
      if (c == '>') return consumeAndEmit();
      if (c == kEof) return endOfFile();
      if (c == 0) return attributeValue() += kReplacement, to(state_);
      copyUntil(attributeValue(), std::string_view(" \n\t\f&>\0", 7));
      return true;
    case State::AfterAttributeValue:
      if (isSpace(c)) return to(State::BeforeAttributeName);
      if (c == '/') return to(State::SelfClosingStartTag);
      if (c == '>') return consumeAndEmit();
      if (c == kEof) return endOfFile();
      return reconsume(State::BeforeAttributeName);
    case State::SelfClosingStartTag:
      if (c == '>') return token_.selfClosing = true, consumeAndEmit();
      if (c == kEof) return endOfFile();
      return reconsume(State::BeforeAttributeName);

    // ---- Comments ----
    case State::BogusComment:
      if (c == '>' || c == kEof) return consumeAndEmit();
      if (c == 0) return token_.data += kReplacement, to(State::BogusComment);
      copyUntil(token_.data, std::string_view(">\0", 2));
      return true;
    case State::MarkupDeclarationOpen: {
      Match match = lookAhead("--", false);
      if (match == Match::Yes) {
        pos_ += 2;
        beginComment({});
        return reconsume(State::CommentStart);
      }
      if (match == Match::NeedMore) return false;
      match = lookAhead("DOCTYPE", true);
      if (match == Match::Yes) {
        pos_ += 7;
        return reconsume(State::Doctype);
      }
      if (match == Match::NeedMore) return false;
      match = lookAhead("[CDATA[", false);
      if (match == Match::Yes) {
        pos_ += 7;
        flushText();
        if (sink_.allowsCdata()) return reconsume(State::Cdata);
        beginComment("[CDATA[");
        return reconsume(State::BogusComment);
      }
      if (match == Match::NeedMore) return false;
      beginComment({});
      return reconsume(State::BogusComment);
    }
    case State::CommentStart:
      if (c == '-') return to(State::CommentStartDash);
      if (c == '>') return consumeAndEmit();
      return reconsume(State::Comment);
    case State::CommentStartDash:
      if (c == '-') return to(State::CommentEnd);
      if (c == '>' || c == kEof) return consumeAndEmit();
      token_.data += '-';
      return reconsume(State::Comment);
    case State::Comment:
      if (c == '<') return token_.data += '<', to(State::CommentLessThan);
      if (c == '-') return to(State::CommentEndDash);
      if (c == kEof) return consumeAndEmit();
      if (c == 0) return token_.data += kReplacement, to(State::Comment);
      copyUntil(token_.data, std::string_view("<-\0", 3));
      return true;
    // These four only find nested comments, which are an error but have no
    // other effect; they still decide how the dashes are read.
    case State::CommentLessThan:
      if (c == '!') return token_.data += '!', to(State::CommentLessThanBang);
      if (c == '<') return token_.data += '<', to(State::CommentLessThan);
      return reconsume(State::Comment);
    case State::CommentLessThanBang:
      if (c == '-') return to(State::CommentLessThanBangDash);
      return reconsume(State::Comment);
    case State::CommentLessThanBangDash:
      if (c == '-') return to(State::CommentLessThanBangDashDash);
      return reconsume(State::CommentEndDash);
    case State::CommentLessThanBangDashDash:
      return reconsume(State::CommentEnd);
    case State::CommentEndDash:
      if (c == '-') return to(State::CommentEnd);
      if (c == kEof) return consumeAndEmit();
      token_.data += '-';
      return reconsume(State::Comment);
    case State::CommentEnd:
      if (c == '>' || c == kEof) return consumeAndEmit();
      if (c == '!') return to(State::CommentEndBang);
      if (c == '-') return token_.data += '-', to(State::CommentEnd);
      token_.data += "--";
      return reconsume(State::Comment);
    case State::CommentEndBang:
      if (c == '>' || c == kEof) return consumeAndEmit();
      token_.data += "--!";
      if (c == '-') return to(State::CommentEndDash);
      return reconsume(State::Comment);

    // ---- DOCTYPE ----
    case State::Doctype:
      if (c == kEof) return token_.reset(Token::Type::Doctype), emitDoctypeQuirks();
      if (isSpace(c)) return to(State::BeforeDoctypeName);
      return reconsume(State::BeforeDoctypeName);
    case State::BeforeDoctypeName:
      if (isSpace(c)) return to(State::BeforeDoctypeName);
      token_.reset(Token::Type::Doctype);
      if (c == '>' || c == kEof) return emitDoctypeQuirks();
      return reconsume(State::DoctypeName);
    case State::DoctypeName:
      if (isSpace(c)) return to(State::AfterDoctypeName);
      if (c == '>') return consumeAndEmit();
      if (c == kEof) return emitDoctypeQuirks();
      if (c == 0) {
        token_.name += kReplacement;
      } else {
        token_.name += asciiLower(ch);
      }
      return to(State::DoctypeName);
    case State::AfterDoctypeName: {
      if (isSpace(c)) return to(State::AfterDoctypeName);
      if (c == '>') return consumeAndEmit();
      if (c == kEof) return emitDoctypeQuirks();
      const Match isPublic = lookAhead("PUBLIC", true);
      const Match isSystem = lookAhead("SYSTEM", true);
      if (isPublic == Match::NeedMore || isSystem == Match::NeedMore) return false;
      if (isPublic == Match::Yes || isSystem == Match::Yes) {
        pos_ += 6;
        return reconsume(isPublic == Match::Yes ? State::AfterDoctypePublicKeyword
                                                : State::AfterDoctypeSystemKeyword);
      }
      token_.forceQuirks = true;
      return reconsume(State::BogusDoctype);
    }
    case State::AfterDoctypePublicKeyword:
    case State::BeforeDoctypePublicId:
      if (isSpace(c)) return to(State::BeforeDoctypePublicId);
      if (c == '"') return token_.publicId = "", to(State::DoctypePublicIdDouble);
      if (c == '\'') return token_.publicId = "", to(State::DoctypePublicIdSingle);
      if (c == '>' || c == kEof) return emitDoctypeQuirks();
      token_.forceQuirks = true;
      return reconsume(State::BogusDoctype);
    case State::AfterDoctypeSystemKeyword:
    case State::BeforeDoctypeSystemId:
      if (isSpace(c)) return to(State::BeforeDoctypeSystemId);
      if (c == '"') return token_.systemId = "", to(State::DoctypeSystemIdDouble);
      if (c == '\'') return token_.systemId = "", to(State::DoctypeSystemIdSingle);
      if (c == '>' || c == kEof) return emitDoctypeQuirks();
      token_.forceQuirks = true;
      return reconsume(State::BogusDoctype);
    case State::DoctypePublicIdDouble:
    case State::DoctypePublicIdSingle:
    case State::DoctypeSystemIdDouble:
    case State::DoctypeSystemIdSingle: {
      const bool isPublic =
          state_ == State::DoctypePublicIdDouble || state_ == State::DoctypePublicIdSingle;
      const bool isDouble =
          state_ == State::DoctypePublicIdDouble || state_ == State::DoctypeSystemIdDouble;
      if (c == (isDouble ? '"' : '\'')) {
        return to(isPublic ? State::AfterDoctypePublicId : State::AfterDoctypeSystemId);
      }
      if (c == '>' || c == kEof) return emitDoctypeQuirks();
      std::string& id = isPublic ? *token_.publicId : *token_.systemId;
      if (c == 0) {
        id += kReplacement;
      } else {
        id += ch;
      }
      return to(state_);
    }
    case State::AfterDoctypePublicId:
    case State::BetweenDoctypeIds:
      if (isSpace(c)) return to(State::BetweenDoctypeIds);
      if (c == '>') return consumeAndEmit();
      if (c == '"') return token_.systemId = "", to(State::DoctypeSystemIdDouble);
      if (c == '\'') return token_.systemId = "", to(State::DoctypeSystemIdSingle);
      if (c == kEof) return emitDoctypeQuirks();
      token_.forceQuirks = true;
      return reconsume(State::BogusDoctype);
    case State::AfterDoctypeSystemId:
      if (isSpace(c)) return to(State::AfterDoctypeSystemId);
      if (c == '>') return consumeAndEmit();
      if (c == kEof) return emitDoctypeQuirks();
      return reconsume(State::BogusDoctype);
    case State::BogusDoctype:
      if (c == '>' || c == kEof) return consumeAndEmit();
      return to(State::BogusDoctype);

    // ---- CDATA sections ----
    case State::Cdata:
      if (c == ']') return to(State::CdataBracket);
      if (c == kEof) return endOfFile();
      copyUntil(text_, "]");  // the tree builder replaces NUL
      return true;
    case State::CdataBracket:
      if (c == ']') return to(State::CdataEnd);
      text_ += ']';
      return reconsume(State::Cdata);
    case State::CdataEnd:
      if (c == ']') return text_ += ']', to(State::CdataEnd);
      if (c == '>') return to(State::Data);
      text_ += "]]";
      return reconsume(State::Cdata);

    // ---- Processing instructions ----
    case State::PiOpen:
      if (c == kEof) return endOfFile();
      if (isAlpha(c) || c == '_') return reconsume(State::PiTarget);
      beginComment(temporary_);
      return reconsume(State::BogusComment);
    case State::PiTarget: {
      if (c == kEof) return endOfFile();
      if (isAlpha(c) || isDigit(c) || c == '-' || c == '_') {
        temporary_ += ch;
        return to(State::PiTarget);
      }
      const std::string_view target = std::string_view(temporary_).substr(1);
      if (!(isSpace(c) || c == '?' || c == '>') || equalsIgnoreAsciiCase(target, "xml") ||
          equalsIgnoreAsciiCase(target, "xml-stylesheet")) {
        beginComment(temporary_);
        return reconsume(State::BogusComment);
      }
      token_.reset(Token::Type::ProcessingInstruction);
      token_.name = target;
      return reconsume(State::AfterPiTarget);
    }
    case State::AfterPiTarget:
      if (isSpace(c)) return to(State::AfterPiTarget);
      return reconsume(State::PiData);
    case State::PiData:
      if (c == '?') return to(State::PiQuestionable);
      if (c == '>') return consumeAndEmit();
      if (c == kEof) return endOfFile();
      copyUntil(token_.data, "?>");
      return true;
    case State::PiQuestionable:
      if (c == '>') return consumeAndEmit();
      if (c == kEof) return endOfFile();
      token_.data += '?';
      return reconsume(State::PiData);

    // ---- Character references ----
    case State::CharacterReference:
      if (c == '#') return to(State::NumericReference);
      if (isAlpha(c) || isDigit(c)) return namedReference();
      referenceTarget() += '&';
      return reconsume(returnState_);
    case State::NumericReference:
      code_ = 0;
      if (c == 'x' || c == 'X') {
        temporary_ = ch;
        return to(State::HexReferenceStart);
      }
      if (isDigit(c)) return reconsume(State::DecimalReference);
      referenceTarget() += "&#";
      return reconsume(returnState_);
    case State::HexReferenceStart:
      if (hexDigit(c) >= 0) return reconsume(State::HexReference);
      referenceTarget() += "&#" + temporary_;
      return reconsume(returnState_);
    case State::HexReference:
    case State::DecimalReference: {
      const bool hex = state_ == State::HexReference;
      if (hex ? hexDigit(c) >= 0 : isDigit(c)) {
        // Larger numbers are all equally out of range; do not overflow.
        code_ = std::min<uint32_t>(code_ * (hex ? 16 : 10) + static_cast<uint32_t>(hexDigit(c)),
                                   0x110000);
        return to(state_);
      }
      if (c == ';') ++pos_;
      endNumericReference();
      return true;
    }
  }
  TWB_CHECK(false) << "unreachable";
  return false;
}

}  // namespace twb::html
