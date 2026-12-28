#include <algorithm>
#include <cstring>

#include "base/form_header.h"
#include "base/strings.h"
#include "bindings/fetch.h"
#include "bindings/glue.h"
#include "dom/forms.h"
#include "html/encoding.h"
#include "html/parser.h"
#include "html/xml_parser.h"

namespace twb::bindings {

using namespace js;

namespace {

// More than a page can reasonably hold.

std::span<const uint8_t> asBytes(std::string_view s) { return {reinterpret_cast<const uint8_t*>(s.data()), s.size()}; }

std::string bytesText(std::span<const uint8_t> b) { return {reinterpret_cast<const char*>(b.data()), b.size()}; }

// ---- Headers ----

bool isForbidden(std::string_view name) {
  constexpr std::string_view kNames[] = {
      "accept-charset", "accept-encoding", "access-control-request-headers", "access-control-request-method", "connection", "content-length",
      "cookie", "cookie2", "date", "dnt", "expect", "host", "keep-alive", "origin", "referer", "set-cookie", "te", "trailer",
      "transfer-encoding", "upgrade", "via", "user-agent"};
  return std::find(std::begin(kNames), std::end(kNames), name) != std::end(kNames) || name.starts_with("proxy-") || name.starts_with("sec-");
}

// Returns false if it is not valid, after an exception, or if it must be ignored.
bool prepareHeader(Context& c, const Headers& h, std::string& name, std::string* value) {
  if (!isHttpToken(name)) return typeError(c, "'" + name + "' is no valid name of a header"), false;
  name = toAsciiLower(name);
  if (value) {
    while (!value->empty() && std::string_view(" \t\r\n").find(value->back()) != std::string_view::npos) value->pop_back();
    *value = value->substr(std::min(value->size(), value->find_first_not_of(" \t\r\n")));
    if (value->find_first_of(std::string_view("\0\r\n", 3)) != std::string::npos) return typeError(c, "the value of the header is not valid"), false;
  }
  if (h.guard == Headers::Guard::Immutable) return typeError(c, "these headers cannot be changed"), false;
  // Without CORS, others get only what a form could send as well.
  if (h.guard == Headers::Guard::NoCors) {
    return value ? isFormHeader(name, *value) : isFormHeaderName(name);
  }
  return h.guard != Headers::Guard::Request || !isForbidden(name);
}

std::optional<std::string> headerValue(const std::vector<HttpHeader>& list, std::string_view name) {
  std::optional<std::string> out;
  for (const HttpHeader& h : list) {
    if (!equalsIgnoreAsciiCase(h.name, name)) continue;
    out = out ? *out + ", " + h.value : h.value;
  }
  return out;
}

void fillHeaders(Context& c, Headers& h, Value init) {
  VM& vm = c.vm();
  if (init.isUndefined()) return;
  if (!init.isObject()) return typeError(c, "headers must be an object");
  if (const auto* other = objectOf<Headers>(c, init, Id::Headers)) {
    for (const HttpHeader& o : std::vector(other->list)) Headers_append(c, h, o.name, o.value);
    return;
  }
  const Value method = getMethod(vm, init, vm.symbols.iterator);
  if (vm.hasException()) return;
  if (!method.isUndefined()) {
    iterate(vm, init, [&](Value pair) {
      std::vector<std::string> both;
      iterate(vm, pair, [&](Value v) {
        both.push_back(toByteText(vm, v));
        return !vm.hasException();
      });
      if (!vm.hasException() && both.size() != 2) vm.throwTypeError("each header must have a name and a value");
      if (!vm.hasException()) Headers_append(c, h, both[0], both[1]);
      return !vm.hasException();
    });
    return;
  }
  ValueList keys(vm);
  init.asObject()->ownKeys(vm, keys);
  for (const Value key : keys) {
    if (vm.hasException()) return;
    if (!key.isString()) continue;
    PropertyDescriptor d;
    const PropertyKey k = toPropertyKey(vm, key);
    if (!init.asObject()->getOwnProperty(vm, k, d) || !d.enumerable) continue;
    const Value v = init.asObject()->get(vm, k);
    if (vm.hasException()) return;
    const std::string value = toByteText(vm, v);
    if (vm.hasException()) return;
    Headers_append(c, h, key.asString()->toUtf8(), value);
  }
}

}  // namespace

Value unreadable(Context& c) { return c.domException("NotReadableError", "the file cannot be read, or is too large, or has been changed"); }

std::shared_ptr<const std::string> readAll(Context& c, const Content& content) {
  auto all = content.all(kMaxBody);
  if (!all) c.vm().throwValue(unreadable(c));
  return all;
}

namespace {

// ---- Bodies ----

struct Body {
  Content bytes;
  std::string type;
  ReadableStream* stream = nullptr;  // instead of the bytes
};
// What can be sent. Returns false after an exception.
bool extractBody(Context& c, Value v, Body& out) {
  VM& vm = c.vm();
  if (auto* s = objectOf<ReadableStream>(c, v, Id::ReadableStream)) {
    if (s->isDisturbed || isLocked(*s)) return typeError(c, "the stream is in use already"), false;
    out.stream = s;
    return true;
  }
  if (const auto* b = objectOf<Blob>(c, v, Id::Blob)) {
    out = {b->content, b->type};
    return true;
  }
  if (const auto* p = objectOf<URLSearchParams>(c, v, Id::URLSearchParams)) {
    out = {serializePairs(p->pairs), "application/x-www-form-urlencoded;charset=UTF-8"};
    return true;
  }
  if (const auto* f = objectOf<FormData>(c, v, Id::FormData)) {
    std::vector<dom::FormEntry> entries;
    for (const auto& [name, value] : f->entries) {
      if (const auto* b = objectOf<Blob>(c, value, Id::Blob)) {
        entries.push_back({name, "", true, b->name, b->type, b->content});
      } else {
        entries.push_back({name, value.asString()->toUtf8(), false, {}, {}});
      }
    }
    const std::string boundary = "----TwbFormBoundary" + randomUuid();
    out = {dom::multipart(entries, boundary), "multipart/form-data; boundary=" + boundary};
    return true;
  }
  std::span<uint8_t> bytes;
  if (js::bytesOf(v, bytes)) {
    out = {bytesText(bytes), ""};
    return true;
  }
  const std::string s = toText(vm, v);
  if (vm.hasException()) return false;
  out = {s, "text/plain;charset=UTF-8"};
  return true;
}

// A part of the header of a multipart entry, such as name="...".
std::optional<std::string> parameter(std::string_view header, std::string_view name) {
  const std::string lower = toAsciiLower(header);
  for (size_t at = lower.find(std::string(name) + "="); at != std::string::npos; at = lower.find(std::string(name) + "=", at + 1)) {
    if (at > 0 && lower[at - 1] != ' ' && lower[at - 1] != ';') continue;
    std::string_view rest = header.substr(at + name.size() + 1);
    if (!rest.starts_with('"')) return std::string(rest.substr(0, rest.find_first_of("; \r\n")));
    rest.remove_prefix(1);
    return std::string(rest.substr(0, rest.find('"')));
  }
  return std::nullopt;
}

Blob* makeFile(Context& c, Content bytes, std::string type, std::string name) {
  Blob* b = c.make<Blob>(Id::File, std::move(bytes), std::move(type));
  b->name = std::move(name);
  b->lastModified = wallTime();  // the clock of Date.now()
  return b;
}

FormData* parseFormData(Context& c, const std::string& body, const std::string& typeText) {
  // The boundary keeps its case.
  const size_t kind = std::min(typeText.find(';'), typeText.size());
  const std::string type = toAsciiLower(typeText.substr(0, kind)) + typeText.substr(kind);
  auto* f = c.make<FormData>(Id::FormData);
  if (type.starts_with("application/x-www-form-urlencoded")) {
    for (const auto& [name, value] : parsePairs(body)) f->entries.emplace_back(name, c.vm().string(value));
    return f;
  }
  const auto boundary = parameter(type, "boundary");
  if (!type.starts_with("multipart/form-data") || !boundary) return c.vm().throwTypeError("the body is no form");
  const std::string line = "--" + *boundary;
  size_t at = body.find(line);
  while (at != std::string::npos) {
    at += line.size();
    if (body.compare(at, 2, "--") == 0) return f;
    const size_t head = body.find("\r\n\r\n", at);
    const size_t end = head == std::string::npos ? head : body.find("\r\n" + line, head + 2);
    if (end == std::string::npos) break;
    const std::string_view headers = std::string_view(body).substr(at, head - at);
    std::string content = end > head + 4 ? body.substr(head + 4, end - head - 4) : "";
    const auto name = parameter(headers, "name"), file = parameter(headers, "filename");
    if (!name) break;
    if (file) {
      const std::string lower = toAsciiLower(headers);
      const size_t t = lower.find("content-type:");
      std::string fileType = "text/plain";
      if (t != std::string::npos) fileType = trimHttpSpace(headers.substr(t + 13, headers.find("\r\n", t) - t - 13));
      f->entries.emplace_back(*name, makeFile(c, std::move(content), std::move(fileType), *file));
    } else {
      f->entries.emplace_back(*name, c.vm().string(content));
    }
    at = end + 2;
  }
  return c.vm().throwTypeError("the body is no valid form");
}

std::string_view withoutBom(std::string_view s) { return s.starts_with("\xEF\xBB\xBF") ? s.substr(3) : s; }

Value converted(Context& c, const Content& content, BodyObject::Form form, const std::string& type) {
  if (form == BodyObject::Form::Blob) return c.make<Blob>(Id::Blob, content, toAsciiLower(type));
  const auto all = readAll(c, content);
  if (!all) return {};
  const std::string& body = *all;
  switch (form) {
    case BodyObject::Form::Text: return c.vm().string(std::string(withoutBom(body)));
    case BodyObject::Form::Json: return c.parseJson(std::string(withoutBom(body)));
    case BodyObject::Form::Buffer: return bufferFrom(c, body);
    case BodyObject::Form::Bytes: return bytesArray(c, body);
    case BodyObject::Form::Blob: break;
    case BodyObject::Form::FormData: {
      const FormData* f = parseFormData(c, body, type);
      return f ? Value(f) : Value();
    }
  }
  return {};
}

void settle(Context& c, BodyObject& b, const Content& body, const BodyObject::Waiting& w) {
  VM& vm = c.vm();
  if (!b.error.isUndefined()) return rejectPromise(vm, w.promise, b.error);
  const Value v = converted(c, body, w.form, headerValue(b.headers->list, "content-type").value_or(""));
  if (vm.hasException()) {
    if (!vm.isTerminating()) rejectPromise(vm, w.promise, vm.takeException());
    return;
  }
  resolvePromise(vm, w.promise, v);
}

bool isUsable(const BodyObject& b) { return !b.isUsed && !(b.stream && (b.stream->isDisturbed || isLocked(*b.stream))); }

}  // namespace (consume is shared with caches.cc)

Value consume(Context& c, BodyObject& b, BodyObject::Form form) {
  VM& vm = c.vm();
  PromiseObject* p = newPromise(vm);
  if (!b.stream && !b.error.isUndefined()) {
    rejectPromise(vm, p, b.error);
    return p;
  }
  if (!isUsable(b)) {
    rejectPromise(vm, p, vm.makeError(ErrorType::TypeError, "the body has been read already"));
    return p;
  }
  if (b.stream) {
    thenNative(vm, readAllBytes(c, *b.stream), [](VM& v, Args& args) -> Value {
      std::span<uint8_t> bytes;
      js::bytesOf(args[0], bytes);
      settle(Context::of(v), *static_cast<BodyObject*>(captured(args, 0).asObject()), bytesText(bytes),
             {static_cast<PromiseObject*>(captured(args, 1).asObject()), static_cast<BodyObject::Form>(captured(args, 2).asInt())});
      return {};
    }, [](VM& v, Args& args) -> Value {
      rejectPromise(v, static_cast<PromiseObject*>(captured(args, 1).asObject()), args[0]);
      return {};
    }, {&b, p, static_cast<int32_t>(form)});
    return p;
  }
  b.isUsed = b.hasBody;
  if (b.isLoading) {
    b.waiting.push_back({p, form});
  } else {
    settle(c, b, b.body, {p, form});
    // It cannot be asked for again.
    if (b.hasBody) b.body = {};
  }
  return p;
}

namespace {

ReadableStream* streamOf(Context& c, BodyObject& b) {
  if (!b.hasBody || b.stream) return b.stream;
  const Algorithm cancel = native(c, [](VM& vm, Args& args) -> Value {
    auto* body = static_cast<BodyObject*>(captured(args, 0).asObject());
    if (std::exchange(body->isLoading, false) && body->fetch) Context::of(vm).cancelFetch(body->fetch);
    return {};
  }, {&b});
  ReadableStream* const s = makeByteStream(c, {}, cancel);
  b.stream = b.source = s;
  if (b.isUsed) {
    // It was read, without a stream.
    acquireReader(c, *s);
    s->isDisturbed = true;
    finishBytes(c, *s);
    return s;
  }
  if (const auto all = readAll(c, std::exchange(b.body, {}))) static_cast<ByteController*>(s->controller)->enqueueBytes(c, *all);
  if (c.vm().hasException()) s->controller->error(c, c.vm().takeException());
  if (!b.error.isUndefined()) {
    s->controller->error(c, b.error);
  } else if (!b.isLoading) {
    finishBytes(c, *s);
  }
  return s;
}

void takeStream(BodyObject& b, const Body& from) {
  b.body = from.bytes;
  b.stream = from.stream;
  b.hasBody = true;
}

// Gives a copy the same body. This one must be usable.
void copyBody(Context& c, BodyObject& from, BodyObject& to) {
  if (from.stream) std::tie(from.stream, to.stream) = teeReadable(c, *from.stream, true);
  to.headers = c.make<Headers>(Id::Headers);
  to.headers->list = from.headers->list;
  to.headers->guard = from.headers->guard;
  to.body = from.body;
  to.hasBody = from.hasBody;
  to.error = from.error;
}

}  // namespace

Headers* Headers_new(Context& c, Value init) {
  auto* h = c.make<Headers>(Id::Headers);
  fillHeaders(c, *h, init);
  return h;
}
void Headers_append(Context& c, Headers& self, const std::string& name, const std::string& value) {
  std::string n = name, v = value;
  if (!prepareHeader(c, self, n, &v)) return;
  if (self.guard == Headers::Guard::NoCors) {
    // Several small values must not make a large one.
    const auto old = headerValue(self.list, n);
    if (old && !isFormHeader(n, *old + ", " + v)) return;
  }
  self.list.push_back({n, v});
}
void Headers_delete(Context& c, Headers& self, const std::string& name) {
  std::string n = name;
  if (prepareHeader(c, self, n, nullptr)) std::erase_if(self.list, [&](const HttpHeader& h) { return h.name == n; });
}
std::optional<std::string> Headers_get(Context& c, Headers& self, const std::string& name) {
  if (!isHttpToken(name)) return typeError(c, "'" + name + "' is no valid name of a header"), std::nullopt;
  return headerValue(self.list, name);
}
Value Headers_getSetCookie(Context& c, Headers& self) {
  std::vector<std::string> all;
  for (const HttpHeader& h : self.list) {
    if (h.name == "set-cookie") all.push_back(h.value);
  }
  return toArray(c, all);
}
bool Headers_has(Context& c, Headers& self, const std::string& name) {
  if (!isHttpToken(name)) return typeError(c, "'" + name + "' is no valid name of a header"), false;
  return headerValue(self.list, name).has_value();
}
void Headers_set(Context& c, Headers& self, const std::string& name, const std::string& value) {
  std::string n = name, v = value;
  if (!prepareHeader(c, self, n, &v)) return;
  const auto first = std::find_if(self.list.begin(), self.list.end(), [&](const HttpHeader& h) { return h.name == n; });
  if (first == self.list.end()) {
    self.list.push_back({n, v});
    return;
  }
  first->value = v;
  self.list.erase(std::remove_if(first + 1, self.list.end(), [&](const HttpHeader& h) { return h.name == n; }), self.list.end());
}
void Headers_pairs(Context& c, Headers& self, ValueList& keys, ValueList& values) {
  std::vector<std::string> names;
  for (const HttpHeader& h : self.list) names.push_back(h.name);
  std::sort(names.begin(), names.end());
  names.erase(std::unique(names.begin(), names.end()), names.end());
  for (const std::string& name : names) {
    if (name == "set-cookie") {
      for (const HttpHeader& h : self.list) {
        if (h.name != name) continue;
        keys.push(c.vm().string(name));
        values.push(c.vm().string(h.value));
      }
      continue;
    }
    keys.push(c.vm().string(name));
    values.push(c.vm().string(*headerValue(self.list, name)));
  }
}

ReadableStream* Body_body(Context& c, BodyObject& self) { return streamOf(c, self); }
ReadableStream* Body_textStream(Context& c, BodyObject& self) {
  if (!isUsable(self)) return typeError(c, "the body has been read already"), nullptr;
  ReadableStream* s = streamOf(c, self);
  if (!s) {
    s = makeByteStream(c, {}, {});
    finishBytes(c, *s);
  }
  return decodedText(c, *s);
}
bool Body_bodyUsed(Context&, BodyObject& self) { return self.isUsed || (self.stream && self.stream->isDisturbed); }
Value Body_arrayBuffer(Context& c, BodyObject& self) { return consume(c, self, BodyObject::Form::Buffer); }
Value Body_blob(Context& c, BodyObject& self) { return consume(c, self, BodyObject::Form::Blob); }
Value Body_bytes(Context& c, BodyObject& self) { return consume(c, self, BodyObject::Form::Bytes); }
Value Body_formData(Context& c, BodyObject& self) { return consume(c, self, BodyObject::Form::FormData); }
Value Body_json(Context& c, BodyObject& self) { return consume(c, self, BodyObject::Form::Json); }
Value Body_text(Context& c, BodyObject& self) { return consume(c, self, BodyObject::Form::Text); }

// ---- Request ----

namespace {

bool isAllowedMethod(std::string& method) {
  if (!isHttpToken(method)) return false;
  for (const char* no : {"CONNECT", "TRACE", "TRACK"}) {
    if (equalsIgnoreAsciiCase(method, no)) return false;
  }
  for (const char* known : {"DELETE", "GET", "HEAD", "OPTIONS", "POST", "PUT"}) {
    if (equalsIgnoreAsciiCase(method, known)) method = known;
  }
  return true;
}

// A member of a dictionary that must be one of some words. Returns false after an exception.
bool takeWord(Context& c, Value init, const char* name, std::initializer_list<std::string_view> words, std::string& out) {
  const Value v = member(c.vm(), init, name);
  if (c.vm().hasException()) return false;
  if (v.isUndefined()) return true;
  const std::string s = toText(c.vm(), v);
  if (c.vm().hasException()) return false;
  if (std::find(words.begin(), words.end(), s) == words.end()) return typeError(c, "'" + s + "' is no valid value of '" + name + "'"), false;
  out = s;
  return true;
}

}  // namespace

namespace {
// Whether a dictionary has any member at all, as the Fetch standard asks for `init`.
bool hasMembers(VM& vm, Value init) {
  if (!init.isObject()) return false;
  ValueList keys(vm);
  init.asObject()->ownKeys(vm, keys);
  return keys.size() > 0;
}
// A signal that is aborted with the other one, if there is any.
AbortSignal* following(Context& c, AbortSignal* other) {
  auto* s = c.make<AbortSignal>(Id::AbortSignal);
  if (!other) return s;
  s->isAborted = other->isAborted;
  s->reason = other->reason;
  if (!other->isAborted) other->dependents.push_back(s);
  return s;
}
}  // namespace

Request* Request_new(Context& c, Value input, Value init) {
  VM& vm = c.vm();
  auto* r = c.make<Request>(Id::Request);
  auto* from = objectOf<Request>(c, input, Id::Request);
  if (from) {
    r->method = from->method;
    r->url = from->url;
    r->mode = from->mode;
    r->credentials = from->credentials;
    r->cache = from->cache;
    r->redirect = from->redirect;
    r->integrity = from->integrity;
    r->referrer = from->referrer;
    r->referrerPolicy = from->referrerPolicy;
    r->isKeptAlive = from->isKeptAlive;
    r->destination = from->destination;
    r->isReload = from->isReload;
    r->isHistory = from->isHistory;
    r->signal = from->signal;
  } else {
    TRY(const std::string text, toText(vm, input));
    const auto u = c.resolve(text);
    if (!u) return vm.throwTypeError("'" + text + "' is no valid URL");
    if (!u->username().empty() || !u->password().empty()) return vm.throwTypeError("the URL must not have a user or password");
    r->url = u->href();
  }
  if (!init.isNullish() && !init.isObject()) return vm.throwTypeError("the options must be an object");
  TRY(const Value method, member(vm, init, "method"));
  if (!method.isUndefined()) {
    TRY(r->method, toByteText(vm, method));
    if (!isAllowedMethod(r->method)) return vm.throwTypeError("'" + r->method + "' is no method that can be used");
  }
  if (!takeWord(c, init, "mode", {"cors", "no-cors", "same-origin"}, r->mode) ||
      !takeWord(c, init, "credentials", {"omit", "same-origin", "include"}, r->credentials) ||
      !takeWord(c, init, "cache", {"default", "no-store", "reload", "no-cache", "force-cache", "only-if-cached"}, r->cache) ||
      !takeWord(c, init, "redirect", {"follow", "error", "manual"}, r->redirect) ||
      !takeWord(c, init, "referrerPolicy",
                {"", "no-referrer", "no-referrer-when-downgrade", "same-origin", "origin", "strict-origin", "origin-when-cross-origin",
                 "strict-origin-when-cross-origin", "unsafe-url"},
                r->referrerPolicy)) {
    return nullptr;
  }
  std::string word;  // only checked
  if (!takeWord(c, init, "duplex", {"half"}, word) || !takeWord(c, init, "priority", {"high", "low", "auto"}, word)) return nullptr;
  const bool hasDuplex = word == "half";
  if (r->cache == "only-if-cached" && r->mode != "same-origin") return vm.throwTypeError("'only-if-cached' needs the mode 'same-origin'");
  if (r->mode == "no-cors" && r->method != "GET" && r->method != "HEAD" && r->method != "POST") {
    return vm.throwTypeError("'" + r->method + "' needs CORS");
  }
  // A navigation request that is made into another one with anything in init is not a navigation any more.
  if (from && r->mode == "navigate" && hasMembers(vm, init)) r->mode = "same-origin";
  TRY(const Value referrer, member(vm, init, "referrer"));
  if (!referrer.isUndefined()) {
    TRY(const std::string text, toText(vm, referrer));
    const auto u = text.empty() ? std::nullopt : c.resolve(text);
    if (!text.empty() && !u) return vm.throwTypeError("'" + text + "' is no valid URL");
    const bool isOwn = u && u->origin() == c.url().origin();
    r->referrer = text.empty() ? "" : isOwn ? u->href(false) : "about:client";
  }
  TRY(const Value integrity, member(vm, init, "integrity"));
  if (!integrity.isUndefined()) {
    TRY(r->integrity, toText(vm, integrity));
  }
  TRY(const Value keepAlive, member(vm, init, "keepalive"));
  if (!keepAlive.isUndefined()) r->isKeptAlive = toBoolean(keepAlive);
  TRY(const Value signal, member(vm, init, "signal"));
  if (!signal.isUndefined()) {
    r->signal = objectOf<AbortSignal>(c, signal, Id::AbortSignal);
    if (!r->signal && !signal.isNull()) return vm.throwTypeError("'signal' is no AbortSignal");
  }
  r->signal = following(c, r->signal);
  if (from) r->blob = from->blob;
  if (!from && r->url.starts_with("blob:")) {
    // It stays, even if the URL is revoked.
    if (const auto known = c.world().blobs->find(r->url.substr(0, r->url.find('#')))) r->blob = c.make<Blob>(Id::Blob, known->content, known->type);
  }
  r->headers = c.make<Headers>(Id::Headers);
  r->headers->guard = r->mode == "no-cors" ? Headers::Guard::NoCors : Headers::Guard::Request;
  TRY(const Value headers, member(vm, init, "headers"));
  if (headers.isUndefined() && from) {
    r->headers->list = from->headers->list;
  } else {
    TRY_VOID((fillHeaders(c, *r->headers, headers), 0));
  }
  TRY(const Value body, member(vm, init, "body"));
  const bool takesBody = r->method != "GET" && r->method != "HEAD";
  if (!body.isNullish()) {
    if (!takesBody) return vm.throwTypeError("a " + r->method + " request cannot have a body");
    Body b;
    if (!extractBody(c, body, b)) return nullptr;
    if (b.stream) {
      if (!hasDuplex) return vm.throwTypeError("a stream as body needs 'duplex'");
      if (r->isKeptAlive) return vm.throwTypeError("a stream cannot be sent after the page has gone");
      if (r->mode != "cors" && r->mode != "same-origin") return vm.throwTypeError("a stream needs the mode 'cors' or 'same-origin'");
    }
    takeStream(*r, b);
    if (!b.type.empty() && !headerValue(r->headers->list, "content-type")) r->headers->list.push_back({"content-type", b.type});
  } else if (from && from->hasBody) {
    if (!isUsable(*from)) return vm.throwTypeError("the body has been read already");
    if (!takesBody) return vm.throwTypeError("a " + r->method + " request cannot have a body");
    r->body = from->body;
    if (from->stream) r->stream = throughAnother(c, *from->stream);
    r->hasBody = true;
    from->isUsed = true;
  }
  return r;
}
std::string Request_method(Context&, Request& self) { return self.method; }
std::string Request_url(Context&, Request& self) { return self.url; }
Headers* Request_headers(Context&, Request& self) { return self.headers; }
std::string Request_destination(Context&, Request& self) { return self.destination; }
bool Request_isReloadNavigation(Context&, Request& self) { return self.isReload; }
bool Request_isHistoryNavigation(Context&, Request& self) { return self.isHistory; }
std::string Request_duplex(Context&, Request&) { return "half"; }
std::string Request_referrer(Context&, Request& self) { return self.referrer; }
std::string Request_referrerPolicy(Context&, Request& self) { return self.referrerPolicy; }
std::string Request_mode(Context&, Request& self) { return self.mode; }
std::string Request_credentials(Context&, Request& self) { return self.credentials; }
std::string Request_cache(Context&, Request& self) { return self.cache; }
std::string Request_redirect(Context&, Request& self) { return self.redirect; }
std::string Request_integrity(Context&, Request& self) { return self.integrity; }
bool Request_keepalive(Context&, Request& self) { return self.isKeptAlive; }
AbortSignal* Request_signal(Context&, Request& self) { return self.signal; }
Request* Request_clone(Context& c, Request& self) {
  if (!isUsable(self)) return typeError(c, "the body has been read already"), nullptr;
  auto* r = c.make<Request>(Id::Request);
  copyBody(c, self, *r);
  r->method = self.method;
  r->url = self.url;
  r->mode = self.mode;
  r->credentials = self.credentials;
  r->cache = self.cache;
  r->redirect = self.redirect;
  r->integrity = self.integrity;
  r->referrer = self.referrer;
  r->referrerPolicy = self.referrerPolicy;
  r->isKeptAlive = self.isKeptAlive;
  r->destination = self.destination;
  r->isReload = self.isReload;
  r->isHistory = self.isHistory;
  r->signal = following(c, self.signal);
  r->blob = self.blob;
  return r;
}

// ---- Response ----

bool hasNoBodyStatus(uint32_t status) { return status == 101 || status == 103 || status == 204 || status == 205 || status == 304; }

namespace {
Response* makeResponse(Context& c, const Body* body, Value init) {
  VM& vm = c.vm();
  auto* r = c.make<Response>(Id::Response);
  r->headers = c.make<Headers>(Id::Headers);
  TRY(const Value status, member(vm, init, "status"));
  if (!status.isUndefined()) {
    TRY(r->status, toUnsignedShort(vm, status));
    if (r->status < 200 || r->status > 599) return vm.throwRangeError("the status must be between 200 and 599");
  }
  TRY(const Value statusText, member(vm, init, "statusText"));
  if (!statusText.isUndefined()) {
    TRY(r->statusText, toByteText(vm, statusText));
    if (r->statusText.find_first_of("\r\n") != std::string::npos) return vm.throwTypeError("the text of the status is not valid");
  }
  TRY(const Value headers, member(vm, init, "headers"));
  TRY_VOID((fillHeaders(c, *r->headers, headers), 0));
  if (body) {
    if (hasNoBodyStatus(r->status)) return vm.throwTypeError("a response with this status cannot have a body");
    takeStream(*r, *body);
    if (!body->type.empty() && !headerValue(r->headers->list, "content-type")) r->headers->list.push_back({"content-type", body->type});
  }
  return r;
}
}  // namespace

Response* Response_new(Context& c, Value body, Value init) {
  if (body.isNullish()) return makeResponse(c, nullptr, init);
  Body b;
  return extractBody(c, body, b) ? makeResponse(c, &b, init) : nullptr;
}
Response* Response_error(Context& c) {
  auto* r = makeResponse(c, nullptr, {});
  r->type = "error";
  r->status = 0;
  r->headers->guard = Headers::Guard::Immutable;
  return r;
}
Response* Response_redirect(Context& c, const std::string& url, uint32_t status) {
  const auto u = c.resolve(url);
  if (!u) return typeError(c, "'" + url + "' is no valid URL"), nullptr;
  if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308) {
    return c.vm().throwRangeError("this status is no redirect");
  }
  auto* r = makeResponse(c, nullptr, {});
  r->status = status;
  r->headers->list.push_back({"location", u->href()});
  r->headers->guard = Headers::Guard::Immutable;
  return r;
}
Response* Response_json(Context& c, Value data, Value init) {
  const Body b{c.toJson(data), "application/json", nullptr};
  return c.vm().hasException() ? nullptr : makeResponse(c, &b, init);
}
std::string Response_type(Context&, Response& self) { return self.type; }
std::string Response_url(Context&, Response& self) { return self.url.substr(0, self.url.find('#')); }
bool Response_redirected(Context&, Response& self) { return self.isRedirected; }
uint32_t Response_status(Context&, Response& self) { return self.status; }
bool Response_ok(Context&, Response& self) { return self.status >= 200 && self.status <= 299; }
std::string Response_statusText(Context&, Response& self) { return self.statusText; }
Headers* Response_headers(Context&, Response& self) { return self.headers; }
Response* Response_clone(Context& c, Response& self) {
  if (!isUsable(self)) return typeError(c, "the body has been read already"), nullptr;
  auto* r = c.make<Response>(Id::Response);
  copyBody(c, self, *r);
  r->type = self.type;
  r->url = self.url;
  r->statusText = self.statusText;
  r->status = self.status;
  r->isRedirected = self.isRedirected;
  if (self.hidden) {
    // The copy holds the same hidden data, and its body is a branch of the one that is still filled.
    r->hidden = std::make_shared<OpaqueHold>(*self.hidden);
    r->hidden->source = nullptr;
    r->hidden->stream = nullptr;
    if (self.hidden->stream) std::tie(self.hidden->stream, r->hidden->stream) = teeReadable(c, *self.hidden->stream, true);
  }
  if (self.stream) return r;
  if (self.hidden) return r;
  r->isLoading = self.isLoading;
  if (!self.isLoading) return r;
  self.copies.push_back(r);
  self.fetch = 0;
  return r;
}

