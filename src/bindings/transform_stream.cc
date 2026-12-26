#include <zlib.h>

#include "bindings/glue.h"
#include "bindings/streams.h"

// Streams that change what goes through them. See streams.h.
namespace twb::bindings {

using namespace js;

namespace {

template <typename T>
T* held(const Args& args, size_t i) { return static_cast<T*>(captured(args, i).asObject()); }

DefaultController& readableEnd(TransformStream& s) { return *static_cast<DefaultController*>(s.readable->controller); }

void setBackpressure(Context& c, TransformStream& s, bool has) {
  if (s.backpressureChange) resolvePromise(c.vm(), s.backpressureChange, {});
  s.backpressureChange = newPromise(c.vm());
  s.hasBackpressure = has;
}
void unblockWrite(Context& c, TransformStream& s) {
  if (s.hasBackpressure) setBackpressure(c, s, false);
}
void errorWritable(Context& c, TransformStream& s, Value e) {
  s.controller->clearAlgorithms();
  s.writable->controller->errorIfNeeded(c, e);
  unblockWrite(c, s);
}
void errorBoth(Context& c, TransformStream& s, Value e) {
  readableEnd(s).error(c, e);
  errorWritable(c, s, e);
}

PromiseObject* performTransform(Context& c, TransformStream& s, Value chunk) {
  PromiseObject* const p = s.controller->transform.run(c, {chunk, s.controller});
  return after(c, p, nullptr, [](VM& vm, Args& args) -> Value {
    errorBoth(Context::of(vm), *held<TransformStream>(args, 0), args[0]);
    return vm.throwValue(args[0]);
  }, {&s});
}

// ---- What the writable end does ----

Value sinkWrite(VM& vm, Args& args) {
  Context& c = Context::of(vm);
  auto* s = held<TransformStream>(args, 0);
  if (!s->hasBackpressure) return performTransform(c, *s, args[0]);
  return after(c, s->backpressureChange, [](VM& v, Args& a) -> Value {
    auto* to = held<TransformStream>(a, 0);
    if (to->writable->state == WritableStream::State::Erroring) return v.throwValue(to->writable->storedError);
    return performTransform(Context::of(v), *to, captured(a, 1));
  }, nullptr, {s, args[0]});
}

// How the end of one side goes on to the readable one.
Value readableFailed(VM& vm, Args& args) {
  auto* s = held<TransformStream>(args, 0);
  readableEnd(*s).error(Context::of(vm), args[0]);
  rejectPromise(vm, s->controller->finish, args[0]);
  return {};
}

Value sinkAbort(VM& vm, Args& args) {
  Context& c = Context::of(vm);
  auto* s = held<TransformStream>(args, 0);
  TransformStreamDefaultController& k = *s->controller;
  if (k.finish) return k.finish;
  k.finish = newPromise(vm);
  PromiseObject* const p = k.cancel.run(c, {args[0]});
  k.clearAlgorithms();
  thenNative(vm, p, [](VM& v, Args& a) -> Value {
    auto* to = held<TransformStream>(a, 0);
    if (to->readable->state == ReadableStream::State::Errored) {
      rejectPromise(v, to->controller->finish, to->readable->storedError);
    } else {
      readableEnd(*to).error(Context::of(v), captured(a, 1));
      resolvePromise(v, to->controller->finish, {});
    }
    return {};
  }, readableFailed, {s, args[0]});
  return k.finish;
}

Value sinkClose(VM& vm, Args& args) {
  Context& c = Context::of(vm);
  auto* s = held<TransformStream>(args, 0);
  TransformStreamDefaultController& k = *s->controller;
  if (k.finish) return k.finish;
  k.finish = newPromise(vm);
  PromiseObject* const p = k.flush.run(c, {&k});
  k.clearAlgorithms();
  thenNative(vm, p, [](VM& v, Args& a) -> Value {
    auto* to = held<TransformStream>(a, 0);
    if (to->readable->state == ReadableStream::State::Errored) {
      rejectPromise(v, to->controller->finish, to->readable->storedError);
    } else {
      readableEnd(*to).close(Context::of(v));
      resolvePromise(v, to->controller->finish, {});
    }
    return {};
  }, readableFailed, {s});
  return k.finish;
}

// ---- What the readable end does ----

Value sourcePull(VM& vm, Args& args) {
  auto* s = held<TransformStream>(args, 0);
  setBackpressure(Context::of(vm), *s, false);
  return s->backpressureChange;
}

Value sourceCancel(VM& vm, Args& args) {
  Context& c = Context::of(vm);
  auto* s = held<TransformStream>(args, 0);
  TransformStreamDefaultController& k = *s->controller;
  if (k.finish) return k.finish;
  k.finish = newPromise(vm);
  PromiseObject* const p = k.cancel.run(c, {args[0]});
  k.clearAlgorithms();
  thenNative(vm, p, [](VM& v, Args& a) -> Value {
    Context& cc = Context::of(v);
    auto* to = held<TransformStream>(a, 0);
    if (to->writable->state == WritableStream::State::Errored) {
      rejectPromise(v, to->controller->finish, to->writable->storedError);
    } else {
      to->writable->controller->errorIfNeeded(cc, captured(a, 1));
      unblockWrite(cc, *to);
      resolvePromise(v, to->controller->finish, {});
    }
    return {};
  }, [](VM& v, Args& a) -> Value {
    Context& cc = Context::of(v);
    auto* to = held<TransformStream>(a, 0);
    to->writable->controller->errorIfNeeded(cc, a[0]);
    unblockWrite(cc, *to);
    rejectPromise(v, to->controller->finish, a[0]);
    return {};
  }, {s, args[0]});
  return k.finish;
}

struct Ends {
  double writableMark = 1, readableMark = 0;
  Value writableSize, readableSize;
};
TransformStream* prepare(Context& c, Id id, const Ends& ends, Value startPromise) {
  auto* s = c.make<TransformStream>(id);
  auto* k = c.make<TransformStreamDefaultController>(Id::TransformStreamDefaultController);
  s->controller = k;
  k->stream = s;
  s->writable = makeWritable(c, startPromise, native(c, sinkWrite, {s}), native(c, sinkClose, {s}), native(c, sinkAbort, {s}), ends.writableMark, ends.writableSize);
  s->readable = makeReadable(c, startPromise, native(c, sourcePull, {s}), native(c, sourceCancel, {s}), ends.readableMark, ends.readableSize);
  setBackpressure(c, *s, true);
  return s;
}
// `work(vm, args)` finds the worker as the first of what it captured, and gets the chunk and
// the controller.
TransformStream* makeTransform(Context& c, Id id, Cell* worker, NativeCode work, NativeCode finish) {
  TransformStream* s = prepare(c, id, {}, {});
  s->worker = worker;
  s->controller->transform = native(c, work, {Value::cell(worker)});
  s->controller->flush = native(c, finish, {Value::cell(worker)});
  return s;
}
void give(VM& vm, Value controller, Value chunk) { static_cast<TransformStreamDefaultController*>(controller.asObject())->enqueue(Context::of(vm), chunk); }

}  // namespace

// ---- The stream ----

void TransformStream::trace(Tracer& t) {
  Wrapper::trace(t);
  t.visit(readable);
  t.visit(writable);
  t.visit(backpressureChange);
  t.visit(controller);
  t.visit(worker);
}
void TransformStreamDefaultController::trace(Tracer& t) {
  Wrapper::trace(t);
  t.visit(stream);
  t.visit(finish);
  for (const Algorithm* a : {&transform, &flush, &cancel}) a->trace(t);
}
void TransformStreamDefaultController::clearAlgorithms() {
  transform.clear();
  flush.clear();
  cancel.clear();
}
void TransformStreamDefaultController::enqueue(Context& c, Value chunk) {
  VM& vm = c.vm();
  DefaultController& to = readableEnd(*stream);
  if (!to.isOpen()) return typeError(c, "the stream takes no more chunks");
  to.enqueue(c, chunk);
  if (vm.hasException()) {
    errorWritable(c, *stream, vm.takeException());
    vm.throwValue(stream->readable->storedError);
    return;
  }
  if (!to.shouldPull() && !stream->hasBackpressure) setBackpressure(c, *stream, true);
}
void TransformStreamDefaultController::error(Context& c, Value e) { errorBoth(c, *stream, e); }
void TransformStreamDefaultController::terminate(Context& c) {
  readableEnd(*stream).close(c);
  errorWritable(c, *stream, c.vm().makeError(ErrorType::TypeError, "the stream has been ended"));
}

TransformStream* TransformStream_new(Context& c, Value transformer, Value writableStrategy, Value readableStrategy) {
  VM& vm = c.vm();
  if (!transformer.isUndefined() && !transformer.isObject()) return vm.throwTypeError("the transformer must be an object");
  Strategy in, out;
  if (!in.read(c, writableStrategy) || !out.read(c, readableStrategy)) return nullptr;
  TRY(const Value cancel, functionMember(vm, transformer, "cancel"));
  TRY(const Value flush, functionMember(vm, transformer, "flush"));
  TRY(const Value readableType, member(vm, transformer, "readableType"));
  TRY(const Value start, functionMember(vm, transformer, "start"));
  TRY(const Value transform, functionMember(vm, transformer, "transform"));
  TRY(const Value writableType, member(vm, transformer, "writableType"));
  if (!readableType.isUndefined() || !writableType.isUndefined()) return vm.throwRangeError("a transformer cannot have types");
  Ends ends;
  if (!out.mark(c, 0, ends.readableMark) || !in.mark(c, 1, ends.writableMark)) return nullptr;
  ends.readableSize = out.size;
  ends.writableSize = in.size;
  PromiseObject* const started = newPromise(vm);
  TransformStream* const s = prepare(c, Id::TransformStream, ends, started);
  TransformStreamDefaultController& k = *s->controller;
  if (transform.isUndefined()) {
    k.transform = native(c, [](VM& v, Args& args) -> Value {
      give(v, args[1], args[0]);
      return {};
    }, {});
  } else {
    k.transform = {transform, transformer};
  }
  k.flush = {flush, transformer};
  k.cancel = {cancel, transformer};
  Value result;
  if (!start.isUndefined()) {
    TRY(result, call(vm, start, transformer, {&k}));
  }
  resolvePromise(vm, started, result);
  return s;
}
ReadableStream* throughAnother(Context& c, ReadableStream& s) {
  TransformStream* t = TransformStream_new(c, {}, {}, {});
  pipe(c, s, *t->writable, {})->isHandled = true;
  return t->readable;
}
ReadableStream* TransformStream_readable(Context&, TransformStream& self) { return self.readable; }
WritableStream* TransformStream_writable(Context&, TransformStream& self) { return self.writable; }
ReadableStream* GenericTransformStream_readable(Context&, TransformStream& self) { return self.readable; }
WritableStream* GenericTransformStream_writable(Context&, TransformStream& self) { return self.writable; }

std::optional<double> TransformStreamDefaultController_desiredSize(Context&, TransformStreamDefaultController& self) {
  return self.stream->readable->controller->desiredSize();
}
void TransformStreamDefaultController_enqueue(Context& c, TransformStreamDefaultController& self, Value chunk) { self.enqueue(c, chunk); }
void TransformStreamDefaultController_error(Context& c, TransformStreamDefaultController& self, Value reason) { self.error(c, reason); }
void TransformStreamDefaultController_terminate(Context& c, TransformStreamDefaultController& self) { self.terminate(c); }

// ---- Text ----

TransformStream* TextDecoderStream_new(Context& c, const std::string& label, Value options) {
  VM& vm = c.vm();
  TRY(TextDecoder* decoder, TextDecoder_new(c, label, options));
  return makeTransform(c, Id::TextDecoderStream, decoder, [](VM& v, Args& args) -> Value {
    std::span<uint8_t> bytes;
    if (!js::bytesOf(args[0], bytes)) return v.throwTypeError("the chunk is no buffer");
    auto* d = static_cast<TextDecoder*>(captured(args, 0).asObject());
    std::string out;
    if (!d->decoder->write(bytes, out)) return v.throwTypeError("the bytes are not valid");
    if (!out.empty()) give(v, args[1], v.string(out));
    return {};
  }, [](VM& v, Args& args) -> Value {
    auto* d = static_cast<TextDecoder*>(captured(args, 0).asObject());
    std::string out;
    if (!d->decoder->finish(out)) return v.throwTypeError("the last character is not complete");
    if (!out.empty()) give(v, args[0], v.string(out));
    return {};
  });
}
ReadableStream* decodedText(Context& c, ReadableStream& s) {
  TransformStream* const t = TextDecoderStream_new(c, "utf-8", {});
  pipe(c, s, *t->writable, {})->isHandled = true;
  return t->readable;
}
std::string TextDecoderStream_encoding(Context&, TransformStream& self) { return static_cast<TextDecoder*>(self.worker)->encoding; }
bool TextDecoderStream_fatal(Context&, TransformStream& self) { return static_cast<TextDecoder*>(self.worker)->isFatal; }
bool TextDecoderStream_ignoreBOM(Context&, TransformStream& self) { return static_cast<TextDecoder*>(self.worker)->ignoresBom; }

namespace {
class Encoding final : public Cell {
 public:
  Encoding() : Cell(CellKind::Other) {}
  char16_t high = 0;  // the first half of a character whose other one may come
};
}  // namespace

TransformStream* TextEncoderStream_new(Context& c) {
  return makeTransform(c, Id::TextEncoderStream, c.vm().heap().make<Encoding>(), [](VM& vm, Args& args) -> Value {
    TRY(const String* s, js::toString(vm, args[0]));
    auto* e = static_cast<Encoding*>(captured(args, 0).asCell());
    const Chars chars = s->chars();
    if (chars.size == 0) return {};
    std::u16string units;
    if (e->high) units += std::exchange(e->high, u'\0');
    for (uint32_t i = 0; i < chars.size; ++i) units += chars[i];
    if (units.back() >= 0xD800 && units.back() < 0xDC00) {
      e->high = units.back();
      units.pop_back();
    }
    if (units.empty()) return {};
    TRY(const Value bytes, bytesArray(Context::of(vm), vm.string(Chars(units))->toUtf8()));
    give(vm, args[1], bytes);
    return {};
  }, [](VM& vm, Args& args) -> Value {
    if (!static_cast<Encoding*>(captured(args, 0).asCell())->high) return {};
    TRY(const Value bytes, bytesArray(Context::of(vm), "\xEF\xBF\xBD"));
    give(vm, args[0], bytes);
    return {};
  });
}
std::string TextEncoderStream_encoding(Context&, TransformStream&) { return "utf-8"; }

// ---- Compression ----

namespace {

class Zipper final : public Cell {
 public:
  Zipper(bool compresses, int windowBits) : Cell(CellKind::Other), compresses_(compresses) {
    isReady = (compresses ? deflateInit2(&z_, Z_DEFAULT_COMPRESSION, Z_DEFLATED, windowBits, 8, Z_DEFAULT_STRATEGY)
                          : inflateInit2(&z_, windowBits)) == Z_OK;
  }
  ~Zipper() override {
    if (isReady) compresses_ ? deflateEnd(&z_) : inflateEnd(&z_);
  }

