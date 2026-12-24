#include "js/regexp.h"

#include <unicode/uchar.h>
#include <unicode/uscript.h>
#include <unicode/uset.h>
#include <unicode/ustring.h>

#include <algorithm>
#include <map>
#include <set>
#include <unordered_map>

#include "base/log.h"
#include "js/lexer.h"
#include "js/numbers.h"

namespace twb::js::regexp {
namespace {

constexpr char32_t kLast = 0x10FFFF;

// ---- Sets of characters ----

struct CharSet {
  std::vector<std::pair<char32_t, char32_t>> ranges;  // sorted and apart after normalise()
  std::set<std::u32string> strings;                   // with the v flag: more or less than one character

  void add(char32_t from, char32_t to) { ranges.emplace_back(from, to); }
  void add(char32_t c) { add(c, c); }
  void add(const CharSet& o) {
    ranges.insert(ranges.end(), o.ranges.begin(), o.ranges.end());
    strings.insert(o.strings.begin(), o.strings.end());
  }
  void normalise() {
    std::sort(ranges.begin(), ranges.end());
    size_t n = 0;
    for (const auto& r : ranges) {
      if (n > 0 && r.first <= ranges[n - 1].second + 1) {
        ranges[n - 1].second = std::max(ranges[n - 1].second, r.second);
      } else {
        ranges[n++] = r;
      }
    }
    ranges.resize(n);
  }
  bool contains(char32_t c) const {
    auto it = std::upper_bound(ranges.begin(), ranges.end(), c, [](char32_t x, const auto& r) { return x < r.first; });
    return it != ranges.begin() && c <= std::prev(it)->second;
  }
  CharSet complement() const {
    CharSet out;
    char32_t from = 0;
    for (const auto& [a, b] : ranges) {
      if (a > from) out.add(from, a - 1);
      from = b + 1;
    }
    if (from <= kLast) out.add(from, kLast);
    return out;
  }
  CharSet intersect(const CharSet& o) const {
    CharSet out;
    for (size_t i = 0, j = 0; i < ranges.size() && j < o.ranges.size();) {
      const char32_t a = std::max(ranges[i].first, o.ranges[j].first), b = std::min(ranges[i].second, o.ranges[j].second);
      if (a <= b) out.add(a, b);
      if (ranges[i].second < o.ranges[j].second) {
        ++i;
      } else {
        ++j;
      }
    }
    for (const auto& s : strings) {
      if (o.strings.contains(s)) out.strings.insert(s);
    }
    return out;
  }
  CharSet minus(const CharSet& o) const {
    CharSet all = o.complement();
    CharSet out = intersect(all);
    out.strings.clear();
    for (const auto& s : strings) {
      if (!o.strings.contains(s)) out.strings.insert(s);
    }
    return out;
  }
};

char32_t foldUnicode(char32_t c) {
  if (c < 128) return c >= 'A' && c <= 'Z' ? c + 32 : c;
  return static_cast<char32_t>(u_foldCase(static_cast<UChar32>(c), U_FOLD_CASE_DEFAULT));
}

// Without the u flag: upper case, if that is one code unit and does not turn
// other characters into ASCII.
char32_t foldSimple(char32_t c) {
  if (c < 128) return c >= 'a' && c <= 'z' ? c - 32 : c;
  if (c > 0xFFFF) return c;
  const UChar in = static_cast<UChar>(c);
  UChar out[8];
  UErrorCode status = U_ZERO_ERROR;
  const int32_t n = u_strToUpper(out, 8, &in, 1, "", &status);
  if (U_FAILURE(status) || n != 1 || out[0] < 128) return c;
  return out[0];
}

// The characters that folding changes.
const std::vector<std::pair<char32_t, char32_t>>& foldings(bool isUnicode) {
  static const auto make = [](bool unicode) {
    std::vector<std::pair<char32_t, char32_t>> out;
    USet* cased = uset_openEmpty();
    UErrorCode status = U_ZERO_ERROR;
    uset_applyIntPropertyValue(cased, UCHAR_CHANGES_WHEN_CASEMAPPED, 1, &status);
    for (int32_t i = 0; i < uset_getItemCount(cased); ++i) {
      UChar32 from = 0, to = 0;
      if (uset_getItem(cased, i, &from, &to, nullptr, 0, &status) != 0) continue;
      for (UChar32 c = from; c <= to; ++c) {
        const auto u = static_cast<char32_t>(c);
        const char32_t f = unicode ? foldUnicode(u) : foldSimple(u);
        if (f != u) out.emplace_back(u, f);
      }
    }
    uset_close(cased);
    return out;
  };
  static const auto unicodeFoldings = make(true), simpleFoldings = make(false);
  return isUnicode ? unicodeFoldings : simpleFoldings;
}

CharSet fromIcu(const USet* set) {
  CharSet out;
  UErrorCode status = U_ZERO_ERROR;
  for (int32_t i = 0; i < uset_getItemCount(set); ++i) {
    UChar32 from = 0, to = 0;
    UChar text[64];
    const int32_t n = uset_getItem(set, i, &from, &to, text, 64, &status);
    if (n == 0) {
      out.add(static_cast<char32_t>(from), static_cast<char32_t>(to));
    } else {
      const Chars c{std::u16string_view(text, static_cast<size_t>(n))};
      std::u32string s;
      for (size_t at = 0; at < c.size;) s += c.codePointAt(at);
      out.strings.insert(s);
    }
  }
  return out;
}

const CharSet& digitSet() {
  static const CharSet s{{{'0', '9'}}, {}};
  return s;
}
const CharSet& wordSet() {
  static const CharSet s{{{'0', '9'}, {'A', 'Z'}, {'_', '_'}, {'a', 'z'}}, {}};
  return s;
}
const CharSet& spaceSet() {
  static const CharSet s = [] {
    CharSet out;
    for (char32_t c = 0; c < 0x10000; ++c) {
      if (isSpace(static_cast<char16_t>(c))) out.add(c);
    }
    out.normalise();
    return out;
  }();
  return s;
}

bool isLineEnd(char32_t c) { return c == '\n' || c == '\r' || c == 0x2028 || c == 0x2029; }

// Exactly the names that the standard allows; ICU is more generous.
bool propertySet(const std::string& name, const std::string& value, bool hasValue, bool allowStrings, CharSet& out) {
  UErrorCode status = U_ZERO_ERROR;
  const auto byValue = [&](UProperty names, UProperty property, const std::string& wanted) {
    const int32_t v = u_getPropertyValueEnum(names, wanted.c_str());
    if (v == UCHAR_INVALID_CODE) return false;
    bool isExact = false;
    for (int choice = 0; choice < 8; ++choice) {
      const char* known = u_getPropertyValueName(names, v, static_cast<UPropertyNameChoice>(choice));
      if (known && wanted == known) isExact = true;
    }
    if (!isExact) return false;
    USet* set = uset_openEmpty();
    uset_applyIntPropertyValue(set, property, v, &status);
    out = fromIcu(set);
    uset_close(set);
    return U_SUCCESS(status) != 0;
  };
  if (hasValue) {
    if (name == "General_Category" || name == "gc") return byValue(UCHAR_GENERAL_CATEGORY_MASK, UCHAR_GENERAL_CATEGORY_MASK, value);
    if (name == "Script" || name == "sc") return byValue(UCHAR_SCRIPT, UCHAR_SCRIPT, value);
    if (name == "Script_Extensions" || name == "scx") return byValue(UCHAR_SCRIPT, UCHAR_SCRIPT_EXTENSIONS, value);
    return false;
  }
  if (name == "Any") {
    out.add(0, kLast);
    return true;
  }
  if (name == "ASCII") {
    out.add(0, 127);
    return true;
  }
  if (name == "Assigned") {
    if (!byValue(UCHAR_GENERAL_CATEGORY_MASK, UCHAR_GENERAL_CATEGORY_MASK, "Cn")) return false;
    out = out.complement();
    return true;
  }
  static const std::set<std::string> binaries = {
      "ASCII_Hex_Digit", "AHex", "Alphabetic", "Alpha", "Bidi_Control", "Bidi_C", "Bidi_Mirrored", "Bidi_M",
      "Case_Ignorable", "CI", "Cased", "Changes_When_Casefolded", "CWCF", "Changes_When_Casemapped", "CWCM",
      "Changes_When_Lowercased", "CWL", "Changes_When_NFKC_Casefolded", "CWKCF", "Changes_When_Titlecased", "CWT",
      "Changes_When_Uppercased", "CWU", "Dash", "Default_Ignorable_Code_Point", "DI", "Deprecated", "Dep",
      "Diacritic", "Dia", "Emoji", "Emoji_Component", "EComp", "Emoji_Modifier", "EMod", "Emoji_Modifier_Base",
      "EBase", "Emoji_Presentation", "EPres", "Extended_Pictographic", "ExtPict", "Extender", "Ext",
      "Grapheme_Base", "Gr_Base", "Grapheme_Extend", "Gr_Ext", "Hex_Digit", "Hex", "IDS_Binary_Operator", "IDSB",
      "IDS_Trinary_Operator", "IDST", "ID_Continue", "IDC", "ID_Start", "IDS", "Ideographic", "Ideo",
      "Join_Control", "Join_C", "Logical_Order_Exception", "LOE", "Lowercase", "Lower", "Math",
      "Noncharacter_Code_Point", "NChar", "Pattern_Syntax", "Pat_Syn", "Pattern_White_Space", "Pat_WS",
      "Quotation_Mark", "QMark", "Radical", "Regional_Indicator", "RI", "Sentence_Terminal", "STerm",
      "Soft_Dotted", "SD", "Terminal_Punctuation", "Term", "Unified_Ideograph", "UIdeo", "Uppercase", "Upper",
      "Variation_Selector", "VS", "White_Space", "space", "XID_Continue", "XIDC", "XID_Start", "XIDS"};
  static const std::map<std::string, UProperty> stringSets = {
      {"Basic_Emoji", UCHAR_BASIC_EMOJI}, {"Emoji_Keycap_Sequence", UCHAR_EMOJI_KEYCAP_SEQUENCE},
      {"RGI_Emoji_Flag_Sequence", UCHAR_RGI_EMOJI_FLAG_SEQUENCE},
      {"RGI_Emoji_Modifier_Sequence", UCHAR_RGI_EMOJI_MODIFIER_SEQUENCE},
      {"RGI_Emoji_Tag_Sequence", UCHAR_RGI_EMOJI_TAG_SEQUENCE},
      {"RGI_Emoji_ZWJ_Sequence", UCHAR_RGI_EMOJI_ZWJ_SEQUENCE}, {"RGI_Emoji", UCHAR_RGI_EMOJI}};
  UProperty property = UCHAR_INVALID_CODE;
  if (binaries.contains(name)) {
    property = u_getPropertyEnum(name.c_str());
  } else if (const auto it = stringSets.find(name); it != stringSets.end() && allowStrings) {
    property = it->second;
  }
  if (property == UCHAR_INVALID_CODE) {
    return byValue(UCHAR_GENERAL_CATEGORY_MASK, UCHAR_GENERAL_CATEGORY_MASK, name);
  }
  const USet* set = u_getBinaryPropertySet(property, &status);
  if (U_FAILURE(status)) return false;
  out = fromIcu(set);
  return true;
}

}  // namespace

// ---- Instructions ----

enum class Op : uint8_t {
  Char, Any, AnyButLineEnd, Set, Split, SplitLazy, Jump, Save, ClearSaves, Start, End, StartLine, EndLine, Word,
  NotWord, BackReference, LookStart, LookEnd, NotLookStart, NotLookEnd, LoopStart, LoopCheck, LoopNext, Repeat,
  Fail, Match,
};

struct Instruction {
  Op op;
  bool isBack = false;        // reads to the left, in a lookbehind
  bool ignoreCase = false;
  bool isGreedy = true;
  uint32_t a = 0, b = 0;      // registers, targets, characters
  uint32_t min = 0, max = 0;  // of loops
};

struct Compiled {
  std::vector<Instruction> code;
  std::vector<CharSet> sets;
  std::vector<std::vector<uint32_t>> references;  // the groups that a \k<name> may mean
  std::vector<Group> names;
  uint32_t groups = 1, registers = 0;
  uint8_t flags = 0;
  bool isUnicode() const { return flags & (kUnicode | kUnicodeSets); }
};

void CompiledDeleter::operator()(Compiled* c) const { delete c; }

namespace {

constexpr uint32_t kInfinite = UINT32_MAX;

struct Term;
using TermPtr = std::unique_ptr<Term>;

struct Term {
  enum Kind : uint8_t { Empty, Char, Any, Set, Sequence, Choice, Group, Capture, Look, Assertion, Reference, Named, Loop } kind;
  char32_t c = 0;
  CharSet set;
  std::vector<TermPtr> parts;
  uint32_t index = 0;           // captures and references
  uint32_t firstGroup = 0, lastGroup = 0;
  std::u16string name;
  Op op = Op::Fail;
  bool isBehind = false, isNegative = false, isGreedy = true;
  uint8_t flags = 0;
  uint32_t min = 0, max = 0;
};

class Parser {
 public:
  Parser(Chars p, uint8_t flags, Compiled& out) : p_(p), flags_(flags), out_(out) {
    isUnicode_ = flags & (kUnicode | kUnicodeSets);
    isSets_ = flags & kUnicodeSets;
  }

