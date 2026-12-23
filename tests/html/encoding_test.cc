#include "html/encoding.h"

#include "test.h"

namespace {

using namespace twb::html;

std::span<const uint8_t> bytes(std::string_view s) {
  return {reinterpret_cast<const uint8_t*>(s.data()), s.size()};
}

std::string decode(std::string_view input, std::string_view label) {
  return decodeText(bytes(input), label);
}

struct Result {
  std::string encoding, text;
  bool operator==(const Result&) const = default;
};
std::ostream& operator<<(std::ostream& out, const Result& r) {
  return out << r.encoding << ' ' << r.text;
}

// Decodes a document whole and in single bytes, which must agree.
Result document(std::string_view input, std::string_view http = "") {
  DocumentDecoder whole(http);
  std::string text = whole.write(bytes(input));
  text += whole.finish();
  DocumentDecoder split(http);
  std::string splitText;
  for (const char& c : input) splitText += split.write(bytes({&c, 1}));
  splitText += split.finish();
  EXPECT_EQ(splitText, text);
  EXPECT_EQ(split.encoding(), whole.encoding());
  return {whole.encoding(), text};
}

std::string encodingOf(std::string_view input) { return document(input).encoding; }

constexpr std::string_view kBad = "\uFFFD";

}  // namespace

TEST(labels) {
  EXPECT_EQ(encodingFromLabel("latin1").value_or(""), "windows-1252");
  EXPECT_EQ(encodingFromLabel(" \tUTF8\n").value_or(""), "UTF-8");
  EXPECT_EQ(encodingFromLabel("SJIS").value_or(""), "Shift_JIS");
  EXPECT_EQ(encodingFromLabel("iso-2022-kr").value_or(""), "replacement");
  EXPECT_EQ(encodingFromLabel("utf-16").value_or(""), "UTF-16LE");
  for (const char* unknown : {"", " ", "utf-7", "utf-8 utf8", "utf", "utf-32"}) {
    EXPECT(!encodingFromLabel(unknown));
  }
}

TEST(utf8) {
  EXPECT_EQ(decode("a\u00E9\u20AC\U0001F600", "utf-8"), "a\u00E9\u20AC\U0001F600");
  EXPECT_EQ(decode("\xC0\x80", "utf-8"), "\uFFFD\uFFFD");              // overlong
  EXPECT_EQ(decode("\xED\xA0\x80", "utf-8"), "\uFFFD\uFFFD\uFFFD");    // surrogate
  EXPECT_EQ(decode("\xF4\x90\x80\x80", "utf-8"), "\uFFFD\uFFFD\uFFFD\uFFFD");
  EXPECT_EQ(decode("\xF0\x9F\x98<", "utf-8"), "\uFFFD<");  // one for a truncated sequence
  EXPECT_EQ(decode("\xE2\x82", "utf-8"), kBad);
}

TEST(utf16) {
  using namespace std::string_view_literals;
  EXPECT_EQ(decode("a\0\x3D\xD8\x00\xDE"sv, "utf-16le"), "a\U0001F600");
  EXPECT_EQ(decode("\0a\xD8\x3D\xDE\x00"sv, "utf-16be"), "a\U0001F600");
  EXPECT_EQ(decode("\x3D\xD8""a\0\x00\xDE"sv, "utf-16le"), "\uFFFDa\uFFFD");
  EXPECT_EQ(decode("a\0b"sv, "utf-16le"), "a\uFFFD");
  EXPECT_EQ(decode("\x3D\xD8"sv, "utf-16le"), kBad);
}

TEST(single_byte) {
  EXPECT_EQ(decode("\x80\x81\xE9", "latin1"), "\u20AC\u0081\u00E9");
  EXPECT_EQ(decode("A\x80\xFF", "x-user-defined"), "A\uF780\uF7FF");
  EXPECT_EQ(decode("\xCF\xF0\xE8", "windows-1251"), "При");
  EXPECT_EQ(decode("\xA1\xFE", "iso-8859-16"), "Ąț");
  EXPECT_EQ(decode("\xAE", "koi8-u"), "ў");
  EXPECT_EQ(decode("\xDB", "windows-874"), kBad);
  EXPECT_EQ(decode("abc", "hz-gb-2312"), kBad);
  EXPECT_EQ(decode("", "hz-gb-2312"), "");
}

TEST(multi_byte) {
  EXPECT_EQ(decode("\x93\xFA\x96\x7B\xB1", "shift_jis"), "日本ｱ");
  EXPECT_EQ(decode("\xC6\xFC\xCB\xDC\x8E\xB1\x8F\xB0\xA1", "euc-jp"), "日本ｱ丂");
  EXPECT_EQ(decode("\x1B$BF|K\\\x1B(Bx", "iso-2022-jp"), "日本x");
  EXPECT_EQ(decode("\xC7\xD1\x81\x41", "euc-kr"), "한갂");
  EXPECT_EQ(decode("\xA4\xA4\x88\x62\x87\xA4", "big5"), "中Ê\u0304龗");
  EXPECT_EQ(decode("\xD6\xD0\x80\x94\x39\xFC\x36", "gbk"), "中€\U0001F600");
}

