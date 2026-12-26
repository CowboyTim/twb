#include "html/encoding.h"

#include <unicode/ucnv.h>

#include <algorithm>
#include <array>
#include <iterator>
#include <utility>
#include <vector>

#include "base/log.h"
#include "base/strings.h"
#include "html/utf8.h"

namespace twb::html {
namespace {

using Bytes = std::span<const uint8_t>;

struct Encoding {
  std::string_view name;
  std::string_view labels;  // separated by spaces
};

// https://encoding.spec.whatwg.org/#names-and-labels
constexpr Encoding kEncodings[] = {
    {"UTF-8",
     "unicode-1-1-utf-8 unicode11utf8 unicode20utf8 utf-8 utf8 x-unicode20utf8"},
    {"IBM866",
     "866 cp866 csibm866 ibm866"},
    {"ISO-8859-2",
     "csisolatin2 iso-8859-2 iso-ir-101 iso8859-2 iso88592 iso_8859-2 iso_8859-2:1987 l2 "
     "latin2"},
    {"ISO-8859-3",
     "csisolatin3 iso-8859-3 iso-ir-109 iso8859-3 iso88593 iso_8859-3 iso_8859-3:1988 l3 "
     "latin3"},
    {"ISO-8859-4",
     "csisolatin4 iso-8859-4 iso-ir-110 iso8859-4 iso88594 iso_8859-4 iso_8859-4:1988 l4 "
     "latin4"},
    {"ISO-8859-5",
     "csisolatincyrillic cyrillic iso-8859-5 iso-ir-144 iso8859-5 iso88595 iso_8859-5 "
     "iso_8859-5:1988"},
    {"ISO-8859-6",
     "arabic asmo-708 csiso88596e csiso88596i csisolatinarabic ecma-114 iso-8859-6 "
     "iso-8859-6-e iso-8859-6-i iso-ir-127 iso8859-6 iso88596 iso_8859-6 iso_8859-6:1987"},
    {"ISO-8859-7",
     "csisolatingreek ecma-118 elot_928 greek greek8 iso-8859-7 iso-ir-126 iso8859-7 iso88597 "
     "iso_8859-7 iso_8859-7:1987 sun_eu_greek"},
    {"ISO-8859-8",
     "csiso88598e csisolatinhebrew hebrew iso-8859-8 iso-8859-8-e iso-ir-138 iso8859-8 "
     "iso88598 iso_8859-8 iso_8859-8:1988 visual"},
    {"ISO-8859-8-I",
     "csiso88598i iso-8859-8-i logical"},
    {"ISO-8859-10",
     "csisolatin6 iso-8859-10 iso-ir-157 iso8859-10 iso885910 l6 latin6"},
    {"ISO-8859-13",
     "iso-8859-13 iso8859-13 iso885913"},
    {"ISO-8859-14",
     "iso-8859-14 iso8859-14 iso885914"},
    {"ISO-8859-15",
     "csisolatin9 iso-8859-15 iso8859-15 iso885915 iso_8859-15 l9"},
    {"ISO-8859-16",
     "iso-8859-16"},
    {"KOI8-R",
     "cskoi8r koi koi8 koi8-r koi8_r"},
    {"KOI8-U",
     "koi8-ru koi8-u"},
    {"macintosh",
     "csmacintosh mac macintosh x-mac-roman"},
    {"windows-874",
     "dos-874 iso-8859-11 iso8859-11 iso885911 tis-620 windows-874"},
    {"windows-1250",
     "cp1250 windows-1250 x-cp1250"},
    {"windows-1251",
     "cp1251 windows-1251 x-cp1251"},
    {"windows-1252",
     "ansi_x3.4-1968 ascii cp1252 cp819 csisolatin1 ibm819 iso-8859-1 iso-ir-100 iso8859-1 "
     "iso88591 iso_8859-1 iso_8859-1:1987 l1 latin1 us-ascii windows-1252 x-cp1252"},
    {"windows-1253",
     "cp1253 windows-1253 x-cp1253"},
    {"windows-1254",
     "cp1254 csisolatin5 iso-8859-9 iso-ir-148 iso8859-9 iso88599 iso_8859-9 iso_8859-9:1989 "
     "l5 latin5 windows-1254 x-cp1254"},
    {"windows-1255",
     "cp1255 windows-1255 x-cp1255"},
    {"windows-1256",
     "cp1256 windows-1256 x-cp1256"},
    {"windows-1257",
     "cp1257 windows-1257 x-cp1257"},
    {"windows-1258",
     "cp1258 windows-1258 x-cp1258"},
    {"x-mac-cyrillic",
     "x-mac-cyrillic x-mac-ukrainian"},
    {"GBK",
     "chinese csgb2312 csiso58gb231280 gb2312 gb_2312 gb_2312-80 gbk iso-ir-58 x-gbk"},
    {"gb18030",
     "gb18030"},
    {"Big5",
     "big5 big5-hkscs cn-big5 csbig5 x-x-big5"},
    {"EUC-JP",
     "cseucpkdfmtjapanese euc-jp x-euc-jp"},
    {"ISO-2022-JP",
     "csiso2022jp iso-2022-jp"},
    {"Shift_JIS",
     "csshiftjis ms932 ms_kanji shift-jis shift_jis sjis windows-31j x-sjis"},
    {"EUC-KR",
     "cseuckr csksc56011987 euc-kr iso-ir-149 korean ks_c_5601-1987 ks_c_5601-1989 ksc5601 "
     "ksc_5601 windows-949"},
    {"replacement",
     "csiso2022kr hz-gb-2312 iso-2022-cn iso-2022-cn-ext iso-2022-kr replacement"},
    {"UTF-16BE",
     "unicodefffe utf-16be"},
    {"UTF-16LE",
     "csunicode iso-10646-ucs-2 ucs-2 unicode unicodefeff utf-16 utf-16le"},
    {"x-user-defined",
     "x-user-defined"},
};

constexpr bool isSpace(uint8_t c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r';
}

// ---- Decoders ----

class Decoder {
 public:
  virtual ~Decoder() = default;
  virtual void decode(Bytes in, std::string& out) = 0;
  // The input is complete.
  virtual void flush(std::string& out) = 0;
  bool hasFailed = false;  // for some of the bytes