  bool parse(std::string& problem) {
    countGroups();
    TermPtr all = disjunction();
    if (problem_.empty() && at_ < p_.size) fail(p_[at_] == ')' ? "unmatched )" : "unexpected character");
    if (problem_.empty()) {
      for (const auto& [t, name] : namedReferences_) {
        if (!hasName(name)) fail("there is no group with this name");
      }
      if (largestReference_ >= groups_ && isUnicode_) fail("there is no such group");
    }
    if (!problem_.empty()) {
      problem = problem_;
      return false;
    }
    out_.groups = groups_;
    out_.flags = flags_;
    out_.names = names_;
    emit({Op::Save, false, false, true, 0});
    generate(*all, false);
    emit({Op::Save, false, false, true, 1});
    emit({Op::Match});
    if (out_.code.size() > (1u << 22)) {
      problem = "it is too large";
      return false;
    }
    return true;
  }

 private:
  // ---- Reading ----

  void fail(const char* message) {
    if (problem_.empty()) problem_ = message;
    at_ = p_.size;
  }
  bool ok() const { return problem_.empty(); }
  bool end() const { return at_ >= p_.size; }
  char16_t peek(size_t ahead = 0) const { return at_ + ahead < p_.size ? p_[at_ + ahead] : u'\0'; }
  bool eat(char16_t c) {
    if (end() || p_[at_] != c) return false;
    ++at_;
    return true;
  }
  bool eat(std::string_view s) {
    if (p_.size - at_ < s.size() || p_.sub(at_, s.size()) != Chars(s)) return false;
    at_ += s.size();
    return true;
  }
  char32_t next() {
    if (isUnicode_) return p_.codePointAt(at_);
    return p_[at_++];
  }
  static TermPtr make(Term::Kind kind) {
    auto t = std::make_unique<Term>();
    t->kind = kind;
    return t;
  }