  // Gives what comes out of it to the controller. Throws for bytes that make no sense.
  void work(VM& vm, std::string in, bool isLast, Value controller) {
    if (isAtEnd_) {
      if (!in.empty()) vm.throwTypeError("there is more after the end of the compressed data");
      return;
    }
    if (in.empty() && !isLast) return;
    z_.next_in = reinterpret_cast<Bytef*>(in.data());
    z_.avail_in = static_cast<uInt>(in.size());
    std::string out(kPiece, '\0');
    for (;;) {
      z_.next_out = reinterpret_cast<Bytef*>(out.data());
      z_.avail_out = kPiece;
      const int result = compresses_ ? deflate(&z_, isLast ? Z_FINISH : Z_NO_FLUSH) : inflate(&z_, Z_NO_FLUSH);
      if (result != Z_OK && result != Z_STREAM_END && result != Z_BUF_ERROR) return void(vm.throwTypeError("the compressed data is not valid"));
      if (const size_t n = kPiece - z_.avail_out; n > 0) {
        const Value piece = bytesArray(Context::of(vm), std::string_view(out).substr(0, n));
        if (!vm.hasException()) give(vm, controller, piece);
        if (vm.hasException()) return;
      }
      if (result == Z_STREAM_END) {
        isAtEnd_ = true;
        if (z_.avail_in > 0) vm.throwTypeError("there is more after the end of the compressed data");
        return;
      }
      if (z_.avail_out > 0) break;  // it wants more
    }
    if (isLast) vm.throwTypeError("the compressed data is not complete");
  }
  bool isReady = false;