 protected:
  void replace(std::string& out) {
    out += kReplacement;
    hasFailed = true;
  }
};

// Copies the ASCII at the start of `in`, and returns the rest.
Bytes copyAscii(Bytes in, std::string& out) {
  const auto end = std::find_if(in.begin(), in.end(), [](uint8_t c) { return c >= 0x80; });
  out.append(in.begin(), end);
  return in.subspan(static_cast<size_t>(end - in.begin()));
}

class Utf8Decoder final : public Decoder {
 public:
  void decode(Bytes in, std::string& out) override {
    while (!in.empty()) {
      if (needed_ == 0) {
        in = copyAscii(in, out);
        if (in.empty()) return;
        start(in[0], out);
        in = in.subspan(1);
      } else if (in[0] < lower_ || in[0] > upper_) {
        // One U+FFFD for the part that could have become valid. The byte that
        // broke it is then looked at again.
        needed_ = 0;
        replace(out);
      } else {
        lower_ = 0x80;
        upper_ = 0xBF;
        pending_[size_++] = static_cast<char>(in[0]);
        in = in.subspan(1);
        if (--needed_ == 0) out.append(pending_, size_);
      }
    }
  }
  void flush(std::string& out) override {
    if (needed_) replace(out);
    needed_ = 0;
  }

 private:
  void start(uint8_t c, std::string& out) {
    if (c < 0xC2 || c > 0xF4) {
      replace(out);
      return;
    }
    needed_ = c < 0xE0 ? 1 : c < 0xF0 ? 2 : 3;
    // Rules out overlong forms, surrogates and what is beyond U+10FFFF.
    lower_ = c == 0xE0 ? 0xA0 : c == 0xF0 ? 0x90 : 0x80;
    upper_ = c == 0xED ? 0x9F : c == 0xF4 ? 0x8F : 0xBF;
    pending_[0] = static_cast<char>(c);
    size_ = 1;
  }

  char pending_[4];
  size_t size_ = 0;
  int needed_ = 0;
  uint8_t lower_ = 0, upper_ = 0;
};

class Utf16Decoder final : public Decoder {
 public:
  explicit Utf16Decoder(bool bigEndian) : bigEndian_(bigEndian) {}
  void decode(Bytes in, std::string& out) override {
    for (const uint8_t c : in) {
      if (!half_) {
        half_ = c;
        continue;
      }
      const auto unit = static_cast<char16_t>(bigEndian_ ? *half_ << 8 | c : c << 8 | *half_);
      half_.reset();
      const bool low = unit >= 0xDC00 && unit < 0xE000;
      if (high_) {
        const char32_t high = std::exchange(high_, 0);
        if (low) {
          appendUtf8(out, 0x10000 + ((high - 0xD800) << 10) + (unit - 0xDC00u));
          continue;
        }
        replace(out);
      }
      if (unit >= 0xD800 && unit < 0xDC00) {
        high_ = unit;
      } else if (low) {
        replace(out);
      } else {
        appendUtf8(out, unit);
      }
    }
  }
  void flush(std::string& out) override {
    if (half_ || high_) replace(out);
    half_.reset();
    high_ = 0;
  }

 private:
  const bool bigEndian_;
  std::optional<uint8_t> half_;
  char16_t high_ = 0;
};

// For encodings that could hide markup from filters: decodes to nothing useful.
class ReplacementDecoder final : public Decoder {
 public:
  void decode(Bytes in, std::string& out) override {
    if (!in.empty() && !std::exchange(done_, true)) replace(out);
  }
  void flush(std::string&) override {}

 private:
  bool done_ = false;
};

// Bytes 0x80 to 0xFF.
using HighHalf = std::array<char16_t, 128>;

class SingleByteDecoder final : public Decoder {
 public:
  explicit SingleByteDecoder(const HighHalf& table) : table_(table) {}
  void decode(Bytes in, std::string& out) override {
    while (!(in = copyAscii(in, out)).empty()) {
      const char16_t unit = table_[in[0] - 0x80u];
      if (unit == 0xFFFD) hasFailed = true;
      appendUtf8(out, unit);
      in = in.subspan(1);
    }
  }
  void flush(std::string&) override {}

 private:
  const HighHalf table_;
};

// An ICU converter, used only as a table: the way it handles errors differs from
// what the web needs.
class Converter {
 public:
  explicit Converter(const char* name) {
    UErrorCode error = U_ZERO_ERROR;
    converter_ = ucnv_open(name, &error);
    ucnv_setToUCallBack(converter_, UCNV_TO_U_CALLBACK_STOP, nullptr, nullptr, nullptr, &error);
    TWB_CHECK(U_SUCCESS(error)) << name << ": " << u_errorName(error);
  }
  ~Converter() { ucnv_close(converter_); }
  Converter(const Converter&) = delete;
  Converter& operator=(const Converter&) = delete;

