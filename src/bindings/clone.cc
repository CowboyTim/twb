#include <cstring>
#include <unordered_map>

#include "bindings/canvas.h"
#include "bindings/glue.h"
#include "bindings/messages.h"
#include "bindings/streams.h"
#include "js/bigint.h"

// Copies of values as bytes. The first byte of each says what it is.
namespace twb::bindings {

using namespace js;

namespace {

bool isStream(Context& c, Value v) { return native(c, v, Id::ReadableStream) || native(c, v, Id::WritableStream) || native(c, v, Id::TransformStream); }

class Writer {
 public:
  // Without a place for the contents of files, these go between the rest.
  explicit Writer(Context& c, const ValueList* transfer = nullptr, std::vector<Content>* contents = nullptr)
      : c_(c), vm(c.vm()), transfer_(transfer), contents_(contents), seen_(c.vm()) {}

  bool write(Value v) {
    if (v.isUndefined()) return add('u');
    if (v.isNull()) return add('n');
    if (v.isBool()) return add(v.asBool() ? 't' : 'f');
    if (v.isNumber()) {
      add('d');
      raw(v.asNumber());
      return true;
    }
    if (v.isString()) {
      add('s');
      text(v.asString());
      return true;
    }
    if (v.isBigInt()) {
      add('b');
      bytes(v.asBigInt()->toString());
      return true;
    }
    if (!v.isObject()) return fail(v);
    if (!vm.checkStack()) return false;
    const auto known = numbers_.find(v.asObject());
    if (known != numbers_.end()) {
      add('r');
      raw(known->second);
      return true;
    }
    return object(v.asObject());
  }
  std::string take() { return std::move(out_); }

 private:
  bool fail(Value v) { return c_.throwDom("DataCloneError", inspect(c_, v) + " cannot be copied"), false; }
  bool add(char ch) {
    out_ += ch;
    return true;
  }
  template <typename T>
  void raw(T v) { out_.append(reinterpret_cast<const char*>(&v), sizeof v); }
  void bytes(std::string_view s) {
    raw(static_cast<uint64_t>(s.size()));
    out_ += s;
  }
  void text(const String* s) {
    const Chars ch = s->chars();
    raw(static_cast<uint8_t>(ch.isWide));
    bytes({static_cast<const char*>(ch.data), size_t{ch.size} * (ch.isWide ? 2 : 1)});
  }

