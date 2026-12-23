#include "storage/json.h"

#include <charconv>
#include <cmath>

namespace twb::storage {
namespace {

constexpr int kMaxDepth = 64;

class Parser {
 public:
  explicit Parser(std::string_view text) : in_(text) {}

  std::optional<Json> run() {
    Json v;
    if (!value(v, 0)) return std::nullopt;
    skipSpace();
    if (at_ != in_.size()) return std::nullopt;
    return v;
  }

 private:
  void skipSpace() {
    while (at_ < in_.size() && std::string_view(" \t\r\n").find(in_[at_]) != std::string_view::npos) ++at_;
  }
  bool take(char c) {
    if (at_ >= in_.size() || in_[at_] != c) return false;
    ++at_;
    return true;
  }
  bool take(std::string_view word) {
    if (!in_.substr(at_).starts_with(word)) return false;
    at_ += word.size();
    return true;
  }

  bool value(Json& out, int depth) {
    if (depth > kMaxDepth) return false;
    skipSpace();
    if (at_ >= in_.size()) return false;
    switch (in_[at_]) {
      case '{': return object(out, depth);
      case '[': return array(out, depth);
      case '"': {
        std::string s;
        if (!string(s)) return false;
        out = Json(std::move(s));
        return true;
      }
      case 't': return out = Json(true), take("true");
      case 'f': return out = Json(false), take("false");
      case 'n': return out = Json(), take("null");
      default: return number(out);
    }
  }

  bool object(Json& out, int depth) {
    ++at_;
    Json::Object members;
    skipSpace();
    if (!take('}')) {
      do {
        skipSpace();
        std::string key;
        if (!string(key)) return false;
        skipSpace();
        Json v;
        if (!take(':') || !value(v, depth + 1)) return false;
        members.emplace_back(std::move(key), std::move(v));
        skipSpace();
      } while (take(','));
      if (!take('}')) return false;
    }
    out = Json(std::move(members));
    return true;
  }

  bool array(Json& out, int depth) {
    ++at_;
    Json::Array items;
    skipSpace();
    if (!take(']')) {
      do {
        Json v;
        if (!value(v, depth + 1)) return false;
        items.push_back(std::move(v));
        skipSpace();
      } while (take(','));
      if (!take(']')) return false;
    }
    out = Json(std::move(items));
    return true;
  }

  bool digits() {
    const size_t start = at_;
    while (at_ < in_.size() && in_[at_] >= '0' && in_[at_] <= '9') ++at_;
    return at_ > start;
  }

  bool number(Json& out) {
    const size_t start = at_;
    take('-');
    if (!take('0') && !digits()) return false;
    if (take('.') && !digits()) return false;
    if (take('e') || take('E')) {
      if (!take('+')) take('-');
      if (!digits()) return false;
    }
    double v = 0;
    const auto [end, error] = std::from_chars(in_.data() + start, in_.data() + at_, v);
    if (error != std::errc() || end != in_.data() + at_) return false;
    out = Json(v);
    return true;
  }

  bool hex(uint32_t& out) {
    const std::string_view four = in_.substr(at_, 4);
    const auto [end, error] = std::from_chars(four.data(), four.data() + four.size(), out, 16);
    if (four.size() != 4 || error != std::errc() || end != four.data() + 4) return false;
    at_ += 4;
    return true;
  }

  bool escape(std::string& out) {
    if (at_ >= in_.size()) return false;
    const char c = in_[at_++];
    constexpr std::string_view kNames = "\"\\/bfnrt", kValues = "\"\\/\b\f\n\r\t";
    if (const size_t i = kNames.find(c); i != std::string_view::npos) return out += kValues[i], true;
    uint32_t code = 0;
    if (c != 'u' || !hex(code)) return false;
    if (code >= 0xD800 && code < 0xDC00) {
      uint32_t low = 0;
      if (!take("\\u") || !hex(low) || low < 0xDC00 || low > 0xDFFF) return false;
      code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
    } else if (code >= 0xDC00 && code < 0xE000) {
      return false;
    }
    const auto put = [&](uint32_t b) { out += static_cast<char>(b); };
    if (code < 0x80) {
      put(code);
    } else if (code < 0x800) {
      put(0xC0 | code >> 6), put(0x80 | (code & 63));
    } else if (code < 0x10000) {
      put(0xE0 | code >> 12), put(0x80 | (code >> 6 & 63)), put(0x80 | (code & 63));
    } else {
      put(0xF0 | code >> 18), put(0x80 | (code >> 12 & 63)), put(0x80 | (code >> 6 & 63));
      put(0x80 | (code & 63));
    }
    return true;
  }

  bool string(std::string& out) {
    if (!take('"')) return false;
    while (at_ < in_.size()) {
      const char c = in_[at_++];
      if (c == '"') return true;
      if (static_cast<uint8_t>(c) < 0x20) return false;
      if (c != '\\') {
        out += c;
      } else if (!escape(out)) {
        return false;
      }
    }
    return false;
  }

  std::string_view in_;
  size_t at_ = 0;
};

void writeString(std::string& out, const std::string& s) {
  constexpr char kHex[] = "0123456789abcdef";
  out += '"';
  for (const char c : s) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (static_cast<uint8_t>(c) < 0x20) {
      out += "\\u00";
      out += kHex[c >> 4];
      out += kHex[c & 15];
    } else {
      out += c;
    }
  }
  out += '"';
}

}  // namespace

std::optional<Json> Json::parse(std::string_view text) { return Parser(text).run(); }

const Json* Json::find(std::string_view key) const {
  if (const Object* o = asObject()) {
    for (const auto& [name, value] : *o) {
      if (name == key) return &value;
    }
  }
  return nullptr;
}

std::string Json::toString(bool pretty) const {
  std::string out;
  write(out, pretty, 0);
  if (pretty) out += '\n';
  return out;
}

void Json::write(std::string& out, bool pretty, int depth) const {
  const auto newLine = [&](int d) {
    if (pretty) out.append(1, '\n').append(static_cast<size_t>(d) * 2, ' ');
  };
  if (const bool* b = asBool()) {
    out += *b ? "true" : "false";
  } else if (const double* n = asNumber()) {
    char buffer[32];
    const auto result = std::to_chars(buffer, buffer + sizeof buffer, *n);
    out += std::isfinite(*n) ? std::string_view(buffer, result.ptr) : "null";
  } else if (const std::string* s = asString()) {
    writeString(out, *s);
  } else if (const Array* a = asArray()) {
    out += '[';
    for (size_t i = 0; i < a->size(); ++i) {
      if (i) out += ',';
      newLine(depth + 1);
      (*a)[i].write(out, pretty, depth + 1);
    }
    if (!a->empty()) newLine(depth);
    out += ']';
  } else if (const Object* o = asObject()) {
    out += '{';
    for (size_t i = 0; i < o->size(); ++i) {
      if (i) out += ',';
      newLine(depth + 1);
      writeString(out, (*o)[i].first);
      out += pretty ? ": " : ":";
      (*o)[i].second.write(out, pretty, depth + 1);
    }
    if (!o->empty()) newLine(depth);
    out += '}';
  } else {
    out += "null";
  }
}

}  // namespace twb::storage