  // Converts one character to UTF-16. Empty if there is none.
  std::u16string_view lookUp(Bytes character) {
    UErrorCode error = U_ZERO_ERROR;
    ucnv_reset(converter_);
    const int32_t length =
        ucnv_toUChars(converter_, units_, static_cast<int32_t>(std::size(units_)),
                      reinterpret_cast<const char*>(character.data()),
                      static_cast<int32_t>(character.size()), &error);
    if (U_FAILURE(error) || length <= 0) return {};
    return {units_, static_cast<size_t>(length)};
  }

 private:
  UConverter* converter_ = nullptr;
  UChar units_[16];
};

constexpr HighHalf latin1() {
  HighHalf table{};
  for (size_t i = 0; i < table.size(); ++i) table[i] = static_cast<char16_t>(0x80 + i);
  return table;
}

HighHalf windows1252() {
  constexpr char16_t kC1[] = {0x20AC, 0x81,   0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
                              0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x8D,   0x017D, 0x8F,
                              0x90,   0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
                              0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x9D,   0x017E, 0x0178};
  HighHalf table = latin1();
  std::copy(std::begin(kC1), std::end(kC1), table.begin());
  return table;
}

HighHalf userDefined() {
  HighHalf table{};
  for (size_t i = 0; i < table.size(); ++i) table[i] = static_cast<char16_t>(0xF780 + i);
  return table;
}

// ICU does not have this one.
HighHalf iso8859_16() {
  constexpr std::pair<uint8_t, char16_t> kDifferences[] = {
      {0xA1, 0x0104}, {0xA2, 0x0105}, {0xA3, 0x0141}, {0xA4, 0x20AC}, {0xA5, 0x201E},
      {0xA6, 0x0160}, {0xA8, 0x0161}, {0xAA, 0x0218}, {0xAC, 0x0179}, {0xAE, 0x017A},
      {0xAF, 0x017B}, {0xB2, 0x010C}, {0xB3, 0x0142}, {0xB4, 0x017D}, {0xB5, 0x201D},
      {0xB8, 0x017E}, {0xB9, 0x010D}, {0xBA, 0x0219}, {0xBC, 0x0152}, {0xBD, 0x0153},
      {0xBE, 0x0178}, {0xBF, 0x017C}, {0xC3, 0x0102}, {0xC5, 0x0106}, {0xD0, 0x0110},
      {0xD1, 0x0143}, {0xD5, 0x0150}, {0xD7, 0x015A}, {0xD8, 0x0170}, {0xDD, 0x0118},
      {0xDE, 0x021A}, {0xE3, 0x0103}, {0xE5, 0x0107}, {0xF0, 0x0111}, {0xF1, 0x0144},
      {0xF5, 0x0151}, {0xF7, 0x015B}, {0xF8, 0x0171}, {0xFD, 0x0119}, {0xFE, 0x021B}};
  HighHalf table = latin1();
  for (const auto& [byte, unit] : kDifferences) table[byte - 0x80u] = unit;
  return table;
}

HighHalf tableFromIcu(std::string_view name) {
  const std::string icuName(name == "windows-874"      ? "windows-874-2000"
                            : name == "x-mac-cyrillic" ? "macos-7_3-10.2"
                            : name == "macintosh"      ? "macos-0_2-10.2"
                            : name == "ISO-8859-8-I"   ? "ISO-8859-8"  // differs in text direction
                                                       : name);
  Converter converter(icuName.c_str());
  HighHalf table;
  for (size_t i = 0; i < table.size(); ++i) {
    const auto byte = static_cast<uint8_t>(0x80 + i);
    const std::u16string_view units = converter.lookUp({&byte, 1});
    table[i] = units.empty() ? 0xFFFD : units[0];
  }
  // Where ICU differs from the Encoding Standard.
  if (name == "KOI8-U") {
    table[0x2E] = 0x045E;
    table[0x3E] = 0x040E;
  } else if (name == "windows-1253") {
    table[0x2A] = 0xFFFD;
  } else if (name == "windows-1255") {
    table[0x4A] = 0x05BA;
  } else if (name == "windows-874") {
    for (char16_t& unit : table) {
      if (unit >= 0xE000 && unit < 0xF900) unit = 0xFFFD;
    }
  }
  return table;
}

// Characters of the Encoding Standard's Big5 that ICU lacks, or maps to the
// private use area.
constexpr std::pair<uint16_t, char16_t> kBig5Extra[] = {
    {0x87A4, 0x9F97}, {0x87AC, 0x9F96}, {0x8840, 0x31C0}, {0x8841, 0x31C1}, {0x8842, 0x31C2},
    {0x8843, 0x31C3}, {0x8844, 0x31C4}, {0x8846, 0x31C5}, {0x8849, 0x31C6}, {0x884A, 0x31C7},
    {0x884D, 0x31C8}, {0x884F, 0x31C9}, {0x8850, 0x31CA}, {0x8851, 0x31CB}, {0x8852, 0x31CC},
    {0x8854, 0x31CD}, {0x8855, 0x31CE}, {0x88A9, 0x23DA}, {0x88AA, 0x23DB}, {0x8C43, 0x9FA6},
    {0x8C6D, 0x9FA7}, {0x8C74, 0x9FA8}, {0x8CB7, 0x9FA9}, {0x8CB9, 0x9FAA}, {0x8CBB, 0x9FAB},
    {0x8CC0, 0x9FAC}, {0x8CD7, 0x9FAD}, {0x8CD8, 0x9FAE}, {0x8CDA, 0x9FAF}, {0x8CED, 0x9FB2},
    {0x8D48, 0x9FB3}, {0x8E69, 0x7BB8}, {0x8E6F, 0x7C06}, {0x8E7E, 0x7CCE}, {0x8EAB, 0x7DD2},
    {0x8EB4, 0x7E1D}, {0x8ECD, 0x8005}, {0x8ED0, 0x8028}, {0x8F57, 0x83C1}, {0x8F69, 0x84A8},
    {0x8F6E, 0x840F}, {0x8FCB, 0x89A6}, {0x8FCC, 0x89A9}, {0x8FFE, 0x8D77}, {0x906D, 0x90FD},
    {0x907A, 0x92B9}, {0x90DC, 0x975C}, {0x90F1, 0x97FF}, {0x91BF, 0x9F16}, {0x9244, 0x8503},
    {0x92AF, 0x5159}, {0x92B0, 0x515B}, {0x92B1, 0x515D}, {0x92B2, 0x515E}, {0x92C8, 0x936E},
    {0x92D1, 0x7479}, {0x9447, 0x6D67}, {0x94CA, 0x799B}, {0x95D9, 0x9097}, {0x9644, 0x975D},
    {0x96ED, 0x701E}, {0x96FC, 0x5B28}, {0x9B76, 0x7201}, {0x9B78, 0x77D7}, {0x9B7B, 0x7E87},
    {0x9BC6, 0x99D6}, {0x9BDE, 0x91D4}, {0x9BEC, 0x60DE}, {0x9BF6, 0x6FB6}, {0x9C42, 0x8F36},
    {0x9C53, 0x4FBB}, {0x9C62, 0x71DF}, {0x9C68, 0x9104}, {0x9C6B, 0x9DF0}, {0x9C77, 0x83CF},
    {0x9CBC, 0x5C10}, {0x9CBD, 0x79E3}, {0x9CD0, 0x5A67}, {0x9D57, 0x8F0B}, {0x9D5A, 0x7B51},
    {0x9DC4, 0x62D0}, {0x9EA9, 0x6062}, {0x9EEF, 0x75F9}, {0x9EFD, 0x6C4A}, {0x9F60, 0x9B2E},
    {0x9F66, 0x9F17}, {0x9FCB, 0x50ED}, {0x9FD8, 0x5F0C}, {0xA063, 0x880F}, {0xA077, 0x62CE},
    {0xA0D5, 0x7468}, {0xA0DF, 0x7162}, {0xA0E4, 0x7250}, {0xA3C0, 0x2400}, {0xA3C1, 0x2401},
    {0xA3C2, 0x2402}, {0xA3C3, 0x2403}, {0xA3C4, 0x2404}, {0xA3C5, 0x2405}, {0xA3C6, 0x2406},
    {0xA3C7, 0x2407}, {0xA3C8, 0x2408}, {0xA3C9, 0x2409}, {0xA3CA, 0x240A}, {0xA3CB, 0x240B},
    {0xA3CC, 0x240C}, {0xA3CD, 0x240D}, {0xA3CE, 0x240E}, {0xA3CF, 0x240F}, {0xA3D0, 0x2410},
    {0xA3D1, 0x2411}, {0xA3D2, 0x2412}, {0xA3D3, 0x2413}, {0xA3D4, 0x2414}, {0xA3D5, 0x2415},
    {0xA3D6, 0x2416}, {0xA3D7, 0x2417}, {0xA3D8, 0x2418}, {0xA3D9, 0x2419}, {0xA3DA, 0x241A},
    {0xA3DB, 0x241B}, {0xA3DC, 0x241C}, {0xA3DD, 0x241D}, {0xA3DE, 0x241E}, {0xA3DF, 0x241F},
    {0xA3E0, 0x2421}, {0xC6CF, 0x5EF4}, {0xC6D3, 0x65E0}, {0xC6D5, 0x7676}, {0xC6D7, 0x96B6},
    {0xC6DE, 0x3003}, {0xC6DF, 0x4EDD}, {0xC879, 0x31CF}, {0xC8A1, 0x9FB0}, {0xC8A3, 0x9FB1},
    {0xFA5F, 0x5029}, {0xFA66, 0x507D}, {0xFABD, 0x5305}, {0xFAC5, 0x5344}, {0xFAD5, 0x537F},
    {0xFB48, 0x5605}, {0xFBB8, 0x5A77}, {0xFBF3, 0x5E75}, {0xFBF9, 0x5ED0}, {0xFC4F, 0x5F58},
    {0xFC6C, 0x60A4}, {0xFCB9, 0x6490}, {0xFCE2, 0x6674}, {0xFCF1, 0x675E}, {0xFDB7, 0x6C9C},
    {0xFDB8, 0x6E1D}, {0xFDBB, 0x6E2F}, {0xFDF1, 0x716E}, {0xFE52, 0x732A}, {0xFE6F, 0x745C},
    {0xFEAA, 0x74E9}, {0xFEDD, 0x7809},
};

class MultiByteDecoder final : public Decoder {
 public:
  enum class Kind { Big5, EucKr, EucJp, ShiftJis, Gb18030 };