// ---- fetch() ----

namespace {

struct Loading {
  Loading(VM& vm, PromiseObject* p) : promise(vm, p), response(vm, nullptr) {}
  Handle<PromiseObject> promise;
  Handle<Response> response;  // once there is one
  uint32_t fetch = 0;
  bool hasFailed = false;
  // What it is allowed to send after the page has gone, until it is done.
  void count(std::shared_ptr<size_t> total, size_t n) {
    total_ = std::move(total);
    *total_ += own_ = n;
  }
  ~Loading() {
    if (total_) *total_ -= own_;
  }

 private:
  std::shared_ptr<size_t> total_;
  size_t own_ = 0;
};
constexpr size_t kMaxKeptAlive = 65536;

void finishBody(Context& c, Response& r, Value error) {
  r.isLoading = false;
  r.error = error;
  // Nothing else keeps the promises any more.
  ValueList kept(c.vm());
  for (const auto& w : r.waiting) kept.push(w.promise);
  if (r.source) error.isUndefined() ? finishBytes(c, *r.source) : r.source->controller->error(c, error);
  if (r.hidden && r.hidden->source) error.isUndefined() ? finishBytes(c, *r.hidden->source) : r.hidden->source->controller->error(c, error);
  for (const auto& w : std::exchange(r.waiting, {})) settle(c, r, r.body, w);
  if (r.isUsed) r.body = {};
}

template <typename F>
void withCopies(Response& r, F f) {
  f(r);
  for (Response* copy : r.copies) withCopies(*copy, f);
}

void fail(Context& c, Loading& l, Value error) {
  l.hasFailed = true;
  if (Response* r = l.response.get()) {
    withCopies(*r, [&](Response& one) { finishBody(c, one, error); });
  } else {
    rejectPromise(c.vm(), l.promise.get(), error);
  }
}

Value failed(Context& c, const std::string& why) { return c.vm().makeError(ErrorType::TypeError, "Failed to fetch" + (why.empty() ? "" : ": " + why)); }

// Gives the page nothing before all of it is there and right.
FetchHandler checked(const std::string& integrity, FetchHandler then) {
  if (csp::Integrity(integrity).isEmpty()) return then;
  struct Held {
    std::optional<ResponseHead> head;
    std::string body;
  };
  const auto held = std::make_shared<Held>();
  const auto next = std::make_shared<FetchHandler>(std::move(then));
  FetchHandler h;
  h.onStart = [held](const ResponseHead& head) { held->head = head; };
  h.onData = [held](std::span<const uint8_t> data) {
    if (held->body.size() <= kMaxBody) held->body.append(reinterpret_cast<const char*>(data.data()), data.size());
  };
  h.onEnd = [held, next, integrity](const std::string& error) {
    if (!error.empty() || !held->head) return next->onEnd(error);
    if (held->body.size() > kMaxBody) return next->onEnd("the response is too large");
    if (held->head->isOpaque || !csp::Integrity(integrity).matches(held->body)) return next->onEnd("it is not what 'integrity' says");
    next->onStart(*held->head);
    if (!held->body.empty()) next->onData({reinterpret_cast<const uint8_t*>(held->body.data()), held->body.size()});
    next->onEnd("");
  };
  return h;
}

FetchRequest toFetch(const Request& r, bool wantsOpaque) {
  FetchRequest f;
  f.method = r.method;
  f.url = r.url;
  f.headers = r.headers->list;
  f.body = r.body;
  f.hasBody = r.hasBody;
  f.wantsOpaque = wantsOpaque;
  f.mode = r.mode == "no-cors"                             ? FetchRequest::Mode::NoCors
           : r.mode == "same-origin" || r.mode == "navigate" ? FetchRequest::Mode::SameOrigin
                                                             : FetchRequest::Mode::Cors;
  f.credentials = r.credentials == "omit"      ? FetchRequest::Credentials::Omit
                  : r.credentials == "include" ? FetchRequest::Credentials::Include
                                               : FetchRequest::Credentials::SameOrigin;
  f.referrerPolicy = r.referrer.empty() ? url::ReferrerPolicy::NoReferrer
                                        : url::referrerPolicyFrom(r.referrerPolicy).value_or(url::ReferrerPolicy::Default);
  f.isKeptAlive = r.isKeptAlive;
  f.redirect = r.redirect == "error"    ? FetchRequest::Redirect::Error
               : r.redirect == "manual" ? FetchRequest::Redirect::Manual
                                        : FetchRequest::Redirect::Follow;
  f.cache = r.cache == "no-store"                                    ? FetchRequest::Cache::NoStore
            : r.cache == "reload"                                    ? FetchRequest::Cache::Reload
            : r.cache == "no-cache"                                  ? FetchRequest::Cache::NoCache
            : r.cache == "force-cache" || r.cache == "only-if-cached" ? FetchRequest::Cache::ForceCache
                                                                     : FetchRequest::Cache::Default;
  return f;
}

}  // namespace

