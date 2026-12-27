#include "network/mime.h"

#include <string_view>

#include "network/disposition.h"
#include "test.h"

using namespace twb;
using namespace twb::network;
using namespace std::string_view_literals;

namespace {

std::string type(std::vector<std::string> values) {
  net::ResponseHead head;
  for (std::string& v : values) head.headers.push_back({"Content-Type", std::move(v)});
  const ContentType t = contentType(head);
  return t.mimeType + "|" + t.charset;
}
std::span<const uint8_t> bytes(std::string_view s) {
  return {reinterpret_cast<const uint8_t*>(s.data()), s.size()};
}
std::string unknown(std::string_view s) { return sniffUnknown(bytes(s)); }

}  // namespace

TEST(content_type) {
  EXPECT_EQ(type({}), "|");
  EXPECT_EQ(type({"Text/HTML"}), "text/html|");
  EXPECT_EQ(type({"text/html; charset=UTF-8"}), "text/html|UTF-8");
  EXPECT_EQ(type({"text/html;x=\"a;charset=no\" ; CHARSET=\"utf-8\""}), "text/html|utf-8");
  EXPECT_EQ(type({"text/html ;charset=\"utf-8"}), "text/html|utf-8");
  EXPECT_EQ(type({"text/html;charset=a b"}), "text/html|");
  EXPECT_EQ(type({"nonsense"}), "|");
  EXPECT_EQ(type({"text/"}), "|");
  EXPECT_EQ(type({"*/*"}), "|");
  EXPECT_EQ(type({"unknown/unknown"}), "|");
  EXPECT_EQ(type({"text/" + std::string(5000, 'a')}), "|");
  EXPECT_EQ(type({"text/html;charset=" + std::string(5000, 'a')}), "text/html|");
  // The last valid one counts.
  EXPECT_EQ(type({"text/css", "text/html"}), "text/html|");
  EXPECT_EQ(type({"text/css, text/html;charset=x"}), "text/html|x");
  EXPECT_EQ(type({"text/html;charset=x", "text/html", "bad"}), "text/html|x");
}

TEST(content_disposition) {
  const auto read = [](std::string_view s) {
    const Disposition d = parseDisposition(s);
    return (d.isAttachment ? "save " : "show ") + d.fileName;
  };
  EXPECT_EQ(read("attachment"), "save ");
  EXPECT_EQ(read("inline; filename=a.pdf"), "show a.pdf");
  EXPECT_EQ(read("Attachment ; FileName = \"a \\\"b\\\"; c.txt\" ; size=3"), "save a \"b\"; c.txt");
  EXPECT_EQ(read("attachment; filename=old.txt; filename*=UTF-8''%e2%82%ac%20rates.txt"), "save \u20ac rates.txt");
  EXPECT_EQ(read("attachment; filename*=utf-8'en'new; filename=old"), "save new");
  EXPECT_EQ(read("attachment; filename*=iso-8859-1''%e9.txt"), "save \u00e9.txt");
  EXPECT_EQ(read("attachment; filename=\"caf\xe9.txt\""), "save caf\u00e9.txt");
  EXPECT_EQ(read("attachment; filename=\"caf\u00e9.txt\""), "save caf\u00e9.txt");
  // What makes no sense.
  EXPECT_EQ(read("attachment; filename*=utf-8''%e9; filename=x"), "save x");
  EXPECT_EQ(read("attachment; filename*=utf-8''%4; filename=\"x"), "save x");
  EXPECT_EQ(read("filename=x"), "show ");
  EXPECT_EQ(read(""), "show ");
  EXPECT_EQ(read(";;=;\"=\";"), "show ");
}

TEST(sniff_text) {
  EXPECT_EQ(unknown(""), "text/plain");
  EXPECT_EQ(unknown("hello"), "text/plain");
  EXPECT_EQ(unknown("{\"a\": 1}"), "text/plain");
  EXPECT_EQ(unknown("caf\xc3\xa9"), "text/plain");
  EXPECT_EQ(unknown("\xff\xfeh\0i\0"sv), "text/plain");
  EXPECT_EQ(unknown("a\0b"sv), "application/octet-stream");
}

TEST(sniff_markup) {
  for (const auto s : {"<!DOCTYPE html>"sv, " \n<HTML lang=en>"sv, "<!-- x -->"sv, "<p>"sv,
                       "\xef\xbb\xbf<html>"sv, "<br/>"sv, "<body\n>"sv}) {
    EXPECT_EQ(unknown(s), "text/html");
  }
  EXPECT_EQ(unknown("<html"), "text/plain");
  EXPECT_EQ(unknown("<pre>"), "text/plain");
  EXPECT_EQ(unknown("<?xml version=\"1.0\"?>"), "text/xml");
}

TEST(sniff_other) {
  EXPECT_EQ(unknown("%PDF-1.7"), "application/pdf");
  EXPECT_EQ(unknown("\x89PNG\r\n\x1a\n"), "image/png");
  EXPECT_EQ(unknown("\xff\xd8\xff\xe0"), "image/jpeg");
  EXPECT_EQ(unknown("GIF89a"), "image/gif");
  EXPECT_EQ(unknown("RIFF\1\2\3\4WEBPVP8 "), "image/webp");
  EXPECT_EQ(unknown("RIFF\1\2\3\4WAVEfmt "), "application/octet-stream");
  EXPECT_EQ(unknown("BMW is a car maker"), "text/plain");
}