  explicit MultiByteDecoder(Kind kind) : kind_(kind), converter_(icuName(kind)) {}

  void decode(Bytes in, std::string& out) override {
    while (!in.empty()) {
      if (size_ == 0) {
        in = copyAscii(in, out);
        if (in.empty()) return;
      }
      pending_[size_++] = in[0];
      in = in.subspan(1);
      while (size_ > 0) {
        const size_t used = decodeOne(out);
        if (used == 0) break;
        std::copy(pending_ + used, pending_ + size_, pending_);
        size_ -= used;
      }
    }
  }
  void flush(std::string& out) override {
    if (size_) replace(out);
    size_ = 0;
  }

 private:
  static const char* icuName(Kind kind) {
    switch (kind) {
      case Kind::Big5: return "ibm-1375_P100-2008";
      case Kind::EucKr: return "windows-949-2000";
      case Kind::EucJp: return "euc-jp-2007";
      case Kind::ShiftJis: return "ibm-943_P15A-2003";
      case Kind::Gb18030: return "gb18030";
    }
    return "";
  }

  static bool between(uint8_t c, uint8_t low, uint8_t high) { return c >= low && c <= high; }

  // Decodes the start of the pending bytes. Returns how many were used up, or 0
  // if more are needed.
  size_t decodeOne(std::string& out) {
    const uint8_t first = pending_[0];
    if (first < 0x80) {
      out += static_cast<char>(first);
      return 1;
    }
    if (kind_ == Kind::ShiftJis && (first == 0x80 || between(first, 0xA1, 0xDF))) {
      appendUtf8(out, first == 0x80 ? 0x80 : 0xFF61u - 0xA1 + first);
      return 1;
    }
    if (kind_ == Kind::Gb18030 && first == 0x80) {
      appendUtf8(out, 0x20AC);
      return 1;
    }
    if (!isLead(first)) {
      replace(out);
      return 1;
    }
    if (size_ < 2) return 0;
    const uint8_t second = pending_[1];
    if (kind_ == Kind::Gb18030 && between(second, '0', '9')) {
      if (size_ < 3) return 0;
      if (between(pending_[2], 0x81, 0xFE)) {
        if (size_ < 4) return 0;
        if (between(pending_[3], '0', '9')) {
          if (!append(converter_.lookUp({pending_, 4}), out)) replace(out);
          return 4;
        }
      }
      replace(out);
      return 1;
    }
    if (kind_ == Kind::EucJp && first == 0x8F && between(second, 0xA1, 0xFE)) {
      if (size_ < 3) return 0;
      return finishCharacter(3, between(pending_[2], 0xA1, 0xFE), out);
    }
    return finishCharacter(2, isTrail(first, second), out);
  }