namespace {
// Holds the functions for a promise.
class Sending final : public Cell {
 public:
  Sending(Request* r, bool isOpaque, std::function<void(const FetchRequest&)> go, std::function<void(Value)> no)
      : Cell(CellKind::Other), request(r), wantsOpaque(isOpaque), send(std::move(go)), fail(std::move(no)) {}
  void trace(Tracer& t) override { t.visit(request); }
  Request* const request;
  const bool wantsOpaque;
  const std::function<void(const FetchRequest&)> send;
  const std::function<void(Value)> fail;
};
void thenAll(Context& c, Request& r, bool wantsOpaque, std::function<void(const FetchRequest&)> send, std::function<void(Value)> fail) {
  const Value sending = Value::cell(c.vm().heap().make<Sending>(&r, wantsOpaque, std::move(send), std::move(fail)));
  thenNative(c.vm(), readAllBytes(c, *r.stream), [](VM&, Args& args) -> Value {
    auto* s = static_cast<Sending*>(captured(args, 0).asCell());
    FetchRequest f = toFetch(*s->request, s->wantsOpaque);
    std::span<uint8_t> bytes;
    js::bytesOf(args[0], bytes);
    f.body = bytesText(bytes);
    s->send(f);
    return {};
  }, [](VM&, Args& args) -> Value {
    static_cast<Sending*>(captured(args, 0).asCell())->fail(args[0]);
    return {};
  }, {sending});
}
}  // namespace