  // How many groups there are, and whether some have names, matters to escapes
  // that come before them.
  void countGroups() {
    bool isInClass = false;
    for (size_t i = 0; i < p_.size; ++i) {
      const char16_t c = p_[i];
      if (c == '\\') {
        ++i;
      } else if (c == '[') {
        isInClass = true;
      } else if (c == ']') {
        isInClass = false;
      } else if (c == '(' && !isInClass) {
        const bool isSpecial = i + 1 < p_.size && p_[i + 1] == '?';
        const bool isNamed = isSpecial && i + 3 < p_.size && p_[i + 2] == '<' && p_[i + 3] != '=' && p_[i + 3] != '!';
        hasNames_ |= isNamed;
        if (!isSpecial || isNamed) ++total_;
      }
    }
  }

  bool hasName(const std::u16string& name) const {
    return std::any_of(names_.begin(), names_.end(), [&](const Group& g) { return g.name == name; });
  }

  TermPtr disjunction() {
    if (++depth_ > 1000) {
      fail("it is nested too deeply");
      return make(Term::Empty);
    }
    auto choice = make(Term::Choice);
    // Names may be used again in another alternative only.
    const auto before = active_;
    auto all = active_;
    do {
      active_ = before;
      auto sequence = make(Term::Sequence);
      while (!end() && peek() != '|' && peek() != ')') {
        if (TermPtr t = term()) sequence->parts.push_back(std::move(t));
      }
      choice->parts.push_back(std::move(sequence));
      all.insert(active_.begin(), active_.end());
    } while (eat('|'));
    active_ = all;
    --depth_;
    return choice->parts.size() == 1 ? std::move(choice->parts[0]) : std::move(choice);
  }

  TermPtr assertion(Op op) {
    auto t = make(Term::Assertion);
    t->op = op;
    t->flags = flags_;
    return t;
  }

  TermPtr term() {
    const uint32_t firstGroup = groups_;
    TermPtr atom;
    bool isQuantifiable = true;
    if (eat('^')) return assertion(flags_ & kMultiline ? Op::StartLine : Op::Start);
    if (eat('$')) return assertion(flags_ & kMultiline ? Op::EndLine : Op::End);
    if (eat("\\b")) return assertion(Op::Word);
    if (eat("\\B")) return assertion(Op::NotWord);
    if (peek() == '(') {
      if (p_.size - at_ > 2 && p_[at_ + 1] == '?' && (p_[at_ + 2] == '=' || p_[at_ + 2] == '!')) {
        atom = look(false, p_[at_ + 2] == '!', 3);
        isQuantifiable = !isUnicode_;
      } else if (p_.size - at_ > 3 && p_[at_ + 1] == '?' && p_[at_ + 2] == '<' && (p_[at_ + 3] == '=' || p_[at_ + 3] == '!')) {
        atom = look(true, p_[at_ + 3] == '!', 4);
        isQuantifiable = false;
      } else {
        ++at_;
        atom = group();
      }
    } else if (peek() == '.') {
      ++at_;
      atom = make(Term::Any);
    } else if (peek() == '[') {
      ++at_;
      atom = characterClass();
    } else if (peek() == '\\') {
      ++at_;
      atom = escape();
    } else {
      const char16_t c = peek();
      if (c == '*' || c == '+' || c == '?') {
        fail("nothing to repeat");
        return nullptr;
      }
      if (c == '{' || c == '}' || c == ']') {
        uint32_t min = 0, max = 0;
        const size_t before = at_;
        if (isUnicode_ || (c == '{' && braces(min, max))) {
          fail(isUnicode_ ? "lone bracket" : "nothing to repeat");
          return nullptr;
        }
        at_ = before;
      }
      atom = make(Term::Char);
      atom->c = next();
    }
    if (!atom || !ok()) return nullptr;
    atom->flags = flags_;
    uint32_t min = 0, max = 0;
    if (eat('*')) {
      max = kInfinite;
    } else if (eat('+')) {
      min = 1;
      max = kInfinite;
    } else if (eat('?')) {
      max = 1;
    } else if (peek() == '{') {
      const size_t before = at_;
      if (!braces(min, max)) {
        if (isUnicode_) fail("invalid quantifier");
        at_ = before;
        return atom;
      }
      if (min > max) fail("the numbers of a quantifier are out of order");
    } else {
      return atom;
    }
    if (!isQuantifiable) fail("nothing to repeat");
    auto loop = make(Term::Loop);
    loop->min = min;
    loop->max = max;
    loop->isGreedy = !eat('?');
    loop->firstGroup = firstGroup;
    loop->lastGroup = groups_;
    loop->parts.push_back(std::move(atom));
    return loop;
  }

  bool braces(uint32_t& min, uint32_t& max) {
    ++at_;
    const auto number = [&](uint32_t& out) {
      const size_t start = at_;
      uint64_t v = 0;
      while (!end() && peek() >= '0' && peek() <= '9') v = std::min<uint64_t>(v * 10 + (p_[at_++] - u'0'), kInfinite - 1);
      out = static_cast<uint32_t>(v);
      return at_ > start;
    };
    if (!number(min)) return false;
    max = min;
    if (eat(',')) {
      if (!number(max)) max = kInfinite;
    }
    return eat('}');
  }

  TermPtr look(bool isBehind, bool isNegative, size_t skip) {
    at_ += skip;
    auto t = make(Term::Look);
    t->isBehind = isBehind;
    t->isNegative = isNegative;
    t->firstGroup = groups_;
    t->parts.push_back(disjunction());
    t->lastGroup = groups_;
    if (!eat(')')) fail("unterminated group");
    return t;
  }