  bool isLead(uint8_t c) const {
    switch (kind_) {
      case Kind::EucJp: return c == 0x8E || c == 0x8F || between(c, 0xA1, 0xFE);
      case Kind::ShiftJis: return between(c, 0x81, 0x9F) || between(c, 0xE0, 0xFC);
      default: return between(c, 0x81, 0xFE);
    }
  }
  bool isTrail(uint8_t lead, uint8_t c) const {
    switch (kind_) {
      case Kind::Big5: return between(c, 0x40, 0x7E) || between(c, 0xA1, 0xFE);
      case Kind::EucKr: return between(c, 0x41, 0xFE);
      case Kind::EucJp:
        return lead != 0x8F && between(c, 0xA1, lead == 0x8E ? 0xDF : 0xFE);
      case Kind::ShiftJis: return between(c, 0x40, 0x7E) || between(c, 0x80, 0xFC);
      case Kind::Gb18030: return between(c, 0x40, 0x7E) || between(c, 0x80, 0xFE);
    }
    return false;
  }

  // An ASCII byte is never part of an invalid sequence. Otherwise a stray lead
  // byte could swallow a character of the markup.
  size_t finishCharacter(size_t length, bool valid, std::string& out) {
    if (valid && look(length, out)) return length;
    replace(out);
    return pending_[length - 1] < 0x80 ? length - 1 : length;
  }

  bool look(size_t length, std::string& out) {
    if (kind_ == Kind::Big5) {
      const auto key = static_cast<uint16_t>(pending_[0] << 8 | pending_[1]);
      const auto it = std::lower_bound(std::begin(kBig5Extra), std::end(kBig5Extra), key,
                                       [](const auto& e, uint16_t k) { return e.first < k; });
      if (it != std::end(kBig5Extra) && it->first == key) {
        appendUtf8(out, it->second);
        return true;
      }
      // The only ones that stand for two code points.
      if (key == 0x8862 || key == 0x8864 || key == 0x88A3 || key == 0x88A5) {
        appendUtf8(out, key < 0x88A0 ? 0xCA : 0xEA);
        appendUtf8(out, key == 0x8862 || key == 0x88A3 ? 0x304 : 0x30C);
        return true;
      }
    }
    // IBM's additions to JIS X 0212 in ICU.
    if (length == 3 && pending_[1] >= 0xF3) return false;
    const std::u16string_view units = converter_.lookUp({pending_, length});
    // ICU maps user-defined ranges to the private use area. The Encoding Standard
    // does so only for some encodings.
    const bool isPrivate = !units.empty() && units[0] >= 0xE000 && units[0] < 0xF900;
    if (isPrivate && (kind_ == Kind::Big5 || kind_ == Kind::EucKr || kind_ == Kind::EucJp)) {
      return false;
    }
    return append(units, out);
  }

  static bool append(std::u16string_view units, std::string& out) {
    for (size_t i = 0; i < units.size(); ++i) {
      char32_t c = units[i];
      if (c >= 0xD800 && c < 0xDC00 && i + 1 < units.size()) {
        c = 0x10000 + ((c - 0xD800) << 10) + (units[++i] - 0xDC00u);
      }
      appendUtf8(out, c);
    }
    return !units.empty();
  }

  const Kind kind_;
  Converter converter_;
  uint8_t pending_[4];
  size_t size_ = 0;
};

class Iso2022JpDecoder final : public Decoder {
 public:
  void decode(Bytes in, std::string& out) override {
    for (const uint8_t c : in) byte(c, out);
  }
  void flush(std::string& out) override {
    if (escape_ == 0 && lead_ == 0) return;
    const uint8_t intermediate = escape_ > 1 ? escape_ : 0;
    escape_ = lead_ = 0;
    replace(out);
    if (intermediate) byte(intermediate, out);
    if (lead_) replace(out);
    lead_ = 0;
  }