Value WindowOrWorker_fetch(Context& c, EventTarget&, Value input, Value init) { return fetchRequest(c, input, init, false); }

Value fetchRequest(Context& c, Value input, Value init, bool isForCache) {
  VM& vm = c.vm();
  TRY(Request* request, Request_new(c, input, init));
  // A service worker learns of the no-cors answers of other origins as an opaque response, which it keeps as it is.
  const bool wantsOpaque = isForCache || (c.isServiceWorker() && request->mode == "no-cors");
  PromiseObject* p = newPromise(vm);
  // What is still to be sent is not needed then.
  const auto drop = [&c, request] {
    if (request->stream) request->stream->controller->error(c, request->signal->reason);
  };
  if (request->signal->isAborted) {
    rejectPromise(vm, p, request->signal->reason);
    if (request->stream) cancelReadable(c, *request->stream, request->signal->reason)->isHandled = true;
    return p;
  }
  const auto l = std::make_shared<Loading>(vm, p);
  if (request->isKeptAlive && request->hasBody) {
    if (*c.keptAlive + request->body.size() > kMaxKeptAlive) {
      rejectPromise(vm, p, failed(c, "too much is to be sent after the page has gone"));
      return p;
    }
    l->count(c.keptAlive, request->body.size());
  }
  request->isUsed = request->hasBody;
  if (request->url.starts_with("blob:")) {
    const Blob* const blob = c.client().allowsConnection(request->url) && request->method == "GET" ? request->blob : nullptr;
    if (!blob) {
      rejectPromise(vm, p, failed(c, "there is nothing at this URL"));
      return p;
    }
    const Body b{blob->content, "", nullptr};
    Response* r = makeResponse(c, &b, {});
    r->headers->list.push_back({"content-type", blob->type});
    r->url = request->url;
    r->statusText = "OK";
    r->type = "basic";
    r->headers->list.push_back({"content-length", std::to_string(b.bytes.size())});
    r->headers->guard = Headers::Guard::Immutable;
    resolvePromise(vm, p, r);
    return p;
  }
  FetchHandler h;
  const bool isHead = request->method == "HEAD";
  // The URL of an opaqueredirect response is that of the request, without its fragment.
  const std::string requestUrl = request->url.substr(0, request->url.find('#'));
  h.onStart = [&c, l, isHead, requestUrl](const ResponseHead& head) {
    // An opaque response, and one that is an opaqueredirect, hide everything from the script.
    const std::string type = head.isDefault ? "default" : head.isOpaque ? "opaque" : head.status == 0 ? "opaqueredirect" : head.isCors ? "cors" : "basic";
    const bool isHidden = type == "opaque" || type == "opaqueredirect";
    Response* r = makeResponse(c, nullptr, {});
    r->type = type;
    r->url = type == "opaqueredirect" ? requestUrl : isHidden ? "" : head.url;
    r->status = isHidden ? 0 : static_cast<uint32_t>(head.status);
    r->statusText = isHidden ? "" : head.statusText;
    r->isRedirected = !isHidden && head.isRedirected;
    if (isHidden) {
      auto held = std::make_shared<OpaqueHold>();
      held->url = head.url;
      held->status = static_cast<uint32_t>(head.status);
      held->statusText = head.statusText;
      held->isRedirected = head.isRedirected;
      held->location = head.location;
      for (const HttpHeader& one : head.headers) held->headers.push_back({toAsciiLower(one.name), one.value});
      if (!isHead && !hasNoBodyStatus(held->status) && held->status != 0) {
        // Its body is a stream, as any other, but none of it is seen by the script.
        held->stream = held->source = makeByteStream(c, {}, {});
      }
      r->hidden = held;
    } else {
      for (const HttpHeader& one : head.headers) r->headers->list.push_back({toAsciiLower(one.name), one.value});
    }
    r->headers->guard = Headers::Guard::Immutable;
    r->isLoading = true;
    r->fetch = l->fetch;
    r->hasBody = !isHidden && !isHead && !hasNoBodyStatus(r->status) && r->status != 0;
    l->response.reset(r);
    resolvePromise(c.vm(), l->promise.get(), r);
  };
  h.onData = [&c, l](std::span<const uint8_t> data) {
    Response& r = *l->response.get();
    const ReadableStream* const held = r.hidden ? r.hidden->source : nullptr;
    if (r.hidden && !held) return;
    if (!held && !r.hasBody) return;
    const auto* const bytes = held ? static_cast<ByteController*>(held->controller) : r.source ? static_cast<ByteController*>(r.source->controller) : nullptr;
    if ((bytes ? bytes->queued : r.body.size()) + data.size() > kMaxBody) {
      c.cancelFetch(l->fetch);
      return fail(c, *l, failed(c, "the response is too large"));
    }
    const std::string_view piece(reinterpret_cast<const char*>(data.data()), data.size());
    if (held) {
      ReadableStreamController* const k = held->controller;
      static_cast<ByteController*>(k)->enqueueBytes(c, piece);
      if (c.vm().hasException()) k->error(c, c.vm().takeException());
      return;
    }
    const Content more{std::string(piece)};
    withCopies(r, [&](Response& one) {
      if (!one.source) return one.body.append(more);
      ReadableStreamController* const k = one.source->controller;
      static_cast<ByteController*>(k)->enqueueBytes(c, piece);
      if (c.vm().hasException()) k->error(c, c.vm().takeException());
    });
  };
  h.onEnd = [&c, l](const std::string& error) {
    if (!error.empty() || !l->response.get()) return fail(c, *l, failed(c, error));
    withCopies(*l->response.get(), [&](Response& one) { finishBody(c, one, {}); });
  };
  h = checked(request->integrity, std::move(h));
  if (request->stream) {
    // All of it is needed before anything can be sent.
    const auto shared = std::make_shared<FetchHandler>(std::move(h));
    thenAll(c, *request, wantsOpaque, [&c, l, shared](const FetchRequest& f) {
      if (!l->hasFailed) l->fetch = c.fetch(f, *shared);
    }, [&c, l](Value error) { fail(c, *l, error); });
  } else {
    l->fetch = c.fetch(toFetch(*request, wantsOpaque), std::move(h));
  }
  request->signal->algorithms.push_back({request, [&c, drop, weak = std::weak_ptr<Loading>(l), signal = request->signal] {
    const auto still = weak.lock();
    if (!still) return;
    c.cancelFetch(still->fetch);
    drop();
    fail(c, *still, signal->reason);
  }});
  return p;
}