 private:
  static constexpr size_t kPiece = 65536;
  z_stream z_ = {};
  const bool compresses_;
  bool isAtEnd_ = false;
};

TransformStream* makeZipper(Context& c, Id id, const std::string& format, bool compresses) {
  VM& vm = c.vm();
  const int bits = format == "deflate" ? 15 : format == "deflate-raw" ? -15 : format == "gzip" ? 31 : 0;
  if (bits == 0) return vm.throwTypeError("'" + format + "' is no known format");
  auto* z = vm.heap().make<Zipper>(compresses, bits);
  if (!z->isReady) return vm.throwRangeError("not enough memory");
  return makeTransform(c, id, z, [](VM& v, Args& args) -> Value {
    std::span<uint8_t> bytes;
    if (!js::bytesOf(args[0], bytes)) return v.throwTypeError("the chunk is no buffer");
    if (bytes.size() > size_t{1} << 30) return v.throwRangeError("the chunk is too large");
    static_cast<Zipper*>(captured(args, 0).asCell())->work(v, {bytes.begin(), bytes.end()}, false, args[1]);
    return {};
  }, [](VM& v, Args& args) -> Value {
    static_cast<Zipper*>(captured(args, 0).asCell())->work(v, {}, true, args[0]);
    return {};
  });
}

}  // namespace

TransformStream* CompressionStream_new(Context& c, const std::string& format) { return makeZipper(c, Id::CompressionStream, format, true); }
TransformStream* DecompressionStream_new(Context& c, const std::string& format) { return makeZipper(c, Id::DecompressionStream, format, false); }

}  // namespace twb::bindings