 private:
  enum class Mode { Ascii, Roman, Katakana, Kanji };

  void byte(uint8_t c, std::string& out) {
    if (escape_ == 1) {  // after ESC
      if (c == '$' || c == '(') {
        escape_ = c;
        return;
      }
      escape_ = 0;
      afterSwitch_ = false;
      replace(out);
    } else if (escape_) {
      const uint8_t intermediate = std::exchange(escape_, 0);
      if (switchMode(intermediate, c)) {
        // Two in a row are an error, as they could be used to hide things.
        if (std::exchange(afterSwitch_, true)) replace(out);
        return;
      }
      afterSwitch_ = false;
      replace(out);
      byte(intermediate, out);
    }
    if (c == 0x1B) {
      if (std::exchange(lead_, 0)) replace(out);
      escape_ = 1;
      return;
    }
    afterSwitch_ = false;
    switch (mode_) {
      case Mode::Ascii:
      case Mode::Roman:
        if (c >= 0x80 || c == 0x0E || c == 0x0F) {
          replace(out);
        } else if (mode_ == Mode::Roman && (c == '\\' || c == '~')) {
          appendUtf8(out, c == '~' ? 0x203E : 0xA5);
        } else {
          out += static_cast<char>(c);
        }
        return;
      case Mode::Katakana:
        if (c >= 0x21 && c <= 0x5F) {
          appendUtf8(out, 0xFF61u - 0x21 + c);
        } else {
          replace(out);
        }
        return;
      case Mode::Kanji: break;
    }
    if (c < 0x21 || c > 0x7E) {
      lead_ = 0;
      replace(out);
    } else if (!lead_) {
      lead_ = c;
    } else {
      const uint8_t pair[] = {static_cast<uint8_t>(std::exchange(lead_, 0) | 0x80),
                              static_cast<uint8_t>(c | 0x80)};
      kanji_.decode(pair, out);
    }
  }

  bool switchMode(uint8_t intermediate, uint8_t final) {
    if (intermediate == '$' && (final == '@' || final == 'B')) {
      mode_ = Mode::Kanji;
    } else if (intermediate == '(' && (final == 'B' || final == 'J' || final == 'I')) {
      mode_ = final == 'B' ? Mode::Ascii : final == 'J' ? Mode::Roman : Mode::Katakana;
    } else {
      return false;
    }
    return true;
  }

  Mode mode_ = Mode::Ascii;
  uint8_t escape_ = 0;  // 1 after ESC, then the byte that followed it
  uint8_t lead_ = 0;
  bool afterSwitch_ = false;  // nothing came since the last mode switch
  // The same characters, with the high bits set.
  MultiByteDecoder kanji_{MultiByteDecoder::Kind::EucJp};
};

std::unique_ptr<Decoder> createDecoder(std::string_view name) {
  using Kind = MultiByteDecoder::Kind;
  if (name == "UTF-8") return std::make_unique<Utf8Decoder>();
  if (name == "UTF-16LE") return std::make_unique<Utf16Decoder>(false);
  if (name == "UTF-16BE") return std::make_unique<Utf16Decoder>(true);
  if (name == "replacement") return std::make_unique<ReplacementDecoder>();
  if (name == "windows-1252") return std::make_unique<SingleByteDecoder>(windows1252());
  if (name == "x-user-defined") return std::make_unique<SingleByteDecoder>(userDefined());
  if (name == "ISO-8859-16") return std::make_unique<SingleByteDecoder>(iso8859_16());
  if (name == "Big5") return std::make_unique<MultiByteDecoder>(Kind::Big5);
  if (name == "EUC-KR") return std::make_unique<MultiByteDecoder>(Kind::EucKr);
  if (name == "EUC-JP") return std::make_unique<MultiByteDecoder>(Kind::EucJp);
  if (name == "Shift_JIS") return std::make_unique<MultiByteDecoder>(Kind::ShiftJis);
  if (name == "GBK" || name == "gb18030") return std::make_unique<MultiByteDecoder>(Kind::Gb18030);
  if (name == "ISO-2022-JP") return std::make_unique<Iso2022JpDecoder>();
  return std::make_unique<SingleByteDecoder>(tableFromIcu(name));
}

// ---- Finding the encoding ----

struct Bom {
  std::string_view encoding;
  size_t length;
};

std::optional<Bom> findBom(Bytes in) {
  if (in.size() >= 3 && in[0] == 0xEF && in[1] == 0xBB && in[2] == 0xBF) return Bom{"UTF-8", 3};
  if (in.size() >= 2 && in[0] == 0xFE && in[1] == 0xFF) return Bom{"UTF-16BE", 2};
  if (in.size() >= 2 && in[0] == 0xFF && in[1] == 0xFE) return Bom{"UTF-16LE", 2};
  return std::nullopt;
}

// More input could still complete a byte order mark.
bool couldBecomeBom(Bytes in) {
  if (in.empty()) return true;
  if (in.size() == 1) return in[0] == 0xEF || in[0] == 0xFE || in[0] == 0xFF;
  return in.size() == 2 && in[0] == 0xEF && in[1] == 0xBB;
}

// An encoding found inside a document cannot be one that would have made it
// unreadable as ASCII.
std::string adjustFound(std::string name) {
  if (name.starts_with("UTF-16")) return "UTF-8";
  if (name == "x-user-defined") return "windows-1252";
  return name;
}

// https://html.spec.whatwg.org/#prescan-a-byte-stream-to-determine-its-encoding
class Prescan {
 public:
  explicit Prescan(Bytes in) : in_(reinterpret_cast<const char*>(in.data()), in.size()) {}