// A broken sequence must not swallow the ASCII after it: that could be the quote
// that ends an attribute.
TEST(multi_byte_errors_keep_ascii) {
  for (const char* label : {"big5", "euc-kr", "euc-jp", "shift_jis", "gb18030"}) {
    EXPECT_EQ(decode("\x81\"x", label), std::string(kBad) + "\"x");
    EXPECT_EQ(decode("\xE0<", label), std::string(kBad) + "<");
    EXPECT_EQ(decode("a\xE0", label), "a" + std::string(kBad));
  }
  EXPECT_EQ(decode("\x81\x30\x81\"", "gb18030"), "\uFFFD0\uFFFD\"");
  EXPECT_EQ(decode("\x1B<", "iso-2022-jp"), "\uFFFD<");
}

TEST(document_encoding_sources) {
  EXPECT_EQ(document("\xE9"), (Result{"windows-1252", "\u00E9"}));
  EXPECT_EQ(document(""), (Result{"windows-1252", ""}));
  EXPECT_EQ(document("\u00E9", "UTF-8"), (Result{"UTF-8", "\u00E9"}));
  EXPECT_EQ(document("\u00E9", "nonsense").encoding, "windows-1252");
  // HTTP wins over <meta>, and a byte order mark over both.
  EXPECT_EQ(document("<meta charset=koi8-r>", "utf-8").encoding, "UTF-8");
  EXPECT_EQ(document("\xEF\xBB\xBF<meta charset=koi8-r>", "koi8-r"),
            (Result{"UTF-8", "<meta charset=koi8-r>"}));
  EXPECT_EQ(document(std::string_view("\xFF\xFE" "a\0", 4), "utf-8"), (Result{"UTF-16LE", "a"}));
  EXPECT_EQ(document(std::string_view("\xFE\xFF\0a", 4)), (Result{"UTF-16BE", "a"}));
  // The start of a mark that is none.
  EXPECT_EQ(document("\xEF\xBB", "windows-1252"), (Result{"windows-1252", "\u00EF\u00BB"}));
}

TEST(meta_prescan) {
  EXPECT_EQ(encodingOf("<meta charset=utf-8>"), "UTF-8");
  EXPECT_EQ(encodingOf("<!-- <meta charset=koi8-r> --><META x CharSet = 'UTF-8' />"), "UTF-8");
  EXPECT_EQ(encodingOf("<!--><meta charset=utf-8>"), "UTF-8");
  EXPECT_EQ(encodingOf("<a title='<meta charset=koi8-r>'><meta charset=utf-8>"), "UTF-8");
  EXPECT_EQ(encodingOf("<meta charset=utf-16>"), "UTF-8");
  EXPECT_EQ(encodingOf("<meta charset=x-user-defined>"), "windows-1252");
  EXPECT_EQ(encodingOf("<meta charset=bogus><meta charset=utf-8>"), "UTF-8");
  EXPECT_EQ(encodingOf("<meta content='text/html; charset=utf-8' http-equiv=Content-Type>"),
            "UTF-8");
  EXPECT_EQ(encodingOf("<meta content='text/html; charset=utf-8'>"), "windows-1252");
  EXPECT_EQ(encodingOf("<meta charset=utf-8"), "windows-1252");
  EXPECT_EQ(encodingOf("<?xml version='1.0' encoding='utf-8'?><p>"), "UTF-8");
  const std::string padding(1024, ' ');
  EXPECT_EQ(encodingOf(padding + "<meta charset=utf-8>"), "windows-1252");
  EXPECT_EQ(encodingOf(padding.substr(20) + "<meta charset=utf-8>"), "UTF-8");
}

TEST(output_is_held_back_only_while_needed) {
  DocumentDecoder unknown("");
  EXPECT_EQ(unknown.write(bytes("abc")), "");
  EXPECT_EQ(unknown.write(bytes("<meta charset=utf-8>\xC3")), "abc<meta charset=utf-8>");
  EXPECT_EQ(unknown.encoding(), "UTF-8");
  EXPECT_EQ(unknown.write(bytes("\xA9")), "\u00E9");
  DocumentDecoder known("utf-8");
  EXPECT_EQ(known.write(bytes("abc")), "abc");
}

TEST(other_resources) {
  EXPECT_EQ(decodeText(bytes("\xE9"), "", "latin1"), "\u00E9");
  EXPECT_EQ(decodeText(bytes("\xE9"), "bogus"), kBad);
  EXPECT_EQ(decodeText(bytes("\xEF\xBB\xBFx"), "latin1"), "x");
}