  TermPtr group() {
    auto t = make(Term::Group);
    const uint8_t before = flags_;
    if (eat('?')) {
      if (eat('<')) {
        t->kind = Term::Capture;
        t->index = groups_++;
        std::u16string name;
        if (!groupName(name)) return nullptr;
        if (!active_.insert(name).second) fail("the name of a group is there twice");
        names_.push_back({name, t->index});
      } else {
        // Flags for this group only.
        uint8_t on = 0, off = 0;
        bool isOff = false, any = false;
        while (!end() && peek() != ':') {
          const char16_t c = p_[at_++];
          if (c == '-' && !isOff) {
            isOff = true;
            continue;
          }
          const uint8_t f = c == 'i' ? kIgnoreCase : c == 'm' ? kMultiline : c == 's' ? kDotAll : 0;
          if (f == 0 || ((on | off) & f)) {
            fail("invalid group");
            return nullptr;
          }
          (isOff ? off : on) |= f;
          any = true;
        }
        if ((isOff && !any) || !eat(':')) fail("invalid group");
        flags_ = static_cast<uint8_t>((flags_ | on) & ~off);
      }
    } else {
      t->kind = Term::Capture;
      t->index = groups_++;
    }
    t->parts.push_back(disjunction());
    flags_ = before;
    if (!eat(')')) fail("unterminated group");
    return t;
  }

  bool unicodeEscape(char32_t& c, bool isUnicode) {
    // Behind \u. Leaves the position alone if it is none.
    const size_t before = at_;
    const auto four = [&](char32_t& out) {
      out = 0;
      for (int i = 0; i < 4; ++i, ++at_) {
        const int v = end() ? 16 : digitValue(p_[at_]);
        if (v >= 16) return false;
        out = out * 16 + static_cast<char32_t>(v);
      }
      return true;
    };
    if (isUnicode && eat('{')) {
      c = 0;
      const size_t start = at_;
      while (!end() && digitValue(peek()) < 16 && c <= kLast) c = c * 16 + static_cast<char32_t>(digitValue(p_[at_++]));
      if (at_ > start && c <= kLast && eat('}')) return true;
      at_ = before;
      return false;
    }
    if (!four(c)) {
      at_ = before;
      return false;
    }
    if (isUnicode && (c & 0xFC00) == 0xD800 && peek() == '\\' && peek(1) == 'u') {
      const size_t middle = at_;
      at_ += 2;
      char32_t low = 0;
      if (four(low) && (low & 0xFC00) == 0xDC00) {
        c = 0x10000 + ((c & 0x3FF) << 10) + (low & 0x3FF);
      } else {
        at_ = middle;
      }
    }
    return true;
  }

  bool groupName(std::u16string& out) {
    // Always whole characters, whatever the flags say.
    while (!end() && peek() != '>') {
      char32_t c = p_.codePointAt(at_);
      if (c == '\\') {
        if (!eat('u') || !unicodeEscape(c, true)) {
          fail("invalid name of a group");
          return false;
        }
      }
      if (!(out.empty() ? isIdentifierStart(c) : isIdentifierPart(c))) {
        fail("invalid name of a group");
        return false;
      }
      if (c > 0xFFFF) {
        out += static_cast<char16_t>(0xD7C0 + (c >> 10));
        c = 0xDC00 + (c & 0x3FF);
      }
      out += static_cast<char16_t>(c);
    }
    if (out.empty() || !eat('>')) {
      fail("invalid name of a group");
      return false;
    }
    return true;
  }

  // Of \d and the like. Returns false if it is something else.
  bool classEscape(CharSet& out) {
    const char16_t c = peek();
    const auto take = [&](const CharSet& s, bool isNegative) {
      ++at_;
      CharSet folded = fold(s);
      out = isNegative ? invert(folded) : folded;
      return true;
    };
    switch (c) {
      case 'd': return take(digitSet(), false);
      case 'D': return take(digitSet(), true);
      case 's': return take(spaceSet(), false);
      case 'S': return take(spaceSet(), true);
      case 'w':
      case 'W': {
        CharSet s = wordSet();
        if (isUnicode_ && (flags_ & kIgnoreCase)) {
          s.add(0x17F);
          s.add(0x212A);
        }
        return take(s, c == 'W');
      }
      case 'p':
      case 'P': {
        if (!isUnicode_) return false;
        ++at_;
        std::string name, value;
        bool hasValue = false;
        if (!eat('{')) {
          fail("invalid property name");
          return true;
        }
        while (!end() && peek() != '}') {
          const char16_t x = p_[at_++];
          if (x == '=' && !hasValue) {
            hasValue = true;
          } else if (x < 128) {
            (hasValue ? value : name) += static_cast<char>(x);
          } else {
            name += '?';
          }
        }
        CharSet s;
        if (!eat('}') || !propertySet(name, value, hasValue, isSets_, s) || (c == 'P' && !s.strings.empty())) {
          fail("invalid property name");
          return true;
        }
        s.normalise();
        s = fold(s);
        out = c == 'P' ? invert(s) : s;
        return true;
      }
      default: return false;
    }
  }

  // With the v flag, sets are folded before anything is done with them.
  CharSet fold(const CharSet& s) const {
    if (!isSets_ || !(flags_ & kIgnoreCase)) return s;
    CharSet moved, sources;
    for (const auto& [from, to] : foldings(true)) {
      if (!s.contains(from)) continue;
      moved.add(to);
      sources.add(from);
    }
    sources.normalise();
    CharSet out = s.minus(sources);
    out.add(moved);
    out.normalise();
    out.strings.clear();
    for (std::u32string t : s.strings) {
      for (char32_t& c : t) c = foldUnicode(c);
      out.strings.insert(t);
    }
    return out;
  }
  CharSet invert(const CharSet& s) const {
    CharSet out = s.complement();
    if (isSets_ && (flags_ & kIgnoreCase)) {
      CharSet sources;
      for (const auto& [from, to] : foldings(true)) sources.add(from);
      sources.normalise();
      out = out.minus(sources);
    }
    return out;
  }