  // Nullopt if the input ends first; the same input with more after it can then
  // give another result.
  std::optional<std::string> run() {
    using namespace std::string_view_literals;
    if (in_.starts_with("<\0?\0x\0"sv)) return "UTF-16LE";
    if (in_.starts_with("\0<\0?\0x"sv)) return "UTF-16BE";
    for (; pos_ < in_.size(); ++pos_) {
      pos_ = in_.find('<', pos_);
      if (pos_ == in_.npos) return std::nullopt;
      const std::string_view rest = in_.substr(pos_);
      if (rest.starts_with("<!--")) {
        // The dashes can be those of the opening.
        pos_ = in_.find("-->", pos_ + 2);
        if (pos_ == in_.npos) return std::nullopt;
        pos_ += 2;
      } else if (rest.size() > 5 && equalsIgnoreAsciiCase(rest.substr(0, 5), "<meta") &&
                 (isSpaceAt(pos_ + 5) || rest[5] == '/')) {
        pos_ += 5;
        if (auto found = meta()) return found;
      } else if (rest.size() > 1 &&
                 (isAlpha(rest[1]) || (rest[1] == '/' && rest.size() > 2 && isAlpha(rest[2])))) {
        while (pos_ < in_.size() && !isSpaceAt(pos_) && in_[pos_] != '>') ++pos_;
        while (attribute()) {
        }
      } else if (rest.size() > 1 && (rest[1] == '!' || rest[1] == '/' || rest[1] == '?')) {
        pos_ = in_.find('>', pos_);
        if (pos_ == in_.npos) return std::nullopt;
      }
    }
    return std::nullopt;
  }

 private:
  static bool isAlpha(char c) { return isAsciiAlnum(c) && !isAsciiDigit(c); }
  bool isSpaceAt(size_t i) const { return isSpace(static_cast<uint8_t>(in_[i])); }
  bool atEnd() const { return pos_ >= in_.size(); }
  void skipSpace() {
    while (!atEnd() && isSpaceAt(pos_)) ++pos_;
  }

  std::optional<std::string> meta() {
    std::vector<std::string> seen;
    bool gotPragma = false;
    std::optional<bool> needPragma;
    std::optional<std::string> charset;
    while (auto a = attribute()) {
      const auto& [name, value] = *a;
      if (std::find(seen.begin(), seen.end(), name) != seen.end()) continue;
      seen.push_back(name);
      if (name == "http-equiv") {
        gotPragma |= value == "content-type";
      } else if (name == "content") {
        if (charset) continue;
        charset = fromContent(value);
        if (charset) needPragma = true;
      } else if (name == "charset") {
        charset = encodingFromLabel(value).value_or("");
        needPragma = false;
      }
    }
    if (atEnd() || !needPragma || (*needPragma && !gotPragma) || charset->empty()) {
      return std::nullopt;
    }
    return adjustFound(*charset);
  }

  // Extracts a character encoding from a meta element, as in
  // "text/html; charset=utf-8". The value is in lower case.
  static std::optional<std::string> fromContent(std::string_view s) {
    const auto skip = [&s] {
      while (!s.empty() && isSpace(static_cast<uint8_t>(s[0]))) s.remove_prefix(1);
    };
    for (;;) {
      const size_t at = s.find("charset");
      if (at == s.npos) return std::nullopt;
      s.remove_prefix(at + 7);
      skip();
      if (s.starts_with('=')) break;
    }
    s.remove_prefix(1);
    skip();
    if (s.empty()) return std::nullopt;
    if (s[0] == '"' || s[0] == '\'') {
      const size_t end = s.find(s[0], 1);
      if (end == s.npos) return std::nullopt;
      return encodingFromLabel(s.substr(1, end - 1));
    }
    return encodingFromLabel(s.substr(0, s.find_first_of("; \t\n\f\r")));
  }

  // The next attribute of a tag, in lower case. Nullopt at the end of the tag or
  // of the input.
  std::optional<std::pair<std::string, std::string>> attribute() {
    while (!atEnd() && (isSpaceAt(pos_) || in_[pos_] == '/')) ++pos_;
    if (atEnd() || in_[pos_] == '>') return std::nullopt;
    std::pair<std::string, std::string> result;
    auto& [name, value] = result;
    while (!atEnd() && !isSpaceAt(pos_) && in_[pos_] != '/' && in_[pos_] != '>' &&
           (in_[pos_] != '=' || name.empty())) {
      name += asciiLower(in_[pos_++]);
    }
    skipSpace();
    if (atEnd()) return std::nullopt;
    if (in_[pos_] != '=') return result;
    ++pos_;
    skipSpace();
    if (atEnd()) return std::nullopt;
    if (in_[pos_] == '"' || in_[pos_] == '\'') {
      const size_t end = in_.find(in_[pos_], pos_ + 1);
      if (end == in_.npos) {
        pos_ = in_.size();
        return std::nullopt;
      }
      value = toAsciiLower(in_.substr(pos_ + 1, end - pos_ - 1));
      pos_ = end + 1;
      return result;
    }
    while (!atEnd() && !isSpaceAt(pos_) && in_[pos_] != '>') value += asciiLower(in_[pos_++]);
    if (atEnd()) return std::nullopt;
    return result;
  }

