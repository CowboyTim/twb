#include "files/names.h"

#include <algorithm>

#include "base/strings.h"
#include "url/url.h"

namespace twb::files {
namespace {

constexpr size_t kMaxName = 200, kMaxEnding = 20;  // bytes; file systems allow 255

struct Type {
  std::string_view ending, type;
};
// The first ending of a type is the one that new files get.
constexpr Type kTypes[] = {
    {".pdf", "application/pdf"}, {".zip", "application/zip"}, {".zip", "application/x-zip-compressed"},
    {".gz", "application/gzip"}, {".gz", "application/x-gzip"}, {".tgz", "application/gzip"}, {".tar", "application/x-tar"},
    {".xz", "application/x-xz"}, {".bz2", "application/x-bzip2"}, {".7z", "application/x-7z-compressed"},
    {".json", "application/json"}, {".js", "text/javascript"}, {".xml", "application/xml"}, {".xml", "text/xml"},
    {".txt", "text/plain"}, {".log", "text/plain"}, {".html", "text/html"}, {".htm", "text/html"}, {".css", "text/css"},
    {".csv", "text/csv"}, {".md", "text/markdown"}, {".ics", "text/calendar"}, {".vcf", "text/vcard"},
    {".png", "image/png"}, {".jpg", "image/jpeg"}, {".jpeg", "image/jpeg"}, {".gif", "image/gif"}, {".webp", "image/webp"},
    {".avif", "image/avif"}, {".svg", "image/svg+xml"}, {".bmp", "image/bmp"}, {".ico", "image/x-icon"}, {".tif", "image/tiff"},
    {".tiff", "image/tiff"}, {".heic", "image/heic"},
    {".mp4", "video/mp4"}, {".webm", "video/webm"}, {".mkv", "video/x-matroska"}, {".mov", "video/quicktime"}, {".avi", "video/x-msvideo"},
    {".mp3", "audio/mpeg"}, {".ogg", "audio/ogg"}, {".oga", "audio/ogg"}, {".opus", "audio/ogg"}, {".wav", "audio/wav"},
    {".flac", "audio/flac"}, {".m4a", "audio/mp4"}, {".aac", "audio/aac"},
    {".epub", "application/epub+zip"}, {".rtf", "application/rtf"}, {".doc", "application/msword"},
    {".docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"}, {".xls", "application/vnd.ms-excel"},
    {".xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"}, {".ppt", "application/vnd.ms-powerpoint"},
    {".pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation"},
    {".odt", "application/vnd.oasis.opendocument.text"}, {".ods", "application/vnd.oasis.opendocument.spreadsheet"},
    {".wasm", "application/wasm"}, {".ttf", "font/ttf"}, {".otf", "font/otf"}, {".woff", "font/woff"}, {".woff2", "font/woff2"},
    {".deb", "application/vnd.debian.binary-package"}, {".jar", "application/java-archive"},
};

// Characters that nobody sees. Those that turn the direction make "exe.txt" of "txt.exe".
bool isInvisible(uint32_t c) {
  return c == 0xAD || c == 0x61C || c == 0x115F || c == 0x1160 || c == 0x180E || (c >= 0x200B && c <= 0x200F) || (c >= 0x2028 && c <= 0x202E) ||
         (c >= 0x2060 && c <= 0x206F) || c == 0x3164 || c == 0xFEFF || c == 0xFFA0 || (c >= 0xFFF0 && c <= 0xFFFB) || (c >= 0x7F && c < 0xA0);
}

uint32_t codepointAt(std::string_view s, size_t at, size_t end) {
  const auto b = [&](size_t i) { return static_cast<uint8_t>(s[at + i]); };
  switch (end - at) {
    case 1: return b(0);
    case 2: return (b(0) & 0x1Fu) << 6 | (b(1) & 0x3Fu);
    case 3: return (b(0) & 0x0Fu) << 12 | (b(1) & 0x3Fu) << 6 | (b(2) & 0x3Fu);
    default: return 0x10000;
  }
}

// Where the ending begins, or the size if there is none. Two of them, as in .tar.gz, count as one.
size_t endingOf(std::string_view name) {
  const auto last = [&](size_t before) {
    const size_t dot = name.substr(0, before).rfind('.');
    const bool isOne = dot != std::string_view::npos && dot > 0 && dot + 1 < before && before - dot <= kMaxEnding &&
                       std::all_of(name.begin() + static_cast<std::ptrdiff_t>(dot) + 1, name.begin() + static_cast<std::ptrdiff_t>(before), isAsciiAlnum);
    return isOne ? dot : before;
  };
  const size_t at = last(name.size());
  if (at == name.size()) return at;
  const size_t second = last(at);
  return second != at && equalsIgnoreAsciiCase(name.substr(second, at - second), ".tar") ? second : at;
}

std::string_view cut(std::string_view s, size_t bytes) {
  while (s.size() > bytes) s = s.substr(0, utf8Before(s, s.size()));
  return s;
}

std::string percentDecoded(std::string_view s) {
  const auto digit = [](char c) { return isAsciiDigit(c) ? c - '0' : asciiLower(c) >= 'a' && asciiLower(c) <= 'f' ? asciiLower(c) - 'a' + 10 : -1; };
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() && digit(s[i + 1]) >= 0 && digit(s[i + 2]) >= 0) {
      out += static_cast<char>(digit(s[i + 1]) * 16 + digit(s[i + 2]));
      i += 2;
    } else {
      out += s[i];
    }
  }
  return out;
}

}  // namespace