  // The character that an escape stands for, also within classes.
  char32_t characterEscape(bool isInClass) {
    if (end()) {
      fail("\\ at the end");
      return 0;
    }
    const size_t before = at_;
    const char32_t c = next();
    switch (c) {
      case 't': return '\t';
      case 'n': return '\n';
      case 'v': return '\v';
      case 'f': return '\f';
      case 'r': return '\r';
      case 'c': {
        const char16_t l = peek();
        if ((l | 32) >= 'a' && (l | 32) <= 'z') {
          ++at_;
          return l & 31;
        }
        if (!isUnicode_ && isInClass && ((l >= '0' && l <= '9') || l == '_')) {
          ++at_;
          return l & 31;
        }
        if (isUnicode_) fail("invalid escape");
        at_ = before;
        return '\\';
      }
      case 'x': {
        const int h = digitValue(peek()), l = digitValue(peek(1));
        if (h < 16 && l < 16) {
          at_ += 2;
          return static_cast<char32_t>(h * 16 + l);
        }
        if (isUnicode_) fail("invalid escape");
        return c;
      }
      case 'u': {
        char32_t out = 0;
        if (unicodeEscape(out, isUnicode_)) return out;
        if (isUnicode_) fail("invalid Unicode escape");
        return c;
      }
      default: break;
    }
    if (c >= '0' && c <= '9') {
      if (c == '0' && !(peek() >= '0' && peek() <= '9')) return 0;
      if (isUnicode_) {
        fail("invalid escape");
        return 0;
      }
      if (c >= '8') return c;
      char32_t v = c - '0';
      for (int i = 0; i < (c <= '3' ? 2 : 1) && peek() >= '0' && peek() <= '7'; ++i) v = v * 8 + (p_[at_++] - u'0');
      return v;
    }
    if (isUnicode_) {
      const bool isSyntax = c < 128 && std::string_view("^$\\.*+?()[]{}|/").find(static_cast<char>(c)) != std::string_view::npos;
      if (!isSyntax && !(isInClass && c == '-')) fail("invalid escape");
    } else if (c == 'k' && hasNames_) {
      fail("invalid escape");
    }
    return c;
  }

  TermPtr escape() {
    if (end()) {
      fail("\\ at the end");
      return nullptr;
    }
    CharSet set;
    if (classEscape(set)) return setTerm(std::move(set));
    const char16_t c = peek();
    if (c >= '1' && c <= '9') {
      const size_t before = at_;
      uint32_t v = 0;
      while (!end() && peek() >= '0' && peek() <= '9') v = std::min(v * 10 + (p_[at_++] - u'0'), 100000000u);
      if (isUnicode_ || v <= total_) {
        largestReference_ = std::max(largestReference_, v);
        auto t = make(Term::Reference);
        t->index = v;
        return t;
      }
      at_ = before;
    }
    if (c == 'k' && (isUnicode_ || hasNames_)) {
      ++at_;
      auto t = make(Term::Named);
      if (!eat('<')) {
        fail("invalid reference to a group");
        return nullptr;
      }
      if (!groupName(t->name)) return nullptr;
      namedReferences_.emplace_back(t.get(), t->name);
      return t;
    }
    auto t = make(Term::Char);
    t->c = characterEscape(false);
    return t;
  }

  TermPtr setTerm(CharSet set) {
    auto t = make(Term::Set);
    set.normalise();
    if (set.strings.empty()) {
      t->set = std::move(set);
      return t;
    }
    // The longest strings first, then the single characters, then nothing.
    auto choice = make(Term::Choice);
    std::vector<std::u32string> strings(set.strings.begin(), set.strings.end());
    std::stable_sort(strings.begin(), strings.end(), [](const auto& a, const auto& b) { return a.size() > b.size(); });
    set.strings.clear();
    t->set = std::move(set);
    t->flags = flags_;
    for (const auto& s : strings) {
      if (s.empty() && t) choice->parts.push_back(std::move(t));
      auto sequence = make(Term::Sequence);
      for (const char32_t c : s) {
        auto one = make(Term::Char);
        one->c = c;
        one->flags = flags_;
        sequence->parts.push_back(std::move(one));
      }
      choice->parts.push_back(std::move(sequence));
    }
    if (t) choice->parts.push_back(std::move(t));
    auto group = make(Term::Group);
    group->parts.push_back(std::move(choice));
    return group;
  }

  TermPtr characterClass() {
    const bool isNegative = eat('^');
    CharSet set = isSets_ ? setExpression() : classRanges();
    if (!ok()) return nullptr;
    if (isNegative) {
      if (!set.strings.empty()) {
        fail("a negated class cannot contain strings");
        return nullptr;
      }
      // With i, whether something is not in the set is only known for folded
      // characters, so that part waits until the match.
      if (isSets_) return setTerm(invert(set));
      auto t = setTerm(std::move(set));
      t->isNegative = true;
      return t;
    }
    return setTerm(std::move(set));
  }

  CharSet classRanges() {
    CharSet out;
    const auto atom = [&](char32_t& c, bool& isSet) {
      isSet = false;
      if (peek() != '\\') {
        c = next();
        return;
      }
      ++at_;
      CharSet s;
      if (!end() && classEscape(s)) {
        out.add(s);
        isSet = true;
        return;
      }
      if (peek() == 'b') {
        ++at_;
        c = '\b';
        return;
      }
      c = characterEscape(true);
    };
    while (!end() && peek() != ']') {
      char32_t from = 0, to = 0;
      bool isSetA = false, isSetB = false;
      atom(from, isSetA);
      if (peek() != '-' || at_ + 1 >= p_.size || p_[at_ + 1] == ']') {
        if (!isSetA) out.add(from);
        continue;
      }
      ++at_;
      atom(to, isSetB);
      if (isSetA || isSetB) {
        if (isUnicode_) fail("invalid range in a class");
        if (!isSetA) out.add(from);
        if (!isSetB) out.add(to);
        out.add('-');
        continue;
      }
      if (from > to) fail("the range is out of order");
      out.add(from, to);
    }
    if (!eat(']')) fail("unterminated class");
    out.normalise();
    return out;
  }

  // ---- Classes with the v flag ----

  char32_t setCharacter() {
    if (end()) {
      fail("unterminated class");
      return 0;
    }
    if (peek() == '\\') {
      ++at_;
      if (peek() == 'b') {
        ++at_;
        return '\b';
      }
      if (peek() < 128 && peek() != 0 && std::string_view("&-!#%,:;<=>@`~").find(static_cast<char>(peek())) != std::string_view::npos) {
        return p_[at_++];
      }
      return characterEscape(true);
    }
    const char16_t c = peek();
    if (c < 128 && c != 0) {
      if (std::string_view("()[]{}/-|").find(static_cast<char>(c)) != std::string_view::npos) {
        fail("invalid character in a class");
        return 0;
      }
      if (peek(1) == c && std::string_view("&!#$%*+,.:;<=>?@^`~").find(static_cast<char>(c)) != std::string_view::npos) {
        fail("invalid double punctuation in a class");
        return 0;
      }
    }
    return next();
  }