  std::string_view in_;
  size_t pos_ = 0;
};

// From an XML declaration, which some HTML documents have.
std::optional<std::string> xmlEncoding(Bytes in) {
  std::string_view s(reinterpret_cast<const char*>(in.data()), in.size());
  if (!s.starts_with("<?xml")) return std::nullopt;
  const size_t end = s.find('>');
  if (end == s.npos) return std::nullopt;
  s = s.substr(0, end);
  const auto skip = [&s] {
    while (!s.empty() && static_cast<uint8_t>(s[0]) <= ' ') s.remove_prefix(1);
  };
  const size_t at = s.find("encoding");
  if (at == s.npos) return std::nullopt;
  s.remove_prefix(at + 8);
  skip();
  if (!s.starts_with('=')) return std::nullopt;
  s.remove_prefix(1);
  skip();
  if (s.empty() || (s[0] != '"' && s[0] != '\'')) return std::nullopt;
  const size_t quote = s.find(s[0], 1);
  if (quote == s.npos) return std::nullopt;
  const std::string_view label = s.substr(1, quote - 1);
  if (std::any_of(label.begin(), label.end(),
                  [](char c) { return static_cast<uint8_t>(c) <= ' '; })) {
    return std::nullopt;
  }
  auto name = encodingFromLabel(label);
  if (name && name->starts_with("UTF-16")) name = "UTF-8";
  return name;
}

}  // namespace

std::optional<std::string> encodingFromLabel(std::string_view label) {
  while (!label.empty() && isSpace(static_cast<uint8_t>(label.front()))) label.remove_prefix(1);
  while (!label.empty() && isSpace(static_cast<uint8_t>(label.back()))) label.remove_suffix(1);
  if (label.empty() || label.find(' ') != label.npos) return std::nullopt;
  const std::string wanted = toAsciiLower(label);
  for (const Encoding& e : kEncodings) {
    for (std::string_view rest = e.labels; !rest.empty();) {
      const size_t end = std::min(rest.find(' '), rest.size());
      if (rest.substr(0, end) == wanted) return std::string(e.name);
      rest.remove_prefix(std::min(end + 1, rest.size()));
    }
  }
  return std::nullopt;
}

struct DocumentDecoder::Impl {
  static constexpr size_t kPrescanBytes = 1024;

  std::string start(std::string_view name, size_t skip) {
    encoding = name;
    decoder = createDecoder(name);
    std::string out;
    decoder->decode(Bytes(held).subspan(skip), out);
    held = {};
    return out;
  }

  // Starts decoding if the encoding is known.
  std::string tryStart(bool complete) {
    if (const auto bom = findBom(held)) return start(bom->encoding, bom->length);
    if (!complete && couldBecomeBom(held)) return {};
    if (!http.empty()) return start(http, 0);
    const Bytes scanned = Bytes(held).first(std::min(held.size(), kPrescanBytes));
    if (const auto found = isXml ? std::nullopt : Prescan(scanned).run()) return start(*found, 0);
    if (!complete && held.size() < kPrescanBytes) return {};
    return start(xmlEncoding(scanned).value_or(isXml ? "UTF-8" : "windows-1252"), 0);
  }

  bool isXml = false;
  std::string http;  // empty if unknown
  std::string encoding;
  std::vector<uint8_t> held;  // until the encoding is known
  std::unique_ptr<Decoder> decoder;
};

DocumentDecoder::DocumentDecoder(std::string_view httpCharset, bool isXml) : impl_(new Impl) {
  impl_->isXml = isXml;
  impl_->http = encodingFromLabel(httpCharset).value_or("");
}
DocumentDecoder::~DocumentDecoder() = default;

std::string DocumentDecoder::write(Bytes bytes) {
  std::string out;
  if (impl_->decoder) {
    impl_->decoder->decode(bytes, out);
    return out;
  }
  impl_->held.insert(impl_->held.end(), bytes.begin(), bytes.end());
  return impl_->tryStart(false);
}

std::string DocumentDecoder::finish() {
  std::string out;
  if (!impl_->decoder) out = impl_->tryStart(true);
  impl_->decoder->flush(out);
  return out;
}

const std::string& DocumentDecoder::encoding() const { return impl_->encoding; }

struct StreamDecoder::Impl {
  std::unique_ptr<Decoder> decoder;
  bool stripsBom, isFatal;
};
StreamDecoder::StreamDecoder(std::string_view encoding, bool isFatal, bool keepsBom)
    : impl_(new Impl{createDecoder(encoding), !keepsBom && encoding.starts_with("UTF-"), isFatal}) {}
StreamDecoder::~StreamDecoder() = default;

bool StreamDecoder::write(Bytes bytes, std::string& out) {
  impl_->decoder->decode(bytes, out);
  return check(out);
}
bool StreamDecoder::finish(std::string& out) {
  impl_->decoder->flush(out);
  return check(out);
}
bool StreamDecoder::check(std::string& out) {
  if (!out.empty() && std::exchange(impl_->stripsBom, false) && out.starts_with("\xEF\xBB\xBF")) out.erase(0, 3);
  return !(impl_->isFatal && impl_->decoder->hasFailed);
}

std::string decodeText(Bytes bytes, std::string_view label, std::string_view fallback) {
  std::string name;
  if (const auto bom = findBom(bytes)) {
    name = bom->encoding;
    bytes = bytes.subspan(bom->length);
  } else {
    name = encodingFromLabel(label).value_or(encodingFromLabel(fallback).value_or("UTF-8"));
  }
  const auto decoder = createDecoder(name);
  std::string out;
  decoder->decode(bytes, out);
  decoder->flush(out);
  return out;
}

}  // namespace twb::html