  bool object(Object* o) {
    numbers_[o] = static_cast<uint32_t>(numbers_.size());
    seen_.push(o);
    switch (o->objectClass()) {
      case ObjectClass::Date:
        add('D');
        raw(*c_.timeOf(o));
        return true;
      case ObjectClass::RegExp:
        add('R');
        text(static_cast<RegExpObject*>(o)->source);
        text(static_cast<RegExpObject*>(o)->flagText);
        return true;
      case ObjectClass::Boolean:
      case ObjectClass::Number:
      case ObjectClass::String:
      case ObjectClass::BigInt:
        add('P');
        return write(static_cast<PrimitiveObject*>(o)->value);
      case ObjectClass::Map:
      case ObjectClass::Set: {
        // Getters that run meanwhile must not matter.
        ValueList list(vm);
        for (const auto& e : static_cast<MapObject*>(o)->table.entries) {
          if (e.key.isEmpty()) continue;
          list.push(e.key);
          if (o->objectClass() == ObjectClass::Map) list.push(e.value);
        }
        add(o->objectClass() == ObjectClass::Map ? 'M' : 'S');
        raw(static_cast<uint32_t>(list.size()));
        for (size_t i = 0; i < list.size(); ++i) {
          if (!write(list[i])) return false;
        }
        return true;
      }
      case ObjectClass::ArrayBuffer: {
        const auto* b = static_cast<ArrayBuffer*>(o);
        if (b->isDetached) return fail(o);
        add(b->isResizable ? 'L' : 'B');
        if (b->isResizable) raw(static_cast<uint64_t>(b->maxSize));
        bytes({reinterpret_cast<const char*>(b->data), b->size});
        return true;
      }
      case ObjectClass::TypedArray: {
        const auto* t = static_cast<TypedArray*>(o);
        if (t->isOutOfBounds()) return fail(o);
        add('V');
        raw(static_cast<uint8_t>(t->type));
        raw(static_cast<uint64_t>(t->byteOffset));
        raw(static_cast<uint8_t>(t->isTracking));
        raw(static_cast<uint64_t>(t->length()));
        return write(t->buffer);
      }
      case ObjectClass::DataView: {
        const auto* view = static_cast<DataView*>(o);
        if (view->isOutOfBounds()) return fail(o);
        add('W');
        raw(static_cast<uint64_t>(view->byteOffset));
        raw(static_cast<uint8_t>(view->isTracking));
        raw(static_cast<uint64_t>(view->length()));
        return write(view->buffer);
      }
      case ObjectClass::Error: {
        const Value name = o->get(vm, vm.names.name);
        if (vm.hasException()) return false;
        const String* const known = name.isUndefined() ? vm.emptyString() : js::toString(vm, name);
        if (vm.hasException()) return false;
        // Only what the error itself has, and no code for it.
        PropertyDescriptor own;
        const bool isThere = o->getOwnProperty(vm, vm.names.message, own);
        if (vm.hasException()) return false;
        const bool hasMessage = isThere && !own.isAccessor();
        const String* const message = hasMessage ? js::toString(vm, own.value) : vm.emptyString();
        if (vm.hasException()) return false;
        add('E');
        text(known);
        raw(static_cast<uint8_t>(hasMessage));
        text(message);
        if (!stack(o)) return false;
        PropertyDescriptor cause;
        const bool hasCause = o->getOwnProperty(vm, vm.key("cause"), cause);
        if (vm.hasException()) return false;
        raw(static_cast<uint8_t>(hasCause && !cause.isAccessor()));
        return !hasCause || cause.isAccessor() || write(cause.value);
      }
      case ObjectClass::Host: {
        if (o->isWindow()) return fail(o);
        if (const auto* image = static_cast<ImageData*>(native(c_, o, Id::ImageData))) {
          add('I');
          raw(image->width);
          raw(image->height);
          bytes(image->colorSpace);
          return write(image->data);
        }
        if (const auto* image = static_cast<ImageBitmap*>(native(c_, o, Id::ImageBitmap))) {
          if (!image->bitmap || !image->isClean) return fail(o);
          add('G');
          raw(static_cast<uint32_t>(image->bitmap->width()));
          raw(static_cast<uint32_t>(image->bitmap->height()));
          const auto pixels = image->bitmap->bytes();
          bytes({reinterpret_cast<const char*>(pixels.data()), pixels.size()});
          return true;
        }
        if (native(c_, o, Id::MessagePort) || native(c_, o, Id::OffscreenCanvas) || isStream(c_, o)) {
          for (size_t i = 0; transfer_ && i < transfer_->size(); ++i) {
            if ((*transfer_)[i] != Value(o)) continue;
            add('T');
            raw(static_cast<uint32_t>(i));
            return true;
          }
          return c_.throwDom("DataCloneError", inspect(c_, o) + " can only be handed over, not copied"), false;
        }
        if (const auto* e = static_cast<DOMException*>(native(c_, o, Id::DOMException))) {
          add('X');
          bytes(e->name);
          bytes(e->message);
          return stack(o);
        }
        const auto* b = static_cast<Blob*>(native(c_, o, Id::Blob));
        if (!b) return fail(o);
        add(contents_ ? 'C' : 'F');
        raw(static_cast<uint8_t>(b->isA(Id::File)));
        if (contents_) {
          raw(static_cast<uint32_t>(contents_->size()));
          contents_->push_back(b->content);
        } else {
          TRY(const auto all, readAll(c_, b->content));
          bytes(*all);
        }
        bytes(b->type);
        bytes(b->name);
        raw(b->lastModified);
        return true;
      }
      case ObjectClass::Array:
        add('A');
        raw(static_cast<Array*>(o)->length());
        return properties(o);
      case ObjectClass::Ordinary:
      case ObjectClass::Arguments:
        if (o->isWindow()) return fail(o);
        add('O');
        return properties(o);
      default: return fail(o);
    }
  }

  bool stack(Object* o) {
    PropertyDescriptor own;
    const bool isThere = o->getOwnProperty(vm, vm.names.stack, own);
    if (vm.hasException()) return false;
    text(isThere && own.value.isString() ? own.value.asString() : vm.emptyString());
    return true;
  }