  // One operand; `c` is set if it is a single character, which can start a range.
  CharSet setOperand(bool& isCharacter, char32_t& c) {
    isCharacter = false;
    CharSet out;
    if (eat('[')) {
      if (++depth_ > 1000) fail("it is nested too deeply");
      const bool isNegative = eat('^');
      out = setExpression();
      if (isNegative) {
        if (!out.strings.empty()) fail("a negated class cannot contain strings");
        out = invert(out);
      }
      --depth_;
      return out;
    }
    if (peek() == '\\' && peek(1) == 'q' && peek(2) == '{') {
      at_ += 3;
      std::u32string s;
      const auto finish = [&] {
        for (char32_t& x : s) {
          if (flags_ & kIgnoreCase) x = foldUnicode(x);
        }
        if (s.size() == 1) {
          out.add(s[0]);
        } else {
          out.strings.insert(s);
        }
        s.clear();
      };
      while (!end() && peek() != '}') {
        if (eat('|')) {
          finish();
        } else {
          s += setCharacter();
        }
      }
      finish();
      if (!eat('}')) fail("unterminated string in a class");
      out.normalise();
      return out;
    }
    if (peek() == '\\') {
      ++at_;
      if (!end() && classEscape(out)) return out;
      --at_;
    }
    c = setCharacter();
    isCharacter = true;
    out.add(c);
    return fold(out);
  }

  CharSet setExpression() {
    CharSet out;
    bool isFirst = true;
    while (!end() && peek() != ']') {
      bool isCharacter = false;
      char32_t c = 0;
      CharSet operand = setOperand(isCharacter, c);
      if (!ok()) return out;
      const bool isAnd = peek() == '&' && peek(1) == '&', isMinus = peek() == '-' && peek(1) == '-';
      if (isAnd || isMinus) {
        if (!isFirst) fail("operators cannot be mixed in a class");
        out = std::move(operand);
        while (!end() && peek() != ']') {
          if (!eat(isAnd ? "&&" : "--")) {
            fail("operators cannot be mixed in a class");
            return out;
          }
          if (isAnd && peek() == '&') fail("invalid character in a class");
          operand = setOperand(isCharacter, c);
          out.normalise();
          operand.normalise();
          out = isAnd ? out.intersect(operand) : out.minus(operand);
        }
        break;
      }
      if (isCharacter && peek() == '-') {
        ++at_;
        const char32_t to = setCharacter();
        if (ok() && c > to) fail("the range is out of order");
        operand = {};
        operand.add(c, to);
        operand = fold(operand);
      }
      out.add(operand);
      isFirst = false;
    }
    if (!eat(']')) fail("unterminated class");
    out.normalise();
    return out;
  }

  // ---- Instructions ----

  uint32_t emit(Instruction i) {
    if (out_.code.size() > (1u << 22)) return 0;
    out_.code.push_back(i);
    return static_cast<uint32_t>(out_.code.size() - 1);
  }
  uint32_t here() const { return static_cast<uint32_t>(out_.code.size()); }

  // For what matches exactly one character.
  bool single(const Term& t, Instruction& i) {
    i.ignoreCase = t.flags & kIgnoreCase;
    if (t.kind == Term::Char) {
      i.op = Op::Char;
      i.a = !i.ignoreCase ? t.c : isUnicode_ ? foldUnicode(t.c) : foldSimple(t.c);
      if (i.ignoreCase && i.a == t.c && t.c < 128 && !((t.c | 32) >= 'a' && (t.c | 32) <= 'z')) i.ignoreCase = false;
      return true;
    }
    if (t.kind == Term::Any) {
      i.op = t.flags & kDotAll ? Op::Any : Op::AnyButLineEnd;
      return true;
    }
    if (t.kind != Term::Set) return false;
    i.op = Op::Set;
    CharSet s = t.set;
    if (i.ignoreCase) {
      CharSet more;
      for (const auto& [from, to] : foldings(isUnicode_)) {
        if (s.contains(from)) more.add(to);
      }
      s.add(more);
      s.normalise();
    }
    i.a = static_cast<uint32_t>(out_.sets.size());
    i.b = t.isNegative;
    out_.sets.push_back(std::move(s));
    return true;
  }

  void generate(const Term& t, bool isBack) {
    if (out_.code.size() > (1u << 22)) return;
    Instruction one{Op::Fail, isBack};
    switch (t.kind) {
      case Term::Empty: return;
      case Term::Char:
      case Term::Any:
      case Term::Set:
        single(t, one);
        emit(one);
        return;
      case Term::Group:
      case Term::Sequence:
        if (isBack) {
          for (size_t i = t.parts.size(); i-- > 0;) generate(*t.parts[i], isBack);
        } else {
          for (const auto& p : t.parts) generate(*p, isBack);
        }
        return;
      case Term::Choice: {
        std::vector<uint32_t> jumps;
        for (size_t i = 0; i < t.parts.size(); ++i) {
          const bool isLast = i + 1 == t.parts.size();
          const uint32_t split = isLast ? 0 : emit({Op::Split});
          generate(*t.parts[i], isBack);
          if (isLast) break;
          jumps.push_back(emit({Op::Jump}));
          out_.code[split].a = here();
        }
        for (const uint32_t j : jumps) out_.code[j].a = here();
        return;
      }
      case Term::Capture:
        emit({Op::Save, isBack, false, true, t.index * 2 + (isBack ? 1 : 0)});
        generate(*t.parts[0], isBack);
        emit({Op::Save, isBack, false, true, t.index * 2 + (isBack ? 0 : 1)});
        return;
      case Term::Look: {
        const uint32_t r = out_.registers;
        out_.registers += t.isNegative ? 1 : 2;
        const uint32_t start = emit({t.isNegative ? Op::NotLookStart : Op::LookStart, false, false, true, r});
        generate(*t.parts[0], t.isBehind);
        emit({t.isNegative ? Op::NotLookEnd : Op::LookEnd, false, false, true, r});
        out_.code[start].b = here();
        return;
      }
      case Term::Assertion:
        one.op = t.op;
        one.ignoreCase = t.flags & kIgnoreCase;
        emit(one);
        return;
      case Term::Reference:
      case Term::Named: {
        one.op = Op::BackReference;
        one.ignoreCase = t.flags & kIgnoreCase;
        one.a = static_cast<uint32_t>(out_.references.size());
        std::vector<uint32_t> groups;
        if (t.kind == Term::Reference) {
          groups.push_back(t.index);
        } else {
          for (const Group& g : names_) {
            if (g.name == t.name) groups.push_back(g.index);
          }
        }
        out_.references.push_back(std::move(groups));
        emit(one);
        return;
      }
      case Term::Loop: {
        if (t.max == 0) return;
        const Term& body = *t.parts[0];
        if (single(body, one)) {
          emit({Op::Repeat, isBack, false, t.isGreedy, 0, 0, t.min, t.max});
          emit(one);
          return;
        }
        const uint32_t r = out_.registers;
        out_.registers += 2;
        emit({Op::LoopStart, false, false, true, r});
        const uint32_t check = emit({Op::LoopCheck, false, false, t.isGreedy, r, 0, t.min, t.max});
        if (t.lastGroup > t.firstGroup) emit({Op::ClearSaves, false, false, true, t.firstGroup, t.lastGroup});
        generate(body, isBack);
        emit({Op::LoopNext, false, false, true, r, check, t.min});
        out_.code[check].b = here();
        return;
      }
    }
  }