// ---- Blob and File ----

namespace {

// With \n for all kinds of ends of lines.
std::string withNewlines(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n') continue;
    out += s[i] == '\r' ? '\n' : s[i];
  }
  return out;
}

struct BlobPart {
  std::string bytes;
  bool isText = false;
  const Blob* blob = nullptr;  // instead of the bytes
};
Content joined(const std::vector<BlobPart>& parts, bool isNative) {
  Content all;
  std::string between;
  for (const BlobPart& p : parts) {
    if (p.blob) {
      all.append(std::exchange(between, {}));
      all.append(p.blob->content);
    } else {
      between += p.isText && isNative ? withNewlines(p.bytes) : p.bytes;
    }
  }
  all.append(std::move(between));
  return all;
}
// Returns false after an exception.
bool readParts(Context& c, Value parts, std::vector<BlobPart>& out, ValueList& kept) {
  size_t size = 0;
  if (parts.isUndefined()) return true;
  if (!parts.isObject()) return typeError(c, "the parts must be in a list"), false;
  return iterate(c.vm(), parts, [&](Value v) {
    std::span<uint8_t> bytes;
    if (const auto* b = objectOf<Blob>(c, v, Id::Blob)) {
      out.push_back({.bytes = {}, .blob = b});
      kept.push(v);
    } else if (js::bytesOf(v, bytes)) {
      out.push_back({bytesText(bytes), false});
    } else {
      out.push_back({toText(c.vm(), v), true});
    }
    size += out.back().bytes.size();
    if (!c.vm().hasException() && size > kMaxBody) c.vm().throwRangeError("this is too large");
    return !c.vm().hasException();
  });
}

std::string cleanType(const std::string& s) {
  return std::any_of(s.begin(), s.end(), [](char ch) { return ch < 0x20 || ch > 0x7E; }) ? "" : toAsciiLower(s);
}
// Whether ends of lines are to be as on this system.
bool hasNativeEndings(Context& c, Value options) {
  VM& vm = c.vm();
  if (!isDictionary(vm, options, "the options")) return false;
  std::string word;
  return takeWord(c, options, "endings", {"transparent", "native"}, word) && word == "native";
}
std::string blobType(Context& c, Value options) {
  VM& vm = c.vm();
  TRY(const Value type, member(vm, options, "type"));
  if (type.isUndefined()) return "";
  TRY(const std::string s, toText(vm, type));
  return cleanType(s);
}

template <typename Make>
Value soon(Context& c, const Blob& b, Make make) {
  VM& vm = c.vm();
  PromiseObject* const p = newPromise(vm);
  const auto all = readAll(c, b.content);
  const Value v = all ? Value(make(*all)) : Value();
  if (vm.hasException()) {
    if (!vm.isTerminating()) rejectPromise(vm, p, vm.takeException());
  } else {
    resolvePromise(vm, p, v);
  }
  return p;
}

}  // namespace