  bool properties(Object* o) {
    ValueList keys(vm);
    o->ownKeys(vm, keys);
    if (vm.hasException()) return false;
    for (const Value key : keys) {
      if (!key.isString()) continue;
      const PropertyKey k = toPropertyKey(vm, key);
      PropertyDescriptor d;
      const bool isThere = o->getOwnProperty(vm, k, d);
      if (vm.hasException()) return false;
      if (!isThere || !d.enumerable) continue;
      const Value v = o->get(vm, k);
      if (vm.hasException()) return false;
      add('k');
      text(key.asString());
      if (!write(v)) return false;
    }
    return add('.');
  }

  Context& c_;
  VM& vm;
  std::string out_;
  const ValueList* const transfer_;
  std::vector<Content>* const contents_;
  std::unordered_map<const Object*, uint32_t> numbers_;
  ValueList seen_;  // so that no other object gets the same address
};

// The input is from Writer, but may have been stored elsewhere in between, so
// that nothing about it is taken for granted.
class Reader {
 public:
  Reader(Context& c, std::string_view s, const ValueList* received = nullptr, const std::vector<Content>* contents = nullptr)
      : c_(c), vm(c.vm()), s_(s), received_(received), contents_(contents), objects_(c.vm()) {}

  Value read() {
    if (!vm.checkStack()) return {};
    const char what = at_ < s_.size() ? s_[at_++] : 0;
    switch (what) {
      case 'u': return {};
      case 'n': return Value::null();
      case 't': return true;
      case 'f': return false;
      case 'd': return Value::number(raw<double>());
      case 's': return text();
      case 'b': {
        const std::string digits(bytes());
        const bool isNegative = digits.starts_with('-');
        const BigInt* b = BigInt::fromDigits(vm, Chars(std::string_view(digits).substr(isNegative ? 1 : 0)), 10, isNegative);
        return b ? Value(b) : bad();
      }
      case 'r': {
        const auto n = raw<uint32_t>();
        return n < objects_.size() ? objects_[n] : bad();
      }
      case 'D': return keep(c_.dateFrom(raw<double>()));
      case 'R': {
        String* source = text();
        String* flags = text();
        TRY(const Value r, makeRegExp(vm, source, flags));
        return keep(r);
      }
      case 'P': {
        const size_t place = reserve();
        TRY(const Value v, read());
        if (v.isObject() || v.isNullish()) return bad();
        return objects_[place] = toObject(vm, v);
      }
      case 'M':
      case 'S': {
        const bool isMap = what == 'M';
        auto* m = vm.heap().make<MapObject>(vm.rootShape(vm.intrinsic(isMap ? Intrinsic::MapPrototype : Intrinsic::SetPrototype)),
                                            isMap ? ObjectClass::Map : ObjectClass::Set);
        keep(m);
        const auto count = raw<uint32_t>();
        for (uint32_t i = 0; i < count; i += isMap ? 2 : 1) {
          TRY(const Value key, read());
          Value value;
          if (isMap) {
            TRY(value, read());
          }
          m->table.set(key, value);
        }
        return m;
      }
      case 'B': {
        const std::string_view b = bytes();
        TRY(const Value buffer, bufferFrom(c_, b));
        return keep(buffer);
      }
      case 'L': {
        const auto most = raw<uint64_t>();
        const std::string_view b = bytes();
        if (b.size() > most) return bad();
        TRY(ArrayBuffer* const buffer, ArrayBuffer::make(vm, vm.rootShape(vm.intrinsic(Intrinsic::ArrayBufferPrototype)), static_cast<double>(b.size()),
                                                         static_cast<double>(most)));
        if (!b.empty()) std::memcpy(buffer->data, b.data(), b.size());
        return keep(buffer);
      }
      case 'T': {
        const auto n = raw<uint32_t>();
        return received_ && n < received_->size() && (*received_)[n].isObject() ? keep((*received_)[n]) : bad();
      }
      case 'W': {
        const auto offset = raw<uint64_t>();
        const bool isTracking = raw<uint8_t>() != 0;
        const auto length = raw<uint64_t>();
        const size_t place = reserve();
        TRY(const Value v, read());
        auto* buffer = as<ArrayBuffer>(v);
        if (!buffer || offset > buffer->size || length > buffer->size - offset || (isTracking && !buffer->isResizable)) return bad();
        return objects_[place] = vm.heap().make<DataView>(vm.rootShape(vm.intrinsic(Intrinsic::DataViewPrototype)), buffer, offset, length, isTracking);
      }
      case 'V': {
        const auto type = raw<uint8_t>();
        const auto offset = raw<uint64_t>();
        const bool isTracking = raw<uint8_t>() != 0;
        const auto length = raw<uint64_t>();
        const size_t place = reserve();
        TRY(const Value v, read());
        auto* buffer = as<ArrayBuffer>(v);
        if (type >= kElementTypes || !buffer) return bad();
        const size_t size = elementSize(static_cast<ElementType>(type));
        if (offset > buffer->size || offset % size != 0 || length > (buffer->size - offset) / size || (isTracking && !buffer->isResizable)) return bad();
        const auto prototype = static_cast<Intrinsic>(static_cast<size_t>(Intrinsic::Int8ArrayPrototype) + type);
        return objects_[place] = vm.heap().make<TypedArray>(vm.rootShape(vm.intrinsic(prototype)), static_cast<ElementType>(type), buffer,
                                                            offset, length, isTracking);
      }
      case 'E': {
        const std::string name = text()->toUtf8();
        const bool hasMessage = raw<uint8_t>() != 0;
        String* message = text();
        String* stack = text();
        ErrorType type = ErrorType::Error;
#define X(error) \
  if (name == #error) type = ErrorType::error;
        TWB_JS_ERRORS(X)
#undef X
        Object* e = vm.makeError(type, "");
        if (hasMessage) {
          e->setDirect(vm, vm.names.message, message, kHidden);
        } else {
          e->deleteProperty(vm, vm.names.message);
        }
        e->setDirect(vm, vm.names.stack, stack, kHidden);
        keep(e);
        if (raw<uint8_t>() != 0) {
          TRY(const Value cause, read());
          e->setDirect(vm, vm.key("cause"), cause, kHidden);
        }
        return e;
      }
      case 'X': {
        const std::string name(bytes()), message(bytes());
        Object* e = c_.domException(name.c_str(), message);
        e->setDirect(vm, vm.names.stack, text(), kHidden);
        return keep(e);
      }
      case 'C':
      case 'F': {
        const bool isFile = raw<uint8_t>() != 0;
        Content content;
        if (what == 'C') {
          const auto i = raw<uint32_t>();
          if (!contents_ || i >= contents_->size()) return bad();
          content = (*contents_)[i];
        } else {
          content = std::string(bytes());
        }
        std::string type(bytes());
        auto* b = c_.make<Blob>(isFile ? Id::File : Id::Blob, std::move(content), std::move(type));
        b->name = bytes();
        b->lastModified = raw<double>();
        return keep(b);
      }
      case 'I': {
        const auto width = raw<uint32_t>(), height = raw<uint32_t>();
        const std::string space(bytes());
        const size_t place = reserve();
        TRY(const Value v, read());
        auto* data = as<TypedArray>(v);
        if (!data || data->type != ElementType::Uint8Clamped || width == 0 || height == 0 || data->length() / 4 / width != height) return bad();
        return objects_[place] = c_.make<ImageData>(Id::ImageData, width, height, data, space);
      }
      case 'G': {
        const auto width = raw<uint32_t>(), height = raw<uint32_t>();
        const std::string_view pixels = bytes();
        if (width == 0 || height == 0 || width > 32767 || height > 32767 || pixels.size() != size_t{width} * height * 4) return bad();
        auto bitmap = std::make_shared<gfx::Bitmap>(static_cast<int>(width), static_cast<int>(height));
        const char* at = pixels.data();
        for (gfx::Pixel& p : bitmap->pixels()) {
          std::memcpy(&p, at, sizeof p);
          p = {std::min(p.r, p.a), std::min(p.g, p.a), std::min(p.b, p.a), p.a};
          at += sizeof p;
        }
        return keep(c_.make<ImageBitmap>(Id::ImageBitmap, std::move(bitmap), true));
      }
      case 'A': {
        const auto length = raw<uint32_t>();
        Array* a = vm.array();
        keep(a);
        TRY_VOID(a->setLength(vm, length));
        return properties(a);
      }
      case 'O': {
        Object* o = vm.object();
        keep(o);
        return properties(o);
      }
      default: return bad();
    }
  }

 private:
  Value bad() {
    at_ = s_.size();
    return c_.throwDom("DataCloneError", "the copy is damaged");
  }
  Value keep(Value v) {
    objects_.push(v);
    return v;
  }
  size_t reserve() {
    objects_.push({});
    return objects_.size() - 1;
  }
  template <typename T>
  T raw() {
    T v{};
    if (s_.size() - at_ < sizeof v) {
      at_ = s_.size();
      return v;
    }
    std::memcpy(&v, s_.data() + at_, sizeof v);
    at_ += sizeof v;
    return v;
  }
  std::string_view bytes() {
    const auto n = raw<uint64_t>();
    if (n > s_.size() - at_) {
      at_ = s_.size();
      return {};
    }
    const std::string_view out = s_.substr(at_, n);
    at_ += n;
    return out;
  }
  String* text() {
    const bool isWide = raw<uint8_t>() != 0;
    const std::string_view b = bytes();
    if (!isWide) return vm.string(Chars(b.data(), static_cast<uint32_t>(b.size()), false));
    std::u16string wide(b.size() / 2, 0);
    if (!wide.empty()) std::memcpy(wide.data(), b.data(), wide.size() * 2);
    return vm.string(Chars(std::u16string_view(wide)));
  }
  Value properties(Object* o) {
    while (at_ < s_.size() && s_[at_] == 'k') {
      ++at_;
      String* name = text();
      TRY(const PropertyKey key, toPropertyKey(vm, name));
      TRY(const Value v, read());
      TRY_VOID(o->createData(vm, key, v));
    }
    if (at_ >= s_.size() || s_[at_] != '.') return bad();
    ++at_;
    return o;
  }

  Context& c_;
  VM& vm;
  const std::string_view s_;
  const ValueList* const received_;
  const std::vector<Content>* const contents_;
  size_t at_ = 0;
  ValueList objects_;
};

}  // namespace

std::string serializeClone(Context& c, Value v) {
  Writer w(c);
  return w.write(v) ? w.take() : "";
}

Value parseClone(Context& c, const std::string& s) { return Reader(c, s).read(); }

namespace {

bool refuse(Context& c, const std::string& why) { return c.throwDom("DataCloneError", why), false; }

// Whether this can still be handed over.
bool isUsable(Context& c, Value v) {
  if (const auto* b = as<ArrayBuffer>(v)) return !b->isDetached;
  if (const auto* p = objectOf<MessagePort>(c, v, Id::MessagePort)) return p->end != nullptr;
  if (const auto* i = objectOf<ImageBitmap>(c, v, Id::ImageBitmap)) return i->bitmap != nullptr;
  if (const auto* r = objectOf<ReadableStream>(c, v, Id::ReadableStream)) return !isLocked(*r);
  if (const auto* w = objectOf<WritableStream>(c, v, Id::WritableStream)) return !isLocked(*w);
  if (const auto* t = objectOf<TransformStream>(c, v, Id::TransformStream)) return !isLocked(*t->readable) && !isLocked(*t->writable);
  const auto* const canvas = objectOf<CanvasObject>(c, v, Id::OffscreenCanvas);
  return canvas && !canvas->isGone;
}

}  // namespace

bool pack(Context& c, Value v, const ValueList& transfer, Message& out, bool isForOthers) {
  for (size_t i = 0; i < transfer.size(); ++i) {
    const Value t = transfer[i];
    if (!as<ArrayBuffer>(t) && !native(c, t, Id::MessagePort) && !native(c, t, Id::ImageBitmap) && !native(c, t, Id::OffscreenCanvas) &&
        !isStream(c, t)) {
      return refuse(c, inspect(c, t) + " cannot be handed over");
    }
    for (size_t k = 0; k < i; ++k) {
      if (transfer[k] == t) return refuse(c, "something is handed over twice");
    }
  }
  Writer w(c, &transfer, isForOthers ? nullptr : &out.contents);
  if (!w.write(v)) return false;
  // Getters may have done something with them meanwhile.
  for (size_t i = 0; i < transfer.size(); ++i) {
    if (!isUsable(c, transfer[i])) return refuse(c, "something has been handed over already");
    const auto* canvas = objectOf<CanvasObject>(c, transfer[i], Id::OffscreenCanvas);
    if (canvas && canvas->context) return c.throwDom("InvalidStateError", "a canvas with a context stays where it is"), false;
  }
  out.bytes = w.take();
  for (size_t i = 0; i < transfer.size(); ++i) {
    if (!isUsable(c, transfer[i])) return refuse(c, "something was handed over as a part of something else");
    Message::Given given;
    if (auto* p = objectOf<MessagePort>(c, transfer[i], Id::MessagePort)) {
      given.port = p->release();
    } else if (auto* b = as<ArrayBuffer>(transfer[i])) {
      b->detach();
    } else if (auto* image = objectOf<ImageBitmap>(c, transfer[i], Id::ImageBitmap)) {
      image->bitmap = nullptr;
    } else if (auto* canvas = objectOf<CanvasObject>(c, transfer[i], Id::OffscreenCanvas)) {
      // Nothing was drawn on it, and the one of a <canvas> stays with that.
      given.canvas = std::make_shared<CanvasBuffer>(canvas->buffer->width, canvas->buffer->height);
      given.link = canvas->shownBy ? linkTo(c, canvas->shownBy) : canvas->link;
      canvas->buffer = std::make_shared<CanvasBuffer>(0, 0);
      canvas->shownBy = nullptr;
      canvas->link = nullptr;
      canvas->isGone = true;
    } else if (auto* r = objectOf<ReadableStream>(c, transfer[i], Id::ReadableStream)) {
      given.readable = handOver(c, *r);
    } else if (auto* writable = objectOf<WritableStream>(c, transfer[i], Id::WritableStream)) {
      given.writable = handOver(c, *writable);
    } else if (auto* both = objectOf<TransformStream>(c, transfer[i], Id::TransformStream)) {
      given.readable = handOver(c, *both->readable);
      given.writable = handOver(c, *both->writable);
    }
    out.given.push_back(std::move(given));
  }
  return true;
}

Value unpack(Context& c, Message m, ValueList* ports) {
  ValueList received(c.vm());
  for (Message::Given& g : m.given) {
    Value v;
    if (g.port) {
      v = c.make<MessagePort>(Id::MessagePort, c, std::move(g.port));
      if (ports) ports->push(v);
    } else if (g.canvas) {
      auto* const canvas = c.make<CanvasObject>(Id::OffscreenCanvas, std::move(g.canvas));
      canvas->link = std::move(g.link);
      v = canvas;
    } else if (g.readable || g.writable) {
      const auto port = [&c](std::shared_ptr<PortEnd> end) -> MessagePort& { return *c.make<MessagePort>(Id::MessagePort, c, std::move(end)); };
      ReadableStream* const r = g.readable ? readableFrom(c, port(std::move(g.readable))) : nullptr;
      WritableStream* const w = g.writable ? writableTo(c, port(std::move(g.writable))) : nullptr;
      v = r ? Value(r) : Value(w);
      if (r && w) {
        auto* t = c.make<TransformStream>(Id::TransformStream);
        t->readable = r;
        t->writable = w;
        v = t;
      }
    }
    received.push(v);
  }
  return Reader(c, m.bytes, &received, &m.contents).read();
}

ArrayBuffer* bufferFrom(Context& c, std::string_view bytes) {
  VM& vm = c.vm();
  TRY(ArrayBuffer* b, ArrayBuffer::make(vm, vm.rootShape(vm.intrinsic(Intrinsic::ArrayBufferPrototype)), static_cast<double>(bytes.size())));
  if (!bytes.empty()) std::memcpy(b->data, bytes.data(), bytes.size());
  return b;
}

TypedArray* bytesArray(Context& c, std::string_view bytes) {
  VM& vm = c.vm();
  TRY(ArrayBuffer* b, bufferFrom(c, bytes));
  return vm.heap().make<TypedArray>(vm.rootShape(vm.intrinsic(Intrinsic::Uint8ArrayPrototype)), ElementType::Uint8, b, size_t{0}, bytes.size(), false);
}
TypedArray* numberArray(Context& c, ElementType type, std::string_view bytes) {
  VM& vm = c.vm();
  TRY(ArrayBuffer* b, bufferFrom(c, bytes));
  const auto prototype = static_cast<Intrinsic>(static_cast<size_t>(Intrinsic::Int8ArrayPrototype) + static_cast<size_t>(type));
  return vm.heap().make<TypedArray>(vm.rootShape(vm.intrinsic(prototype)), type, b, size_t{0}, bytes.size() / elementSize(type), false);
}

}  // namespace twb::bindings