  const Chars p_;
  uint8_t flags_;
  Compiled& out_;
  bool isUnicode_ = false, isSets_ = false, hasNames_ = false;
  size_t at_ = 0;
  int depth_ = 0;
  uint32_t groups_ = 1, total_ = 0, largestReference_ = 0;
  std::vector<Group> names_;
  std::set<std::u16string> active_;
  std::vector<std::pair<Term*, std::u16string>> namedReferences_;
  std::string problem_;
};

// ---- Matching ----

template <typename Unit>
class Matcher {
 public:
  Matcher(const Compiled& c, const Unit* input, size_t size, std::vector<int32_t>& captures, const std::function<bool()>& goOn)
      : c_(c), in_(input), size_(static_cast<int32_t>(size)), captures_(captures), goOn_(goOn),
        registers_(c.registers), isUnicode_(c.isUnicode() && sizeof(Unit) == 2) {}

  Result at(int32_t start) {
    std::fill(captures_.begin(), captures_.end(), -1);
    stack_.clear();
    return run(start);
  }

 private:
  enum class Kind : uint8_t { Choice, Capture, Register, Greedy, Lazy, Dead };
  struct Entry {
    Kind kind;
    uint32_t index;  // or where to go on
    int32_t value;   // or the position
    int32_t limit;   // of a repetition: the position it cannot go below, or the count left
  };
  static constexpr size_t kMaxStack = size_t{4} << 20;

  // Reads one character in either direction. Returns false at the end.
  bool read(int32_t& pos, bool isBack, char32_t& c) const {
    if (isBack) {
      if (pos <= 0) return false;
      c = in_[--pos];
      if (isUnicode_ && (c & 0xFC00) == 0xDC00 && pos > 0 && (char32_t{in_[pos - 1]} & 0xFC00) == 0xD800) {
        c = 0x10000 + ((char32_t{in_[--pos]} & 0x3FF) << 10) + (c & 0x3FF);
      }
      return true;
    }
    if (pos >= size_) return false;
    c = in_[pos++];
    if (isUnicode_ && (c & 0xFC00) == 0xD800 && pos < size_ && (char32_t{in_[pos]} & 0xFC00) == 0xDC00) {
      c = 0x10000 + ((c & 0x3FF) << 10) + (char32_t{in_[pos++]} & 0x3FF);
    }
    return true;
  }
  char32_t fold(char32_t c) const { return c_.isUnicode() ? foldUnicode(c) : foldSimple(c); }
  bool one(const Instruction& i, int32_t& pos) const {
    char32_t c = 0;
    if (!read(pos, i.isBack, c)) return false;
    switch (i.op) {
      case Op::Char: return c == i.a || (i.ignoreCase && fold(c) == i.a);
      case Op::Any: return true;
      case Op::AnyButLineEnd: return !isLineEnd(c);
      default: return c_.sets[i.a].contains(i.ignoreCase ? fold(c) : c) != (i.b != 0);
    }
  }
  bool isWord(int32_t pos, bool ignoreCase) const {
    if (pos < 0 || pos >= size_) return false;
    const char32_t c = in_[pos];
    return (c < 128 && ((c | 32) - 'a' < 26 || c - '0' < 10 || c == '_')) ||
           (ignoreCase && c_.isUnicode() && (c == 0x17F || c == 0x212A));
  }
  void save(uint32_t index, int32_t value) {
    stack_.push_back({Kind::Capture, index, captures_[index], 0});
    captures_[index] = value;
  }
  void setRegister(uint32_t index, int32_t value) {
    stack_.push_back({Kind::Register, index, registers_[index], 0});
    registers_[index] = value;
  }
  bool backReference(const Instruction& i, int32_t& pos) const {
    int32_t from = -1, to = -1;
    for (const uint32_t g : c_.references[i.a]) {
      if (g * 2 + 1 < captures_.size() && captures_[g * 2] >= 0 && captures_[g * 2 + 1] >= 0) {
        from = captures_[g * 2];
        to = captures_[g * 2 + 1];
      }
    }
    if (from < 0) return true;
    int32_t p = i.isBack ? to : from;
    while (p != (i.isBack ? from : to)) {
      char32_t a = 0, b = 0;
      if (!read(p, i.isBack, a) || !read(pos, i.isBack, b)) return false;
      if (a != b && !(i.ignoreCase && fold(a) == fold(b))) return false;
    }
    return true;
  }