Blob* Blob_new(Context& c, Value parts, Value options) {
  VM& vm = c.vm();
  std::vector<BlobPart> all;
  ValueList kept(vm);
  if (!readParts(c, parts, all, kept)) return nullptr;
  TRY(const bool isNative, hasNativeEndings(c, options));
  TRY(std::string type, blobType(c, options));
  return c.make<Blob>(Id::Blob, joined(all, isNative), std::move(type));
}
double Blob_size(Context&, Blob& self) { return static_cast<double>(self.content.size()); }
std::string Blob_type(Context&, Blob& self) { return self.type; }
Blob* Blob_slice(Context& c, Blob& self, const std::optional<double>& start, const std::optional<double>& end, const std::string& type) {
  const auto size = static_cast<double>(self.content.size());
  const auto place = [&](const std::optional<double>& d, double other) {
    const double at = d.value_or(other);
    return static_cast<uint64_t>(at < 0 ? std::max(size + at, 0.0) : std::min(at, size));
  };
  const uint64_t from = place(start, 0), to = std::max(from, place(end, size));
  return c.make<Blob>(Id::Blob, self.content.slice(from, to - from), cleanType(type));
}
namespace {
class BlobReading final : public Cell {
 public:
  explicit BlobReading(Content b) : Cell(CellKind::Other), content(std::move(b)) {}
  const Content content;
  uint64_t at = 0;
};
}  // namespace
ReadableStream* Blob_stream(Context& c, Blob& self) {
  if (self.content.empty()) {
    ReadableStream* s = makeByteStream(c, {}, {});
    finishBytes(c, *s);
    return s;
  }
  const Value reading = Value::cell(c.vm().heap().make<BlobReading>(self.content));
  return makeByteStream(c, native(c, [](VM& vm, Args& args) -> Value {
    Context& cc = Context::of(vm);
    auto* r = static_cast<BlobReading*>(captured(args, 0).asCell());
    auto* b = static_cast<ByteController*>(args[0].asObject());
    std::string piece(static_cast<size_t>(std::min<uint64_t>(r->content.size() - r->at, 65536)), '\0');
    if (!r->content.read(r->at, piece)) return b->error(cc, unreadable(cc)), Value();
    r->at += piece.size();
    b->enqueueBytes(cc, piece);
    if (!vm.hasException() && r->at == r->content.size()) finishBytes(cc, *b->stream);
    return {};
  }, {reading}), {});
}
Value Blob_text(Context& c, Blob& self) {
  return soon(c, self, [&](const std::string& all) { return c.vm().string(std::string(withoutBom(all))); });
}
ReadableStream* Blob_textStream(Context& c, Blob& self) {
  ReadableStream* const s = Blob_stream(c, self);
  return decodedText(c, *s);
}
Value Blob_arrayBuffer(Context& c, Blob& self) { return soon(c, self, [&](const std::string& all) { return bufferFrom(c, all); }); }
Value Blob_bytes(Context& c, Blob& self) { return soon(c, self, [&](const std::string& all) { return bytesArray(c, all); }); }

Blob* File_new(Context& c, Value parts, const std::string& name, Value options) {
  VM& vm = c.vm();
  std::vector<BlobPart> all;
  ValueList kept(vm);
  if (!readParts(c, parts, all, kept)) return nullptr;
  TRY(const bool isNative, hasNativeEndings(c, options));
  TRY(std::string type, blobType(c, options));
  TRY(const Value modified, member(vm, options, "lastModified"));
  Blob* b = makeFile(c, joined(all, isNative), std::move(type), name);
  if (!modified.isUndefined()) {
    TRY(b->lastModified, toLongLong(vm, modified));
  }
  return b;
}
std::string File_name(Context&, Blob& self) { return self.name; }
double File_lastModified(Context&, Blob& self) { return self.lastModified; }

// ---- FormData ----

namespace {
Value entryValue(Context& c, Value v, const std::optional<std::string>& fileName) {
  VM& vm = c.vm();
  auto* b = objectOf<Blob>(c, v, Id::Blob);
  if (!b) {
    if (fileName) return vm.throwTypeError("only a Blob can have the name of a file");
    // As valid UTF-16.
    TRY(const std::string s, toText(vm, v));
    return vm.string(s);
  }
  if (b->isA(Id::File) && !fileName) return b;
  return makeFile(c, b->content, b->type, fileName.value_or("blob"));
}
}  // namespace

FormData* FormData_new(Context& c, dom::Element* form, dom::Element* submitter) {
  auto* f = c.make<FormData>(Id::FormData);
  if (!form) return f;
  if (!form->isHtml("form")) return typeError(c, "this is no form"), nullptr;
  if (submitter && !dom::isSubmitButton(*submitter)) return typeError(c, "this is no button that submits"), nullptr;
  if (submitter && dom::formOwner(*submitter) != form) return c.throwDom("NotFoundError", "the button belongs to another form");
  for (dom::FormEntry& e : dom::entriesOf(*form, submitter)) {
    f->entries.emplace_back(e.name, e.isFile ? Value(makeFile(c, e.content, e.fileType, e.fileName)) : Value(c.vm().string(e.value)));
  }
  return f;
}
void FormData_append(Context& c, FormData& self, const std::string& name, Value value, const std::optional<std::string>& fileName) {
  const Value v = entryValue(c, value, fileName);
  if (!c.vm().hasException()) self.entries.emplace_back(name, v);
}
void FormData_delete(Context&, FormData& self, const std::string& name) {
  std::erase_if(self.entries, [&](const auto& e) { return e.first == name; });
}
Value FormData_get(Context&, FormData& self, const std::string& name) {
  for (const auto& [n, v] : self.entries) {
    if (n == name) return v;
  }
  return Value::null();
}
Value FormData_getAll(Context& c, FormData& self, const std::string& name) {
  Array* a = c.vm().array();
  for (const auto& [n, v] : self.entries) {
    if (n == name) a->push(v);
  }
  return a;
}
bool FormData_has(Context&, FormData& self, const std::string& name) {
  return std::any_of(self.entries.begin(), self.entries.end(), [&](const auto& e) { return e.first == name; });
}
void FormData_set(Context& c, FormData& self, const std::string& name, Value value, const std::optional<std::string>& fileName) {
  const Value v = entryValue(c, value, fileName);
  if (c.vm().hasException()) return;
  bool isFirst = true;
  std::erase_if(self.entries, [&](auto& e) {
    if (e.first != name) return false;
    if (!std::exchange(isFirst, false)) return true;
    e.second = v;
    return false;
  });
  if (isFirst) self.entries.emplace_back(name, v);
}
void FormData_pairs(Context& c, FormData& self, ValueList& keys, ValueList& values) {
  for (const auto& [n, v] : self.entries) {
    keys.push(c.vm().string(n));
    values.push(v);
  }
}

// ---- FileReader ----

namespace {

void tell(Context& c, FileReader& r, const char* type, size_t size, bool isDone) {
  const Value n = Value::number(static_cast<double>(size));
  c.dispatch(*c.event(Id::ProgressEvent, type, false, false, {{"lengthComputable", isDone}, {"loaded", isDone ? n : Value(0)}, {"total", isDone ? n : Value(0)}}), r);
}

// `make` gives the result. All of the file is in memory, so there is only one step.
void read(Context& c, FileReader& self, const Blob& blob, std::function<Value(Context&, const std::string&)> make) {
  if (self.state == FileReader::kLoading) return domError(c, "InvalidStateError", "it is reading already");
  self.state = FileReader::kLoading;
  self.result = self.error = Value::null();
  const uint32_t run = ++self.run;
  const auto r = std::make_shared<Handle<FileReader>>(c.vm(), &self);
  c.post([&c, r, run, content = blob.content, make = std::move(make)] {
    FileReader& reader = *r->get();
    if (reader.run != run) return;
    tell(c, reader, "loadstart", 0, false);
    c.post([&c, r, run, content, make] {
      FileReader& me = *r->get();
      if (me.run != run) return;
      const auto bytes = readAll(c, content);
      if (!bytes) {
        me.state = FileReader::kDone;
        me.error = c.vm().takeException();
        tell(c, me, "error", 0, false);
        if (me.state != FileReader::kLoading) tell(c, me, "loadend", 0, false);
        return;
      }
      if (!bytes->empty()) tell(c, me, "progress", bytes->size(), true);
      if (me.run != run) return;
      me.state = FileReader::kDone;
      me.result = make(c, *bytes);
      if (c.vm().hasException()) {
        c.vm().takeException();
        me.result = Value::null();
      }
      tell(c, me, "load", bytes->size(), true);
      if (me.state != FileReader::kLoading) tell(c, me, "loadend", bytes->size(), true);
    });
  });
}

}  // namespace

// The same for those who can wait, although there is nothing to wait for.
Plain* FileReaderSync_new(Context& c) { return c.make<Plain>(Id::FileReaderSync); }
Value FileReaderSync_readAsArrayBuffer(Context& c, Plain&, Blob* blob) {
  const auto all = readAll(c, blob->content);
  return all ? Value(bufferFrom(c, *all)) : Value();
}
std::string FileReaderSync_readAsBinaryString(Context& c, Plain&, Blob* blob) {
  const auto all = readAll(c, blob->content);
  return all ? Chars(all->data(), static_cast<uint32_t>(all->size()), false).toUtf8() : "";
}
std::string FileReaderSync_readAsText(Context& c, Plain&, Blob* blob, const std::optional<std::string>& encoding) {
  const std::string label = encoding.value_or("");
  const auto all = readAll(c, blob->content);
  if (!all) return "";
  return html::decodeText(asBytes(*all), html::encodingFromLabel(label) ? label : parameter(blob->type, "charset").value_or(""));
}
std::string FileReaderSync_readAsDataURL(Context& c, Plain&, Blob* blob) {
  const auto all = readAll(c, blob->content);
  if (!all) return "";
  return "data:" + (blob->type.empty() ? "application/octet-stream" : blob->type) + ";base64," + encodeBase64(*all);
}