std::string safeFileName(std::string_view name) {
  const std::string clean = cleanText(name.substr(0, 4096), 4096);
  std::string out;
  for (size_t at = 0; at < clean.size();) {
    const size_t end = utf8After(clean, at);
    if (clean[at] == '/' || clean[at] == '\\') {
      out.clear();
    } else if (!isInvisible(codepointAt(clean, at, end))) {
      out.append(clean, at, end - at);
    }
    at = end;
  }
  // Other systems do not allow these, and the file may end up there.
  for (char& c : out) {
    if (c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') c = '_';
  }
  const size_t first = out.find_first_not_of(" ."), last = out.find_last_not_of(" .");
  if (first == std::string::npos) return "download";
  out = out.substr(first, last - first + 1);
  const size_t ending = endingOf(out);
  const std::string tail = out.substr(ending);
  return std::string(cut(std::string_view(out).substr(0, ending), kMaxName - tail.size())) + tail;
}

std::string downloadName(const std::string& given, const std::string& address, const std::string& mimeType) {
  std::string name = given;
  bool isHost = false;  // whose last part is no ending
  const auto url = url::Url::parse(address);
  if (name.empty() && url && url->isHttp()) {
    const std::string whole = url->path();
    std::string_view path = whole;
    while (path.ends_with('/')) path.remove_suffix(1);
    // A slash that is written as %2F is part of the name for the server only.
    name = percentDecoded(path.substr(path.rfind('/') + 1));
    isHost = name.empty();
    if (isHost) name = url->host();
  }
  name = safeFileName(name);
  // Types that say nothing are not in the list.
  for (const Type& t : kTypes) {
    if (t.type == mimeType) return isHost || endingOf(name) == name.size() ? name + std::string(t.ending) : name;
  }
  return name;
}

std::string numbered(const std::string& name, int number) {
  if (number == 0) return name;
  const size_t ending = endingOf(name);
  return name.substr(0, ending) + " (" + std::to_string(number) + ")" + name.substr(ending);
}

std::string typeOfFile(std::string_view name) {
  const size_t dot = name.rfind('.');
  if (dot == std::string_view::npos) return "";
  for (const Type& t : kTypes) {
    if (equalsIgnoreAsciiCase(name.substr(dot), t.ending)) return std::string(t.type);
  }
  return "";
}

}  // namespace twb::files