  Result run(int32_t pos) {
    uint32_t pc = 0;
    for (;;) {
      if ((++steps_ & 0xFFFF) == 0 && !goOn_()) return Result::Interrupted;
      if (stack_.size() > kMaxStack) return Result::OutOfMemory;
      const Instruction& i = c_.code[pc];
      bool ok = true;
      switch (i.op) {
        case Op::Char:
        case Op::Any:
        case Op::AnyButLineEnd:
        case Op::Set:
          ok = one(i, pos);
          ++pc;
          break;
        case Op::Split:
          stack_.push_back({Kind::Choice, i.a, pos, 0});
          ++pc;
          break;
        case Op::SplitLazy: break;
        case Op::Jump: pc = i.a; break;
        case Op::Save:
          save(i.a, pos);
          ++pc;
          break;
        case Op::ClearSaves:
          for (uint32_t k = i.a * 2; k < i.b * 2; ++k) {
            if (captures_[k] != -1) save(k, -1);
          }
          ++pc;
          break;
        case Op::Start: ok = pos == 0; ++pc; break;
        case Op::End: ok = pos == size_; ++pc; break;
        case Op::StartLine: ok = pos == 0 || isLineEnd(in_[pos - 1]); ++pc; break;
        case Op::EndLine: ok = pos == size_ || isLineEnd(in_[pos]); ++pc; break;
        case Op::Word: ok = isWord(pos - 1, i.ignoreCase) != isWord(pos, i.ignoreCase); ++pc; break;
        case Op::NotWord: ok = isWord(pos - 1, i.ignoreCase) == isWord(pos, i.ignoreCase); ++pc; break;
        case Op::BackReference: ok = backReference(i, pos); ++pc; break;
        case Op::LookStart:
          setRegister(i.a + 1, pos);
          setRegister(i.a, static_cast<int32_t>(stack_.size()) + 1);
          ++pc;
          break;
        case Op::LookEnd: {
          // Nothing within is tried again, but captures can still be undone.
          for (auto k = static_cast<size_t>(registers_[i.a]); k < stack_.size(); ++k) {
            if (stack_[k].kind == Kind::Choice || stack_[k].kind == Kind::Greedy || stack_[k].kind == Kind::Lazy) stack_[k].kind = Kind::Dead;
          }
          pos = registers_[i.a + 1];
          ++pc;
          break;
        }
        case Op::NotLookStart:
          setRegister(i.a, static_cast<int32_t>(stack_.size()) + 1);
          stack_.push_back({Kind::Choice, i.b, pos, 0});
          ++pc;
          break;
        case Op::NotLookEnd: {
          const auto height = static_cast<size_t>(registers_[i.a]);
          while (stack_.size() > height + 1) undo();
          // The choice itself.
          stack_.pop_back();
          ok = false;
          break;
        }
        case Op::LoopStart:
          setRegister(i.a, 0);
          setRegister(i.a + 1, -1);
          ++pc;
          break;
        case Op::LoopCheck: {
          const auto count = static_cast<uint32_t>(registers_[i.a]);
          if (count >= i.min) {
            if (count >= i.max) {
              pc = i.b;
              break;
            }
            if (!i.isGreedy) {
              // Goes in later, which has to be known by then.
              stack_.push_back({Kind::Lazy, pc, pos, 0});
              pc = i.b;
              break;
            }
            stack_.push_back({Kind::Choice, i.b, pos, 0});
          }
          setRegister(i.a + 1, pos);
          ++pc;
          break;
        }
        case Op::LoopNext: {
          const int32_t count = registers_[i.a];
          if (pos == registers_[i.a + 1] && static_cast<uint32_t>(count) >= i.min) {
            ok = false;
            break;
          }
          setRegister(i.a, count == INT32_MAX ? count : count + 1);
          pc = i.b;
          break;
        }
        case Op::Repeat: {
          const Instruction& what = c_.code[pc + 1];
          uint32_t count = 0;
          int32_t p = pos;
          while (count < i.min && one(what, p)) {
            pos = p;
            ++count;
          }
          if (count < i.min) {
            ok = false;
            break;
          }
          if (!i.isGreedy) {
            if (i.max > count) stack_.push_back({Kind::Lazy, pc, pos, static_cast<int32_t>(std::min<uint32_t>(i.max - count, INT32_MAX))});
            pc += 2;
            break;
          }
          const int32_t least = pos;
          while (count < i.max && one(what, p)) {
            pos = p;
            ++count;
          }
          steps_ += static_cast<uint32_t>(pos > least ? pos - least : least - pos) / 16;
          if (pos != least) stack_.push_back({Kind::Greedy, pc, pos, least});
          pc += 2;
          break;
        }
        case Op::Fail: ok = false; break;
        case Op::Match: return Result::Match;
      }
      if (ok) continue;
      // Back to the last choice.
      for (;;) {
        if (stack_.empty()) return Result::NoMatch;
        Entry& e = stack_.back();
        if (e.kind == Kind::Choice) {
          pc = e.index;
          pos = e.value;
          stack_.pop_back();
          break;
        }
        if (e.kind == Kind::Greedy) {
          // One less.
          char32_t c = 0;
          pos = e.value;
          read(pos, !c_.code[e.index].isBack, c);
          pc = e.index + 2;
          if (pos == e.limit) {
            stack_.pop_back();
          } else {
            e.value = pos;
          }
          break;
        }
        if (e.kind == Kind::Lazy) {
          const Entry was = e;
          stack_.pop_back();
          pos = was.value;
          pc = was.index;
          if (c_.code[pc].op == Op::LoopCheck) {
            setRegister(c_.code[pc].a + 1, pos);
            ++pc;
            break;
          }
          // One more.
          if (!one(c_.code[pc + 1], pos)) continue;
          if (was.limit > 1) stack_.push_back({Kind::Lazy, pc, pos, was.limit == INT32_MAX ? was.limit : was.limit - 1});
          pc += 2;
          break;
        }
        undo();
      }
    }
  }
  void undo() {
    const Entry& e = stack_.back();
    if (e.kind == Kind::Capture) captures_[e.index] = e.value;
    if (e.kind == Kind::Register) registers_[e.index] = e.value;
    stack_.pop_back();
  }

  const Compiled& c_;
  const Unit* const in_;
  const int32_t size_;
  std::vector<int32_t>& captures_;
  const std::function<bool()>& goOn_;
  std::vector<int32_t> registers_;
  std::vector<Entry> stack_;
  const bool isUnicode_;
  uint32_t steps_ = 0;
};

template <typename Unit>
Result search(const Compiled& c, const Unit* input, size_t size, size_t start, bool isSticky, std::vector<int32_t>& captures,
              const std::function<bool()>& goOn) {
  Matcher<Unit> m(c, input, size, captures, goOn);
  // Most patterns start with something that is quick to look for.
  const Instruction& first = c.code[1];
  const bool isLiteral = first.op == Op::Char && !first.ignoreCase && !first.isBack && first.a < 0x10000;
  const bool isSurrogate = isLiteral && first.a >= 0xD800 && first.a < 0xE000;
  const bool isSplit = c.isUnicode() && sizeof(Unit) == 2;
  for (size_t at = start; at <= size; ++at) {
    if (!isSticky && isLiteral && !isSurrogate) {
      while (at < size && char32_t{input[at]} != first.a) ++at;
      if (at == size) return Result::NoMatch;
    }
    const Result r = m.at(static_cast<int32_t>(at));
    if (r != Result::NoMatch || isSticky) return r;
    // Not into the middle of a pair.
    if (isSplit && at + 1 < size && (char32_t{input[at]} & 0xFC00) == 0xD800 && (char32_t{input[at + 1]} & 0xFC00) == 0xDC00) ++at;
  }
  return Result::NoMatch;
}

}  // namespace

bool parseFlags(Chars text, uint8_t& out) {
  out = 0;
  for (uint32_t i = 0; i < text.size; ++i) {
    uint8_t f = 0;
    switch (text[i]) {
      case 'd': f = kHasIndices; break;
      case 'g': f = kGlobal; break;
      case 'i': f = kIgnoreCase; break;
      case 'm': f = kMultiline; break;
      case 's': f = kDotAll; break;
      case 'u': f = kUnicode; break;
      case 'v': f = kUnicodeSets; break;
      case 'y': f = kSticky; break;
      default: return false;
    }
    if (out & f) return false;
    out |= f;
  }
  return (out & (kUnicode | kUnicodeSets)) != (kUnicode | kUnicodeSets);
}

CompiledPtr compile(Chars pattern, uint8_t flags, std::string& problem) {
  CompiledPtr out(new Compiled);
  Parser parser(pattern, flags, *out);
  return parser.parse(problem) ? std::move(out) : nullptr;
}

bool check(Chars pattern, Chars flags, std::string& problem) {
  uint8_t parsed = 0;
  if (!parseFlags(flags, parsed)) {
    problem = "invalid flags";
    return false;
  }
  return compile(pattern, parsed, problem) != nullptr;
}

uint32_t groupCount(const Compiled& c) { return c.groups; }
const std::vector<Group>& groupNames(const Compiled& c) { return c.names; }

Result run(const Compiled& c, Chars input, size_t start, bool isSticky, std::vector<int32_t>& captures,
           const std::function<bool()>& goOn) {
  captures.assign(size_t{c.groups} * 2, -1);
  return input.isWide ? search(c, input.wide(), input.size, start, isSticky, captures, goOn)
                      : search(c, input.narrow(), input.size, start, isSticky, captures, goOn);
}

}  // namespace twb::js::regexp