FileReader* FileReader_new(Context& c) { return c.make<FileReader>(Id::FileReader); }
void FileReader_readAsArrayBuffer(Context& c, FileReader& self, Blob* blob) {
  read(c, self, *blob, [](Context& x, const std::string& b) -> Value { return bufferFrom(x, b); });
}
void FileReader_readAsBinaryString(Context& c, FileReader& self, Blob* blob) {
  read(c, self, *blob, [](Context& x, const std::string& b) -> Value { return x.vm().string(Chars(b.data(), static_cast<uint32_t>(b.size()), false)); });
}
void FileReader_readAsText(Context& c, FileReader& self, Blob* blob, const std::optional<std::string>& encoding) {
  read(c, self, *blob, [label = encoding.value_or(""), type = parameter(blob->type, "charset").value_or("")](Context& x, const std::string& b) -> Value {
    const bool isKnown = html::encodingFromLabel(label).has_value();
    return x.vm().string(html::decodeText({reinterpret_cast<const uint8_t*>(b.data()), b.size()}, isKnown ? label : type));
  });
}
void FileReader_readAsDataURL(Context& c, FileReader& self, Blob* blob) {
  read(c, self, *blob, [type = blob->type](Context& x, const std::string& b) -> Value {
    return x.vm().string("data:" + (type.empty() ? "application/octet-stream" : type) + ";base64," + encodeBase64(b));
  });
}
void FileReader_abort(Context& c, FileReader& self) {
  self.result = Value::null();
  if (self.state != FileReader::kLoading) return;
  self.state = FileReader::kDone;
  ++self.run;
  tell(c, self, "abort", 0, false);
  if (self.state != FileReader::kLoading) tell(c, self, "loadend", 0, false);
}
uint32_t FileReader_readyState(Context&, FileReader& self) { return self.state; }
Value FileReader_result(Context&, FileReader& self) { return self.result; }
Value FileReader_error(Context&, FileReader& self) { return self.error; }

// ---- Beacons ----

bool Navigator_sendBeacon(Context& c, Plain&, const std::string& address, Value data) {
  const auto url = c.resolve(address);
  if (!url || !url->isHttp()) return c.vm().throwTypeError("'" + address + "' is no address for a beacon"), false;
  FetchRequest request{.method = "POST", .url = url->href(), .mode = FetchRequest::Mode::NoCors, .credentials = FetchRequest::Credentials::Include, .isKeptAlive = true};
  if (!data.isNullish()) {
    Body b;
    if (!extractBody(c, data, b)) return false;
    if (b.stream) return typeError(c, "a stream cannot be sent like this"), false;
    if (*c.keptAlive + b.bytes.size() > kMaxKeptAlive) return false;
    request.body = std::move(b.bytes);
    request.hasBody = true;
    if (!b.type.empty()) {
      const std::string kind = toAsciiLower(b.type.substr(0, b.type.find(';')));
      // The others are not for a server that has not agreed.
      if (kind != "text/plain" && kind != "application/x-www-form-urlencoded" && kind != "multipart/form-data") request.mode = FetchRequest::Mode::Cors;
      request.headers.push_back({"content-type", b.type});
    }
  }
  const size_t n = request.body.size();
  *c.keptAlive += n;
  c.fetch(std::move(request), {.onStart = [](const ResponseHead&) {}, .onData = [](std::span<const uint8_t>) {}, .onEnd = [n, total = c.keptAlive](const std::string&) { *total -= n; }});
  return true;
}

// ---- XMLHttpRequest ----

void Xhr::trace(Tracer& t) {
  EventTarget::trace(t);
  t.visit(upload);
  t.visit(response);
}

namespace {

enum : uint32_t { kUnsent, kOpened, kHeaders, kLoading, kDone };

void progress(Context& c, EventTarget& target, const char* type, double loaded, double total) {
  c.dispatch(*c.event(Id::ProgressEvent, type, false, false,
                      {{"lengthComputable", total > 0}, {"loaded", Value::number(loaded)}, {"total", Value::number(total)}}),
             target);
}
double totalOf(const Xhr& x) {
  // The length on the wire says nothing if it is compressed.
  if (headerValue(x.head.headers, "content-encoding")) return 0;
  return dom::parseNumber(headerValue(x.head.headers, "content-length").value_or("")).value_or(0);
}
void setState(Context& c, Xhr& x, uint32_t state) {
  x.state = state;
  c.fire(x, "readystatechange");
}
// After an error, a timeout or abort().
void endBadly(Context& c, Xhr& x, const char* type) {
  const uint32_t run = x.run;
  x.isSent = false;
  x.error = type;
  x.body.clear();
  x.head = {};
  setState(c, x, kDone);
  if (x.run != run) return;
  if (!std::exchange(x.isUploaded, true)) {
    progress(c, *x.upload, type, 0, 0);
    progress(c, *x.upload, "loadend", 0, 0);
  }
  if (x.run != run) return;
  progress(c, x, type, 0, 0);
  if (x.run == run) progress(c, x, "loadend", 0, 0);
}

std::string mimeOf(const Xhr& x) { return x.overrideType.empty() ? headerValue(x.head.headers, "content-type").value_or("text/xml") : x.overrideType; }
std::string textOf(const Xhr& x) { return html::decodeText(asBytes(x.body), parameter(mimeOf(x), "charset").value_or("")); }

// Null if there is none.
dom::Document* documentOf(Context& c, const Xhr& x) {
  if (c.isWorker()) return nullptr;
  std::string type = toAsciiLower(mimeOf(x));
  type.erase(std::min(type.find(';'), type.size()));
  while (type.ends_with(' ')) type.pop_back();
  const bool isHtml = type == "text/html";
  if (x.body.empty() || (isHtml ? x.responseType.empty() : type != "text/xml" && type != "application/xml" && !type.ends_with("+xml"))) return nullptr;
  dom::Document& d = c.createDocument();
  d.url = x.head.url;
  d.contentType = type;
  if (!isHtml) return html::parseXml(d, textOf(x)) ? nullptr : &d;
  html::Parser parser(d);
  parser.write(textOf(x));
  parser.finish();
  for (dom::Node* n = &d; n; n = n->next(&d)) {
    if (dom::Element* e = dom::asElement(n)) e->isAlreadyStarted = true;
  }
  return &d;
}

}  // namespace

Xhr* XMLHttpRequest_new(Context& c) {
  auto* x = c.make<Xhr>(Id::XMLHttpRequest);
  x->upload = c.make<XhrUpload>(Id::XMLHttpRequestUpload);
  return x;
}
uint32_t XMLHttpRequest_readyState(Context&, Xhr& self) { return self.state; }
void XMLHttpRequest_open(Context& c, Xhr& self, const std::string& method, const std::string& url, bool async, const std::optional<std::string>&,
                         const std::optional<std::string>&) {
  std::string m = method;
  if (!isHttpToken(m)) return domError(c, "SyntaxError", "'" + m + "' is no valid method");
  if (!isAllowedMethod(m)) return domError(c, "SecurityError", "'" + m + "' is no method that can be used");
  const auto u = c.resolve(url);
  if (!u) return domError(c, "SyntaxError", "'" + url + "' is no valid URL");
  // They would stop the whole page.
  if (!async && !c.isWorker()) return domError(c, "InvalidAccessError", "requests that block the page are not supported");
  self.isSync = !async;
  if (self.isSent) c.cancelFetch(self.fetch);
  ++self.run;
  self.isSent = false;
  self.request = {};
  self.request.method = m;
  self.request.url = u->href(false);
  self.head = {};
  self.body.clear();
  self.error.clear();
  self.response = Value::empty();
  if (self.state != kOpened) setState(c, self, kOpened);
}
void XMLHttpRequest_setRequestHeader(Context& c, Xhr& self, const std::string& name, const std::string& value) {
  if (self.state != kOpened || self.isSent) return domError(c, "InvalidStateError", "the request is not open");
  const std::string v(trimHttpSpace(value));
  if (!isHttpToken(name) || v.find_first_of(std::string_view("\0\r\n", 3)) != std::string::npos) {
    return domError(c, "SyntaxError", "the header is not valid");
  }
  const std::string n = toAsciiLower(name);
  if (isForbidden(n)) return;
  for (HttpHeader& h : self.request.headers) {
    if (h.name == n) {
      h.value += ", " + v;
      return;
    }
  }
  self.request.headers.push_back({n, v});
}
uint32_t XMLHttpRequest_timeout(Context&, Xhr& self) { return self.timeout; }
void XMLHttpRequest_set_timeout(Context&, Xhr& self, uint32_t value) { self.timeout = value; }
bool XMLHttpRequest_withCredentials(Context&, Xhr& self) { return self.isWithCredentials; }
void XMLHttpRequest_set_withCredentials(Context& c, Xhr& self, bool value) {
  if (self.isSent || self.state > kOpened) return domError(c, "InvalidStateError", "the request was sent already");
  self.isWithCredentials = value;
}
XhrUpload* XMLHttpRequest_upload(Context&, Xhr& self) { return self.upload; }
void XMLHttpRequest_send(Context& c, Xhr& self, Value body) {
  if (self.state != kOpened || self.isSent) return domError(c, "InvalidStateError", "the request is not open");
  if (!body.isNullish() && self.request.method != "GET" && self.request.method != "HEAD") {
    Body b;
    if (!extractBody(c, body, b)) return;
    self.request.body = std::move(b.bytes);
    self.request.hasBody = true;
    if (!b.type.empty() && !headerValue(self.request.headers, "content-type")) self.request.headers.push_back({"content-type", b.type});
  }
  self.isSent = true;
  self.isUploaded = !self.request.hasBody;
  self.request.wantsProgress = self.request.hasBody && !self.upload->listeners.empty();
  self.error.clear();
  const uint32_t run = self.run;
  self.request.credentials = self.isWithCredentials ? FetchRequest::Credentials::Include : FetchRequest::Credentials::SameOrigin;
  if (self.isSync) {
    FetchResult r = c.client().fetchNow(self.request);
    self.isSent = false;
    self.state = kDone;
    if (!r.error.empty()) {
      self.error = "error";
      return domError(c, "NetworkError", "the request has failed: " + r.error);
    }
    self.head = std::move(r.head);
    self.body = std::move(r.body);
    c.fire(self, "readystatechange");
    const auto size = static_cast<double>(self.body.size());
    if (self.run == run) progress(c, self, "load", size, totalOf(self));
    if (self.run == run) progress(c, self, "loadend", size, totalOf(self));
    return;
  }
  const auto sent = static_cast<double>(self.request.body.size());
  progress(c, self, "loadstart", 0, 0);
  if (self.request.hasBody && self.run == run) progress(c, *self.upload, "loadstart", 0, sent);
  if (self.run != run || !self.isSent) return;
  const auto x = std::make_shared<Handle<Xhr>>(c.vm(), &self);
  const auto isCurrent = [x, run] { return x->get()->run == run && x->get()->isSent; };
  FetchHandler h;
  const auto finishUpload = [&c, isCurrent, sent](Xhr& xhr) {
    if (!isCurrent() || std::exchange(xhr.isUploaded, true)) return;
    for (const char* type : {"progress", "load", "loadend"}) {
      if (isCurrent()) progress(c, *xhr.upload, type, sent, sent);
    }
  };
  h.onSent = [&c, x, isCurrent, sent, finishUpload](uint64_t bytes) {
    Xhr& xhr = *x->get();
    const auto now = static_cast<double>(bytes);
    if (now >= sent) return finishUpload(xhr);
    if (isCurrent() && !xhr.isUploaded) progress(c, *xhr.upload, "progress", now, sent);
  };
  h.onStart = [&c, x, isCurrent, finishUpload](const ResponseHead& head) {
    Xhr& xhr = *x->get();
    finishUpload(xhr);
    if (!isCurrent()) return;
    xhr.head = head;
    setState(c, xhr, kHeaders);
  };
  h.onData = [&c, x, isCurrent](std::span<const uint8_t> data) {
    Xhr& xhr = *x->get();
    if (!isCurrent()) return;
    if (xhr.body.size() + data.size() > kMaxBody) {
      c.cancelFetch(xhr.fetch);
      return endBadly(c, xhr, "error");
    }
    xhr.body.append(reinterpret_cast<const char*>(data.data()), data.size());
    if (xhr.state == kLoading && c.now() - xhr.lastProgress < 50) return;
    xhr.lastProgress = c.now();
    setState(c, xhr, kLoading);
    if (isCurrent()) progress(c, xhr, "progress", static_cast<double>(xhr.body.size()), totalOf(xhr));
  };
  h.onEnd = [&c, x, isCurrent](const std::string& error) {
    Xhr& xhr = *x->get();
    if (!isCurrent()) return;
    if (!error.empty()) return endBadly(c, xhr, "error");
    const auto size = static_cast<double>(xhr.body.size());
    progress(c, xhr, "progress", size, totalOf(xhr));
    if (!isCurrent()) return;
    xhr.isSent = false;
    const uint32_t now = xhr.run;
    setState(c, xhr, kDone);
    if (xhr.run == now) progress(c, xhr, "load", size, totalOf(xhr));
    if (xhr.run == now) progress(c, xhr, "loadend", size, totalOf(xhr));
  };
  self.fetch = c.fetch(self.request, std::move(h));
  if (self.timeout == 0) return;
  c.postAfter(std::chrono::milliseconds(self.timeout), [&c, x, isCurrent] {
    if (!isCurrent()) return;
    c.cancelFetch(x->get()->fetch);
    endBadly(c, *x->get(), "timeout");
  });
}
void XMLHttpRequest_abort(Context& c, Xhr& self) {
  if (self.isSent) {
    c.cancelFetch(self.fetch);
    endBadly(c, self, "abort");
  }
  if (self.state == kDone) self.state = kUnsent;
}
std::string XMLHttpRequest_responseURL(Context&, Xhr& self) { return self.head.url.substr(0, self.head.url.find('#')); }
uint32_t XMLHttpRequest_status(Context&, Xhr& self) { return static_cast<uint32_t>(self.head.status); }
std::string XMLHttpRequest_statusText(Context&, Xhr& self) { return self.head.statusText; }
std::optional<std::string> XMLHttpRequest_getResponseHeader(Context&, Xhr& self, const std::string& name) { return headerValue(self.head.headers, name); }
std::string XMLHttpRequest_getAllResponseHeaders(Context&, Xhr& self) {
  std::vector<std::string> names;
  for (const HttpHeader& h : self.head.headers) names.push_back(toAsciiLower(h.name));
  std::sort(names.begin(), names.end());
  names.erase(std::unique(names.begin(), names.end()), names.end());
  std::string out;
  for (const std::string& n : names) out += n + ": " + *headerValue(self.head.headers, n) + "\r\n";
  return out;
}
void XMLHttpRequest_overrideMimeType(Context& c, Xhr& self, const std::string& type) {
  if (self.state >= kLoading) return domError(c, "InvalidStateError", "the response is there already");
  self.overrideType = type;
}
std::string XMLHttpRequest_responseType(Context&, Xhr& self) { return self.responseType; }
void XMLHttpRequest_set_responseType(Context& c, Xhr& self, const std::string& value) {
  if (self.state >= kLoading) return domError(c, "InvalidStateError", "the response is there already");
  for (const char* known : {"", "arraybuffer", "blob", "document", "json", "text"}) {
    if (value == known && !(c.isWorker() && value == "document")) self.responseType = value;
  }
}
Value XMLHttpRequest_response(Context& c, Xhr& self) {
  if (self.responseType.empty() || self.responseType == "text") return c.vm().string(self.state < kLoading ? "" : textOf(self));
  if (self.state != kDone || !self.error.empty()) return Value::null();
  if (!self.response.isEmpty() && !self.response.isUndefined()) return self.response;
  if (self.responseType == "arraybuffer") {
    self.response = bufferFrom(c, self.body);
  } else if (self.responseType == "blob") {
    self.response = c.make<Blob>(Id::Blob, self.body, mimeOf(self));
  } else if (self.responseType == "json") {
    self.response = c.parseJson(std::string(withoutBom(self.body)));
    if (c.vm().hasException() && !c.vm().isTerminating()) {
      c.vm().takeException();
      self.response = Value::null();
    }
  } else {
    dom::Document* const d = documentOf(c, self);
    self.response = d ? toJs(c, d) : Value::null();
  }
  return self.response;
}
std::string XMLHttpRequest_responseText(Context& c, Xhr& self) {
  if (!self.responseType.empty() && self.responseType != "text") return c.throwDom("InvalidStateError", "the response is no text");
  return self.state < kLoading ? "" : textOf(self);
}
dom::Document* XMLHttpRequest_responseXML(Context& c, Xhr& self) {
  if (!self.responseType.empty() && self.responseType != "document") return c.throwDom("InvalidStateError", "the response is no document");
  if (self.state != kDone || !self.error.empty()) return nullptr;
  if (self.response.isEmpty() || self.response.isUndefined()) {
    dom::Document* const d = documentOf(c, self);
    self.response = d ? toJs(c, d) : Value::null();
  }
  return objectOf<dom::Document>(c, self.response, Id::Document);
}

// ---- Text as bytes ----

Plain* TextEncoder_new(Context& c) { return c.make<Plain>(Id::TextEncoder); }
std::string TextEncoder_encoding(Context&, Plain&) { return "utf-8"; }
Value TextEncoder_encode(Context& c, Plain&, const std::string& text) { return bytesArray(c, text); }
Value TextEncoder_encodeInto(Context& c, Plain&, const std::string& text, Value into) {
  VM& vm = c.vm();
  const auto* t = as<TypedArray>(into);
  if (!t || t->type != ElementType::Uint8) return vm.throwTypeError("this is no Uint8Array");
  size_t n = std::min(t->length(), text.size());
  while (n > 0 && n < text.size() && (static_cast<uint8_t>(text[n]) & 0xC0) == 0x80) --n;
  if (n > 0) std::memcpy(t->data(), text.data(), n);
  Object* o = vm.object();
  put(c, o, "read", Value::number(utf16Length(std::string_view(text).substr(0, n))));
  put(c, o, "written", Value::number(n));
  return o;
}

TextDecoder::TextDecoder(Shape* shape, Id i, std::string n, bool f, bool b)
    : Wrapper(shape, i), name(std::move(n)), encoding(toAsciiLower(name)), isFatal(f), ignoresBom(b) {
  restart();
}
TextDecoder* TextDecoder_new(Context& c, const std::string& label, Value options) {
  VM& vm = c.vm();
  const auto encoding = html::encodingFromLabel(label);
  if (!encoding || *encoding == "replacement") return vm.throwRangeError("'" + label + "' is no known encoding");
  TRY(const Value fatal, member(vm, options, "fatal"));
  TRY(const Value ignore, member(vm, options, "ignoreBOM"));
  return c.make<TextDecoder>(Id::TextDecoder, *encoding, toBoolean(fatal), toBoolean(ignore));
}
std::string TextDecoder_encoding(Context&, TextDecoder& self) { return self.encoding; }
bool TextDecoder_fatal(Context&, TextDecoder& self) { return self.isFatal; }
bool TextDecoder_ignoreBOM(Context&, TextDecoder& self) { return self.ignoresBom; }
std::string TextDecoder_decode(Context& c, TextDecoder& self, Value input, Value options) {
  VM& vm = c.vm();
  std::span<uint8_t> bytes;
  if (!input.isUndefined() && !js::bytesOf(input, bytes)) return vm.throwTypeError("the input is no buffer");
  TRY(const Value stream, member(vm, options, "stream"));
  bytes = {};
  js::bytesOf(input, bytes);  // may have changed
  const std::string given = bytesText(bytes);
  std::string out;
  bool isValid = self.decoder->write(asBytes(given), out);
  if (!toBoolean(stream)) {
    isValid = isValid && self.decoder->finish(out);
    self.restart();
  }
  if (!isValid) {
    self.restart();
    return vm.throwTypeError("the bytes are not valid");
  }
  return out;
}

}  // namespace twb::bindings
