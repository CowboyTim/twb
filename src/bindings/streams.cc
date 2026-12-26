#include "bindings/streams.h"

#include <cmath>
#include <cstring>

#include "bindings/glue.h"
#include "bindings/messages.h"

// What all kinds of streams share, and the streams that are read.
namespace twb::bindings {

using namespace js;

// ---- Promises ----

PromiseObject* resolvedWith(Context& c, Value v) {
  PromiseObject* p = newPromise(c.vm());
  resolvePromise(c.vm(), p, v);
  return p;
}
void rejectQuietly(Context& c, PromiseObject* p, Value error) {
  p->isHandled = true;
  rejectPromise(c.vm(), p, error);
}
PromiseObject* rejectedWith(Context& c, Value error) {
  PromiseObject* p = newPromise(c.vm());
  rejectPromise(c.vm(), p, error);
  return p;
}

PromiseObject* after(Context& c, PromiseObject* p, NativeCode onFulfilled, NativeCode onRejected, std::initializer_list<Value> data) {
  VM& vm = c.vm();
  auto* r = vm.heap().make<PromiseObject::Reaction>();
  if (onFulfilled) r->onFulfilled = makeClosure(vm, onFulfilled, 1, data);
  if (onRejected) r->onRejected = makeClosure(vm, onRejected, 1, data);
  PromiseObject* result = newPromise(vm);
  r->promise = result;
  addReaction(vm, p, r);
  return result;
}

void inMicrotask(Context& c, NativeCode code, Value x, Value y) {
  c.vm().enqueue({VM::JobKind::Native, c.vm().realm(), x, y, Value(), Value(), code});
}

PromiseObject* Algorithm::run(Context& c, std::initializer_list<Value> args) const {
  VM& vm = c.vm();
  if (function.isUndefined()) return resolvedWith(c, {});
  const Value v = call(vm, function, self, args);
  if (vm.hasException()) return rejectedWith(c, vm.takeException());
  PromiseObject* const p = isNative ? as<PromiseObject>(v) : nullptr;
  return p ? p : resolvedWith(c, v);
}
Algorithm native(Context& c, NativeCode code, std::initializer_list<Value> data) { return {makeClosure(c.vm(), code, 1, data), {}, true}; }

namespace {

template <typename T>
T* held(const Args& args, size_t i) { return static_cast<T*>(captured(args, i).asObject()); }
template <typename T>
T* heldCell(const Args& args, size_t i) { return static_cast<T*>(captured(args, i).asCell()); }

Object* typeErrorObject(Context& c, const char* message) { return c.vm().makeError(ErrorType::TypeError, message); }
Value refused(Context& c, const char* message) { return rejectedWith(c, typeErrorObject(c, message)); }

constexpr size_t kMaxRead = size_t{512} << 20;

}  // namespace

// ---- Strategies and what scripts give ----

bool isDictionary(VM& vm, Value v, const char* what) {
  if (v.isNullish() || v.isObject()) return true;
  return vm.throwTypeError(std::string(what) + " must be an object"), false;
}
Value functionMember(VM& vm, Value v, const char* name) {
  TRY(const Value f, member(vm, v, name));
  if (!f.isUndefined() && !isCallable(f)) return vm.throwTypeError(std::string("'") + name + "' must be a function");
  return f;
}

bool Strategy::read(Context& c, Value v) {
  VM& vm = c.vm();
  if (!isDictionary(vm, v, "the strategy")) return false;
  TRY(highWaterMark, member(vm, v, "highWaterMark"));
  if (!highWaterMark.isUndefined()) {
    TRY(const double d, toNumber(vm, highWaterMark));
    highWaterMark = Value::number(d);
  }
  TRY(size, functionMember(vm, v, "size"));
  return true;
}
bool Strategy::mark(Context& c, double other, double& out) const {
  out = highWaterMark.isUndefined() ? other : highWaterMark.asNumber();
  if (std::isnan(out) || out < 0) return c.vm().throwRangeError("'highWaterMark' must not be negative");
  return true;
}

double sizeOf(Context& c, Value size, Value chunk) {
  VM& vm = c.vm();
  if (size.isUndefined()) return 1;
  TRY(const Value v, call(vm, size, Value(), {chunk}));
  return toNumber(vm, v);
}

bool ValueQueue::push(VM& vm, Value v, double size) {
  if (std::isnan(size) || size < 0 || std::isinf(size)) return vm.throwRangeError("the size of a chunk must be a number that is not negative");
  entries.push_back({v, size});
  total += size;
  return true;
}
Value ValueQueue::pop() {
  const Entry e = entries.front();
  entries.pop_front();
  total = std::max(total - e.size, 0.0);  // not negative through rounding
  return e.value;
}

namespace {
double requiredMark(Context& c, Value init) {
  VM& vm = c.vm();
  if (!isDictionary(vm, init, "the argument")) return {};
  TRY(const Value v, member(vm, init, "highWaterMark"));
  if (v.isUndefined()) return vm.throwTypeError("'highWaterMark' is missing");
  return toNumber(vm, v);
}
}  // namespace

QueuingStrategy* CountQueuingStrategy_new(Context& c, Value init) {
  VM& vm = c.vm();
  TRY(const double mark, requiredMark(c, init));
  return c.make<QueuingStrategy>(Id::CountQueuingStrategy, mark);
}
double CountQueuingStrategy_highWaterMark(Context&, QueuingStrategy& self) { return self.highWaterMark; }
Value CountQueuingStrategy_size(Context& c, QueuingStrategy&) {
  return c.single("CountQueuingStrategy.size", [&] { return c.vm().function([](VM&, Args&) -> Value { return 1; }, "size", 0); });
}
QueuingStrategy* ByteLengthQueuingStrategy_new(Context& c, Value init) {
  VM& vm = c.vm();
  TRY(const double mark, requiredMark(c, init));
  return c.make<QueuingStrategy>(Id::ByteLengthQueuingStrategy, mark);
}
double ByteLengthQueuingStrategy_highWaterMark(Context&, QueuingStrategy& self) { return self.highWaterMark; }
Value ByteLengthQueuingStrategy_size(Context& c, QueuingStrategy&) {
  return c.single("ByteLengthQueuingStrategy.size", [&] {
    return c.vm().function([](VM& vm, Args& args) -> Value { return getValue(vm, args[0], vm.key("byteLength")); }, "size", 1);
  });
}

// ---- The stream ----

void ReadableStreamReader::trace(Tracer& t) {
  Wrapper::trace(t);
  t.visit(stream);
  t.visit(closed);
  for (const ReadRequest* r : requests) t.visit(r);
}
void ReadableStream::trace(Tracer& t) {
  Wrapper::trace(t);
  t.visit(reader);
  t.visit(controller);
  t.visit(storedError);
}
void ReadableStreamController::trace(Tracer& t) {
  Wrapper::trace(t);
  t.visit(stream);
  pull.trace(t);
  cancel.trace(t);
  t.visit(size);
}

namespace {

// Takes them from the reader, for a time in which scripts may run.
void takeRequests(ReadableStreamReader& r, ValueList& out) {
  for (ReadRequest* one : r.requests) out.push(Value::cell(one));
  r.requests.clear();
}

ReadRequest* nextRequest(ReadableStream& s) {
  ReadRequest* r = s.reader->requests.front();
  s.reader->requests.pop_front();
  return r;
}
bool hasRequests(const ReadableStream& s) { return s.reader && !s.reader->requests.empty(); }

void initializeReader(Context& c, ReadableStreamReader& r, ReadableStream& s) {
  r.stream = &s;
  s.reader = &r;
  r.closed = newPromise(c.vm());
  if (s.state == ReadableStream::State::Closed) resolvePromise(c.vm(), r.closed, {});
  if (s.state == ReadableStream::State::Errored) rejectQuietly(c, r.closed, s.storedError);
}

}  // namespace

void closeReadable(Context& c, ReadableStream& s) {
  s.state = ReadableStream::State::Closed;
  ReadableStreamReader* const r = s.reader;
  if (!r) return;
  resolvePromise(c.vm(), r->closed, {});
  if (r->isByob()) return;
  ValueList requests(c.vm());
  takeRequests(*r, requests);
  for (const Value v : requests) static_cast<ReadRequest*>(v.asCell())->close(c, {});
}

void errorReadable(Context& c, ReadableStream& s, Value e) {
  s.state = ReadableStream::State::Errored;
  s.storedError = e;
  ReadableStreamReader* const r = s.reader;
  if (!r) return;
  rejectQuietly(c, r->closed, e);
  ValueList requests(c.vm());
  takeRequests(*r, requests);
  for (const Value v : requests) static_cast<ReadRequest*>(v.asCell())->error(c, e);
}

PromiseObject* cancelReadable(Context& c, ReadableStream& s, Value reason) {
  s.isDisturbed = true;
  if (s.state == ReadableStream::State::Closed) return resolvedWith(c, {});
  if (s.state == ReadableStream::State::Errored) return rejectedWith(c, s.storedError);
  closeReadable(c, s);
  if (ReadableStreamReader* r = s.reader; r && r->isByob()) {
    ValueList requests(c.vm());
    takeRequests(*r, requests);
    for (const Value v : requests) static_cast<ReadRequest*>(v.asCell())->close(c, {});
  }
  return after(c, s.controller->cancelSteps(c, reason), [](VM&, Args&) -> Value { return {}; }, nullptr, {});
}

ReadableStreamReader* acquireReader(Context& c, ReadableStream& s, bool isByob) {
  auto* r = c.make<ReadableStreamReader>(isByob ? Id::ReadableStreamBYOBReader : Id::ReadableStreamDefaultReader);
  initializeReader(c, *r, s);
  return r;
}

void releaseReader(Context& c, ReadableStreamReader& r) {
  ReadableStream& s = *r.stream;
  Object* const e = typeErrorObject(c, "the reader has been released");
  if (s.state != ReadableStream::State::Readable) r.closed = newPromise(c.vm());
  rejectQuietly(c, r.closed, e);
  s.controller->releaseSteps();
  s.reader = nullptr;
  r.stream = nullptr;
  ValueList requests(c.vm());
  takeRequests(r, requests);
  for (const Value v : requests) static_cast<ReadRequest*>(v.asCell())->error(c, e);
}

void readFrom(Context& c, ReadableStreamReader& r, ReadRequest* request) {
  ReadableStream& s = *r.stream;
  s.isDisturbed = true;
  if (s.state == ReadableStream::State::Closed) return request->close(c, {});
  if (s.state == ReadableStream::State::Errored) return request->error(c, s.storedError);
  s.controller->pullSteps(c, request);
}

// ---- Controllers ----

std::optional<double> ReadableStreamController::desiredSize() const {
  if (stream->state == ReadableStream::State::Errored) return std::nullopt;
  return stream->state == ReadableStream::State::Closed ? 0 : highWaterMark - total();
}
void ReadableStreamController::clearAlgorithms() {
  pull.clear();
  cancel.clear();
  size = {};
}

void ReadableStreamController::pullIfNeeded(Context& c) {
  if (!shouldPull()) return;
  if (isPulling) {
    pullsAgain = true;
    return;
  }
  isPulling = true;
  thenNative(c.vm(), pull.run(c, {this}), [](VM& vm, Args& args) -> Value {
    auto* self = held<ReadableStreamController>(args, 0);
    self->isPulling = false;
    if (std::exchange(self->pullsAgain, false)) self->pullIfNeeded(Context::of(vm));
    return {};
  }, [](VM& vm, Args& args) -> Value {
    held<ReadableStreamController>(args, 0)->error(Context::of(vm), args[0]);
    return {};
  }, {this});
}

void ReadableStreamController::start(Context& c, Value startResult) {
  thenNative(c.vm(), resolvedWith(c, startResult), [](VM& vm, Args& args) -> Value {
    auto* self = held<ReadableStreamController>(args, 0);
    self->isStarted = true;
    self->pullIfNeeded(Context::of(vm));
    return {};
  }, [](VM& vm, Args& args) -> Value {
    held<ReadableStreamController>(args, 0)->error(Context::of(vm), args[0]);
    return {};
  }, {this});
}

// ---- Of any values ----

bool DefaultController::shouldPull() const {
  if (!isOpen() || !isStarted) return false;
  return hasRequests(*stream) || *desiredSize() > 0;
}
void DefaultController::close(Context& c) {
  if (!isOpen()) return;
  isClosing = true;
  if (!queue.entries.empty()) return;
  clearAlgorithms();
  closeReadable(c, *stream);
}
void DefaultController::enqueue(Context& c, Value chunk) {
  VM& vm = c.vm();
  if (!isOpen()) return;
  if (hasRequests(*stream)) {
    nextRequest(*stream)->chunk(c, chunk);
  } else {
    const double n = sizeOf(c, size, chunk);
    if (vm.hasException() || !queue.push(vm, chunk, n)) {
      const Value e = vm.takeException();
      error(c, e);
      vm.throwValue(e);
      return;
    }
  }
  pullIfNeeded(c);
}
void DefaultController::error(Context& c, Value e) {
  if (stream->state != ReadableStream::State::Readable) return;
  queue.clear();
  clearAlgorithms();
  errorReadable(c, *stream, e);
}
PromiseObject* DefaultController::cancelSteps(Context& c, Value reason) {
  queue.clear();
  PromiseObject* p = cancel.run(c, {reason});
  clearAlgorithms();
  return p;
}
void DefaultController::pullSteps(Context& c, ReadRequest* r) {
  if (queue.entries.empty()) {
    stream->reader->requests.push_back(r);
    return pullIfNeeded(c);
  }
  const Value v = queue.pop();
  if (isClosing && queue.entries.empty()) {
    clearAlgorithms();
    closeReadable(c, *stream);
  } else {
    pullIfNeeded(c);
  }
  r->chunk(c, v);
}

std::optional<double> ReadableStreamDefaultController_desiredSize(Context&, DefaultController& self) { return self.desiredSize(); }
void ReadableStreamDefaultController_close(Context& c, DefaultController& self) {
  if (!self.isOpen()) return typeError(c, "the stream is closed already");
  self.close(c);
}
void ReadableStreamDefaultController_enqueue(Context& c, DefaultController& self, Value chunk) {
  if (!self.isOpen()) return typeError(c, "the stream takes no more chunks");
  self.enqueue(c, chunk);
}
void ReadableStreamDefaultController_error(Context& c, DefaultController& self, Value e) { self.error(c, e); }

// ---- Of bytes ----

namespace {

struct View {
  ArrayBuffer* buffer = nullptr;
  size_t offset = 0, length = 0;  // in bytes
  std::optional<ElementType> type;
};
bool viewOf(Value v, View& out) {
  if (const auto* t = as<TypedArray>(v)) {
    out = {t->buffer, t->byteOffset, t->length() * elementSize(t->type), t->type};
    return true;
  }
  if (const auto* d = as<DataView>(v)) {
    out = {d->buffer, d->byteOffset, d->isOutOfBounds() ? 0 : d->length(), std::nullopt};
    return true;
  }
  return false;
}
// An argument that has to be a view of an ordinary buffer.
bool readView(Context& c, Value v, View& out) {
  if (!viewOf(v, out)) return typeError(c, "this is no view of a buffer"), false;
  if (out.buffer->isResizable) return typeError(c, "the buffer must not be resizable"), false;
  return true;
}

ArrayBuffer* newBuffer(VM& vm, size_t size) {
  return ArrayBuffer::make(vm, vm.rootShape(vm.intrinsic(Intrinsic::ArrayBufferPrototype)), static_cast<double>(size));
}
// The bytes in another buffer; who had this one cannot reach them any more. Throws.
ArrayBuffer* transfer(VM& vm, ArrayBuffer* from) {
  if (from->isDetached) return vm.throwTypeError("the buffer has been handed over");
  TRY(ArrayBuffer* to, newBuffer(vm, 0));
  std::swap(to->data, from->data);
  std::swap(to->size, from->size);
  std::swap(to->maxSize, from->maxSize);
  from->detach();
  return to;
}
Object* makeView(VM& vm, std::optional<ElementType> type, ArrayBuffer* b, size_t offset, size_t length) {
  if (!type) return vm.heap().make<DataView>(vm.rootShape(vm.intrinsic(Intrinsic::DataViewPrototype)), b, offset, length, false);
  const auto prototype = static_cast<Intrinsic>(static_cast<size_t>(Intrinsic::Int8ArrayPrototype) + static_cast<size_t>(*type));
  return vm.heap().make<TypedArray>(vm.rootShape(vm.intrinsic(prototype)), *type, b, offset, length / elementSize(*type), false);
}
TypedArray* bytesOf(VM& vm, ArrayBuffer* b, size_t offset, size_t length) {
  return static_cast<TypedArray*>(makeView(vm, ElementType::Uint8, b, offset, length));
}
// What a read gets of its buffer.
Object* filledView(VM& vm, PullInto* p) {
  ArrayBuffer* b = transfer(vm, p->buffer);
  if (vm.hasException()) {  // it is gone
    vm.takeException();
    b = newBuffer(vm, 0);
    return makeView(vm, p->type, b, 0, 0);
  }
  return makeView(vm, p->type, b, p->offset, p->filled);
}

}  // namespace

void ReadableStreamBYOBRequest::trace(Tracer& t) {
  Wrapper::trace(t);
  t.visit(controller);
  t.visit(view);
}
void ByteController::trace(Tracer& t) {
  ReadableStreamController::trace(t);
  for (const Chunk& one : queue) t.visit(one.buffer);
  for (const PullInto* p : pending) t.visit(p);
  t.visit(byobRequest);
}

bool ByteController::shouldPull() const {
  if (stream->state != ReadableStream::State::Readable || isClosing || !isStarted) return false;
  return hasRequests(*stream) || *desiredSize() > 0;
}
void ByteController::invalidateRequest() {
  if (!byobRequest) return;
  byobRequest->controller = nullptr;
  byobRequest->view = nullptr;
  byobRequest = nullptr;
}
void ByteController::clearPending() {
  invalidateRequest();
  pending.clear();
}
void ByteController::error(Context& c, Value e) {
  if (stream->state != ReadableStream::State::Readable) return;
  clearPending();
  queue.clear();
  queued = 0;
  clearAlgorithms();
  errorReadable(c, *stream, e);
}
PromiseObject* ByteController::cancelSteps(Context& c, Value reason) {
  clearPending();
  queue.clear();
  queued = 0;
  PromiseObject* p = cancel.run(c, {reason});
  clearAlgorithms();
  return p;
}
void ByteController::releaseSteps() {
  if (pending.empty()) return;
  pending.front()->reader = PullInto::For::Nobody;
  pending.resize(1);
}

void ByteController::enqueueChunk(ArrayBuffer* b, size_t offset, size_t length) {
  queue.push_back({b, offset, length});
  queued += length;
}
bool ByteController::enqueueClone(Context& c, ArrayBuffer* b, size_t offset, size_t length) {
  VM& vm = c.vm();
  ArrayBuffer* copy = newBuffer(vm, length);
  if (vm.hasException()) {
    const Value e = vm.takeException();
    error(c, e);
    return vm.throwValue(e);
  }
  if (length > 0) std::memcpy(copy->data, b->data + offset, length);
  enqueueChunk(copy, 0, length);
  return true;
}
// What was read for somebody who has gone.
bool ByteController::enqueueDetached(Context& c, PullInto* p) {
  if (p->filled > 0 && !enqueueClone(c, p->buffer, p->offset, p->filled)) return false;
  pending.pop_front();
  return true;
}

void ByteController::afterTaking(Context& c) {
  if (queued == 0 && isClosing) {
    clearAlgorithms();
    return closeReadable(c, *stream);
  }
  pullIfNeeded(c);
}
void ByteController::serveFromQueue(Context& c, ReadRequest* r) {
  const Chunk one = queue.front();
  queue.pop_front();
  queued -= one.length;
  afterTaking(c);
  r->chunk(c, bytesOf(c.vm(), one.buffer, one.offset, one.length));
}

void ByteController::close(Context& c) {
  VM& vm = c.vm();
  if (isClosing || stream->state != ReadableStream::State::Readable) return;
  if (queued > 0) {
    isClosing = true;
    return;
  }
  if (!pending.empty() && pending.front()->filled % pending.front()->elementSize != 0) {
    Object* const e = typeErrorObject(c, "the last element is not complete");
    error(c, e);
    vm.throwValue(e);
    return;
  }
  clearAlgorithms();
  closeReadable(c, *stream);
}

void ByteController::enqueue(Context& c, Value v) {
  VM& vm = c.vm();
  if (isClosing || stream->state != ReadableStream::State::Readable) return;
  View view;
  viewOf(v, view);
  ArrayBuffer* const b = transfer(vm, view.buffer);
  if (vm.hasException()) return;
  if (!pending.empty()) {
    PullInto* const first = pending.front();
    if (first->buffer->isDetached) return typeError(c, "the buffer of the request has been handed over");
    invalidateRequest();
    first->buffer = transfer(vm, first->buffer);
    if (vm.hasException()) return;
    if (first->reader == PullInto::For::Nobody && !enqueueDetached(c, first)) return;
  }
  if (stream->reader && !stream->reader->isByob()) {
    while (hasRequests(*stream) && queued > 0) serveFromQueue(c, nextRequest(*stream));
    if (hasRequests(*stream)) {
      if (!pending.empty()) pending.pop_front();
      nextRequest(*stream)->chunk(c, bytesOf(vm, b, view.offset, view.length));
    } else {
      enqueueChunk(b, view.offset, view.length);
    }
  } else if (stream->reader) {
    enqueueChunk(b, view.offset, view.length);
    ValueList filled(vm);
    fillAll(filled);
    commitAll(c, filled);
  } else {
    enqueueChunk(b, view.offset, view.length);
  }
  pullIfNeeded(c);
}
void ByteController::enqueueBytes(Context& c, std::string_view bytes) {
  if (!bytes.empty()) enqueue(c, bytesArray(c, bytes));
}

// Whether it has enough then.
bool ByteController::fill(PullInto* p) {
  const size_t most = p->filled + std::min(queued, p->length - p->filled);
  const size_t aligned = most - most % p->elementSize;
  const bool isReady = aligned >= p->least;
  size_t left = (isReady ? aligned : most) - p->filled;
  while (left > 0) {
    Chunk& one = queue.front();
    const size_t n = std::min(left, one.length);
    // Whoever had the buffers cannot reach them; still, never write outside.
    if (one.buffer->size < one.offset + n || p->buffer->size < p->offset + p->filled + n) return isReady;
    std::memcpy(p->buffer->data + p->offset + p->filled, one.buffer->data + one.offset, n);
    one.offset += n;
    one.length -= n;
    if (one.length == 0) queue.pop_front();
    queued -= n;
    p->filled += n;
    left -= n;
  }
  return isReady;
}
void ByteController::fillAll(ValueList& out) {
  while (!pending.empty() && queued > 0) {
    PullInto* const p = pending.front();
    if (!fill(p)) return;
    pending.pop_front();
    out.push(Value::cell(p));
  }
}
void ByteController::commit(Context& c, PullInto* p) {
  if (!hasRequests(*stream)) return;
  const bool isDone = stream->state == ReadableStream::State::Closed;
  Object* const view = filledView(c.vm(), p);
  ReadRequest* const r = nextRequest(*stream);
  isDone ? r->close(c, view) : r->chunk(c, view);
}
void ByteController::commitAll(Context& c, const ValueList& list) {
  for (const Value v : list) commit(c, static_cast<PullInto*>(v.asCell()));
}

void ByteController::pullSteps(Context& c, ReadRequest* r) {
  VM& vm = c.vm();
  if (queued > 0) return serveFromQueue(c, r);
  if (autoAllocate > 0) {
    ArrayBuffer* const b = newBuffer(vm, autoAllocate);
    if (vm.hasException()) return r->error(c, vm.takeException());
    auto* p = vm.heap().make<PullInto>();
    p->buffer = b;
    p->bufferLength = p->length = autoAllocate;
    p->least = 1;
    pending.push_back(p);
  }
  stream->reader->requests.push_back(r);
  pullIfNeeded(c);
}

void ByteController::pullInto(Context& c, Value v, size_t least, ReadRequest* r) {
  VM& vm = c.vm();
  View view;
  viewOf(v, view);
  auto* p = vm.heap().make<PullInto>();
  p->type = view.type;
  p->elementSize = view.type ? elementSize(*view.type) : 1;
  p->offset = view.offset;
  p->length = view.length;
  p->least = least * p->elementSize;
  p->reader = PullInto::For::Byob;
  p->buffer = transfer(vm, view.buffer);
  if (vm.hasException()) return r->error(c, vm.takeException());
  p->bufferLength = p->buffer->size;
  if (!pending.empty()) {
    pending.push_back(p);
    stream->reader->requests.push_back(r);
    return;
  }
  if (stream->state == ReadableStream::State::Closed) return r->close(c, makeView(vm, p->type, p->buffer, p->offset, 0));
  if (queued > 0) {
    if (fill(p)) {
      Object* const filled = filledView(vm, p);
      afterTaking(c);
      return r->chunk(c, filled);
    }
    if (isClosing) {
      Object* const e = typeErrorObject(c, "there are not enough bytes for an element");
      error(c, e);
      return r->error(c, e);
    }
  }
  pending.push_back(p);
  stream->reader->requests.push_back(r);
  pullIfNeeded(c);
}

void ByteController::respondInternally(Context& c, size_t written) {
  PullInto* const first = pending.front();
  invalidateRequest();
  ValueList filled(c.vm());
  if (stream->state == ReadableStream::State::Closed) {
    if (first->reader == PullInto::For::Nobody) pending.pop_front();
    if (stream->reader && stream->reader->isByob()) {
      while (filled.size() < stream->reader->requests.size() && !pending.empty()) {
        filled.push(Value::cell(pending.front()));
        pending.pop_front();
      }
      commitAll(c, filled);
    }
  } else {
    first->filled += written;
    if (first->reader == PullInto::For::Nobody) {
      if (!enqueueDetached(c, first)) return;
      fillAll(filled);
      commitAll(c, filled);
    } else if (first->filled >= first->least) {
      pending.pop_front();
      if (const size_t rest = first->filled % first->elementSize; rest > 0) {
        if (!enqueueClone(c, first->buffer, first->offset + first->filled - rest, rest)) return;
        first->filled -= rest;
      }
      fillAll(filled);
      commit(c, first);
      commitAll(c, filled);
    }
  }
  pullIfNeeded(c);
}
void ByteController::respond(Context& c, size_t written) {
  VM& vm = c.vm();
  PullInto* const first = pending.front();
  if (stream->state == ReadableStream::State::Closed) {
    if (written != 0) return typeError(c, "the stream is closed, so nothing can have been written");
  } else {
    if (written == 0) return typeError(c, "nothing has been written");
    if (first->filled + written > first->length) return void(vm.throwRangeError("this is more than there is room for"));
  }
  first->buffer = transfer(vm, first->buffer);
  if (!vm.hasException()) respondInternally(c, written);
}
void ByteController::respondWithView(Context& c, Value v) {
  VM& vm = c.vm();
  PullInto* const first = pending.front();
  View view;
  viewOf(v, view);
  if (stream->state == ReadableStream::State::Closed) {
    if (view.length != 0) return typeError(c, "the stream is closed, so nothing can have been written");
  } else if (view.length == 0) {
    return typeError(c, "nothing has been written");
  }
  if (first->offset + first->filled != view.offset) return void(vm.throwRangeError("the view starts elsewhere"));
  if (first->bufferLength != view.buffer->size) return void(vm.throwRangeError("the buffer has another size"));
  if (first->filled + view.length > first->length) return void(vm.throwRangeError("this is more than there is room for"));
  first->buffer = transfer(vm, view.buffer);
  if (!vm.hasException()) respondInternally(c, view.length);
}
ReadableStreamBYOBRequest* ByteController::request(Context& c) {
  if (byobRequest || pending.empty()) return byobRequest;
  const PullInto* const p = pending.front();
  auto* r = c.make<ReadableStreamBYOBRequest>(Id::ReadableStreamBYOBRequest);
  r->view = bytesOf(c.vm(), p->buffer, p->offset + p->filled, p->length - p->filled);
  r->controller = this;
  return byobRequest = r;
}

ReadableStreamBYOBRequest* ReadableByteStreamController_byobRequest(Context& c, ByteController& self) { return self.request(c); }
std::optional<double> ReadableByteStreamController_desiredSize(Context&, ByteController& self) { return self.desiredSize(); }
void ReadableByteStreamController_close(Context& c, ByteController& self) {
  if (self.isClosing || self.stream->state != ReadableStream::State::Readable) return typeError(c, "the stream is closed already");
  self.close(c);
}
void ReadableByteStreamController_enqueue(Context& c, ByteController& self, Value chunk) {
  View view;
  if (!readView(c, chunk, view)) return;
  if (view.length == 0 || view.buffer->size == 0) return typeError(c, "the chunk is empty");
  if (self.isClosing || self.stream->state != ReadableStream::State::Readable) return typeError(c, "the stream takes no more chunks");
  self.enqueue(c, chunk);
}
void ReadableByteStreamController_error(Context& c, ByteController& self, Value e) { self.error(c, e); }

Value ReadableStreamBYOBRequest_view(Context&, ReadableStreamBYOBRequest& self) { return self.view ? Value(self.view) : Value::null(); }
void ReadableStreamBYOBRequest_respond(Context& c, ReadableStreamBYOBRequest& self, double written) {
  if (!self.controller) return typeError(c, "there was an answer already");
  if (self.view->buffer->isDetached) return typeError(c, "the buffer has been handed over");
  self.controller->respond(c, static_cast<size_t>(written));
}
void ReadableStreamBYOBRequest_respondWithNewView(Context& c, ReadableStreamBYOBRequest& self, Value v) {
  View view;
  if (!readView(c, v, view)) return;
  if (!self.controller) return typeError(c, "there was an answer already");
  if (view.buffer->isDetached) return typeError(c, "the buffer has been handed over");
  self.controller->respondWithView(c, v);
}

// ---- Making them ----

ReadableStream* makeReadable(Context& c, Value startResult, Algorithm pull, Algorithm cancel, double highWaterMark, Value size) {
  auto* s = c.make<ReadableStream>(Id::ReadableStream);
  auto* d = c.make<DefaultController>(Id::ReadableStreamDefaultController);
  s->controller = d;
  d->stream = s;
  d->pull = pull;
  d->cancel = cancel;
  d->highWaterMark = highWaterMark;
  d->size = size;
  d->start(c, startResult);
  return s;
}
ReadableStream* makeByteStream(Context& c, Algorithm pull, Algorithm cancel) {
  auto* s = c.make<ReadableStream>(Id::ReadableStream);
  auto* b = c.make<ByteController>(Id::ReadableByteStreamController);
  s->controller = b;
  b->stream = s;
  b->pull = pull;
  b->cancel = cancel;
  b->start(c, {});
  return s;
}

ReadableStream* ReadableStream_new(Context& c, Value source, Value strategy) {
  VM& vm = c.vm();
  if (!source.isUndefined() && !source.isObject()) return vm.throwTypeError("the source must be an object");
  Strategy given;
  if (!given.read(c, strategy)) return nullptr;
  TRY(const Value allocate, member(vm, source, "autoAllocateChunkSize"));
  double chunkSize = -1;
  if (!allocate.isUndefined()) {
    TRY(chunkSize, toNumber(vm, allocate));
    chunkSize = std::trunc(chunkSize);
    if (!(chunkSize >= 0 && chunkSize <= 9007199254740991.0)) return vm.throwTypeError("'autoAllocateChunkSize' is out of range");
  }
  TRY(const Value cancel, functionMember(vm, source, "cancel"));
  TRY(const Value pull, functionMember(vm, source, "pull"));
  TRY(const Value start, functionMember(vm, source, "start"));
  TRY(const Value type, member(vm, source, "type"));
  if (!type.isUndefined()) {
    TRY(const std::string name, toText(vm, type));
    if (name != "bytes") return vm.throwTypeError("the type of a source can only be 'bytes'");
    if (!given.size.isUndefined()) return vm.throwRangeError("a stream of bytes cannot have a function for sizes");
  }
  const bool isBytes = !type.isUndefined();
  double mark = 0;
  if (!given.mark(c, isBytes ? 0 : 1, mark)) return nullptr;
  if (isBytes && chunkSize == 0) return vm.throwTypeError("'autoAllocateChunkSize' must not be 0");
  auto* s = c.make<ReadableStream>(Id::ReadableStream);
  ReadableStreamController* k = nullptr;
  if (isBytes) {
    auto* b = c.make<ByteController>(Id::ReadableByteStreamController);
    if (chunkSize > 0) b->autoAllocate = static_cast<size_t>(chunkSize);
    k = b;
  } else {
    k = c.make<DefaultController>(Id::ReadableStreamDefaultController);
  }
  s->controller = k;
  k->stream = s;
  k->highWaterMark = mark;
  k->size = given.size;
  k->pull = {pull, source};
  k->cancel = {cancel, source};
  Value result;
  if (!start.isUndefined()) {
    TRY(result, call(vm, start, source, {k}));
  }
  k->start(c, result);
  return s;
}

namespace {

Value takeIterated(VM& vm, Args& args) {
  if (!args[0].isObject()) return vm.throwTypeError("the iterator gives no object");
  auto* s = static_cast<ReadableStream*>(held<Object>(args, 0)->get(vm, vm.names.value).asObject());
  auto* d = static_cast<DefaultController*>(s->controller);
  TRY(const Value done, args[0].asObject()->get(vm, vm.names.done));
  if (toBoolean(done)) {
    d->close(Context::of(vm));
    return {};
  }
  TRY(const Value value, args[0].asObject()->get(vm, vm.names.value));
  d->enqueue(Context::of(vm), value);
  return {};
}
// The functions of a stream from an iterator. That, its next() and an object with the stream, which
// is made after them, are what they hold.
Value pullIterator(VM& vm, Args& args) {
  TRY(const Value next, call(vm, captured(args, 1), captured(args, 0), {}));
  Context& c = Context::of(vm);
  return after(c, resolvedWith(c, next), takeIterated, nullptr, {captured(args, 2)});
}
Value cancelIterator(VM& vm, Args& args) {
  TRY(const Value method, getMethod(vm, captured(args, 0), vm.names.return_));
  if (method.isUndefined()) return {};
  TRY(const Value result, call(vm, method, captured(args, 0), {args[0]}));
  Context& c = Context::of(vm);
  return after(c, resolvedWith(c, result), [](VM& v, Args& a) -> Value {
    if (!a[0].isObject()) return v.throwTypeError("the iterator gives no object");
    return {};
  }, nullptr, {});
}

}  // namespace

ReadableStream* ReadableStream_from(Context& c, Value iterable) {
  VM& vm = c.vm();
  if (!iterable.isObject()) return vm.throwTypeError("this is no object that can be gone through");
  TRY(const Iterator it, getIterator(vm, iterable, IteratorKind::Async));
  Object* const holder = vm.object();
  ReadableStream* const s = makeReadable(c, {}, native(c, pullIterator, {it.object, it.next, holder}), native(c, cancelIterator, {it.object}), 0);
  holder->setDirect(vm, vm.names.value, s);
  return s;
}

bool ReadableStream_locked(Context&, ReadableStream& self) { return isLocked(self); }
Value ReadableStream_cancel(Context& c, ReadableStream& self, Value reason) {
  if (isLocked(self)) return refused(c, "the stream has a reader");
  return cancelReadable(c, self, reason);
}

namespace {
ReadableStreamReader* checkedReader(Context& c, ReadableStream& s, bool isByob) {
  if (isLocked(s)) return c.vm().throwTypeError("the stream has a reader already");
  if (isByob && !s.controller->isA(Id::ReadableByteStreamController)) return c.vm().throwTypeError("this is no stream of bytes");
  return acquireReader(c, s, isByob);
}
}  // namespace

Value ReadableStream_getReader(Context& c, ReadableStream& self, Value options) {
  VM& vm = c.vm();
  if (!isDictionary(vm, options, "the argument")) return {};
  TRY(const Value mode, member(vm, options, "mode"));
  if (mode.isUndefined()) return toJs(c, checkedReader(c, self, false));
  TRY(const std::string name, toText(vm, mode));
  if (name != "byob") return vm.throwTypeError("the mode of a reader can only be 'byob'");
  return toJs(c, checkedReader(c, self, true));
}

// ---- Readers ----

namespace {
// For read(), which gives a promise.
class PromiseRequest final : public ReadRequest {
 public:
  explicit PromiseRequest(PromiseObject* p) : promise_(p) {}
  void trace(Tracer& t) override { t.visit(promise_); }
  void chunk(Context& c, Value v) override { resolvePromise(c.vm(), promise_, c.vm().iterResult(v, false)); }
  void close(Context& c, Value v) override { resolvePromise(c.vm(), promise_, c.vm().iterResult(v, true)); }
  void error(Context& c, Value e) override { rejectPromise(c.vm(), promise_, e); }

 private:
  PromiseObject* const promise_;
};
}  // namespace

ReadableStreamReader* ReadableStreamDefaultReader_new(Context& c, ReadableStream* stream) { return checkedReader(c, *stream, false); }
ReadableStreamReader* ReadableStreamBYOBReader_new(Context& c, ReadableStream* stream) { return checkedReader(c, *stream, true); }
Value ReadableStreamGenericReader_closed(Context&, ReadableStreamReader& self) { return self.closed; }
Value ReadableStreamGenericReader_cancel(Context& c, ReadableStreamReader& self, Value reason) {
  if (!self.stream) return refused(c, "the reader has been released");
  return cancelReadable(c, *self.stream, reason);
}
Value ReadableStreamDefaultReader_read(Context& c, ReadableStreamReader& self) {
  if (!self.stream) return refused(c, "the reader has been released");
  PromiseObject* p = newPromise(c.vm());
  readFrom(c, self, c.vm().heap().make<PromiseRequest>(p));
  return p;
}
void ReadableStreamDefaultReader_releaseLock(Context& c, ReadableStreamReader& self) {
  if (self.stream) releaseReader(c, self);
}

namespace {
void readInto(Context& c, ReadableStreamReader& r, Value view, size_t least, ReadRequest* request) {
  r.stream->isDisturbed = true;
  if (r.stream->state == ReadableStream::State::Errored) return request->error(c, r.stream->storedError);
  static_cast<ByteController*>(r.stream->controller)->pullInto(c, view, least, request);
}
}  // namespace

Value ReadableStreamBYOBReader_read(Context& c, ReadableStreamReader& self, Value v, Value options) {
  VM& vm = c.vm();
  View view;
  if (!readView(c, v, view)) return {};
  if (!isDictionary(vm, options, "the options")) return {};
  TRY(const Value min, member(vm, options, "min"));
  double least = 1;
  if (!min.isUndefined()) {
    TRY(least, toNumber(vm, min));
    least = std::trunc(least);
    if (!(least >= 0 && least <= 9007199254740991.0)) return vm.throwTypeError("'min' is out of range");
  }
  if (view.buffer->isDetached) return vm.throwTypeError("the buffer has been handed over");
  if (view.length == 0 || view.buffer->size == 0) return vm.throwTypeError("the view is empty");
  if (least == 0) return vm.throwTypeError("'min' must not be 0");
  if (least > static_cast<double>(view.length / (view.type ? elementSize(*view.type) : 1))) return vm.throwRangeError("'min' is larger than the view");
  if (!self.stream) return vm.throwTypeError("the reader has been released");
  PromiseObject* p = newPromise(vm);
  readInto(c, self, v, static_cast<size_t>(least), vm.heap().make<PromiseRequest>(p));
  return p;
}
void ReadableStreamBYOBReader_releaseLock(Context& c, ReadableStreamReader& self) {
  if (self.stream) releaseReader(c, self);
}

namespace {
class CollectRequest final : public ReadRequest {
 public:
  CollectRequest(ReadableStreamReader* r, PromiseObject* p) : reader_(r), promise_(p) {}
  void trace(Tracer& t) override {
    t.visit(reader_);
    t.visit(promise_);
  }
  void chunk(Context& c, Value v) override {
    const auto* a = as<TypedArray>(v);
    if (!a || a->type != ElementType::Uint8) return fail(c, "a chunk is no Uint8Array");
    const size_t n = a->length();
    if (bytes_.size() + n > kMaxRead) return fail(c, "this is too much");
    if (n > 0) bytes_.append(reinterpret_cast<const char*>(a->data()), n);
    // Not at once, as a long queue would need as much of the stack.
    inMicrotask(c, [](VM& vm, Args& args) -> Value {
      auto* self = static_cast<CollectRequest*>(args[0].asCell());
      if (self->reader_->stream) readFrom(Context::of(vm), *self->reader_, self);
      return {};
    }, Value::cell(this));
  }
  void close(Context& c, Value) override {
    const Value all = bytesArray(c, std::exchange(bytes_, {}));
    if (c.vm().hasException()) return rejectPromise(c.vm(), promise_, c.vm().takeException());
    fulfillPromise(c.vm(), promise_, all);  // whatever scripts have done to Object.prototype
  }
  void error(Context& c, Value e) override { rejectPromise(c.vm(), promise_, e); }

 private:
  void fail(Context& c, const char* message) {
    Object* const e = typeErrorObject(c, message);
    rejectPromise(c.vm(), promise_, e);
    cancelReadable(c, *reader_->stream, e)->isHandled = true;
  }
  ReadableStreamReader* const reader_;
  PromiseObject* const promise_;
  std::string bytes_;
};
}  // namespace

PromiseObject* readAllBytes(Context& c, ReadableStream& s) {
  PromiseObject* p = newPromise(c.vm());
  ReadableStreamReader* r = acquireReader(c, s);
  readFrom(c, *r, c.vm().heap().make<CollectRequest>(r, p));
  return p;
}

void finishBytes(Context& c, ReadableStream& s) {
  auto& b = *static_cast<ByteController*>(s.controller);
  b.close(c);
  if (!b.pending.empty()) b.respond(c, 0);
  if (c.vm().hasException()) c.vm().takeException();  // the stream says it
}

// ---- Two streams from one ----

namespace {

class Tee final : public Cell {
 public:
  Tee() : Cell(CellKind::Other) {}
  void trace(Tracer& t) override {
    t.visit(stream);
    t.visit(reader);
    t.visit(cancelled);
    for (int i = 0; i < 2; ++i) {
      t.visit(branch[i]);
      t.visit(reason[i]);
    }
  }
  bool isDone() const { return isCancelled[0] && isCancelled[1]; }
  ReadableStream* stream = nullptr;
  ReadableStreamReader* reader = nullptr;
  ReadableStream* branch[2] = {};
  bool isCancelled[2] = {}, readsAgain[2] = {};
  Value reason[2];
  PromiseObject* cancelled = nullptr;
  bool isReading = false, clones = false;

  DefaultController& any(int i) { return *static_cast<DefaultController*>(branch[i]->controller); }
  ByteController& bytes(int i) { return *static_cast<ByteController*>(branch[i]->controller); }
  void finish(Context& c) {
    if (!isDone()) resolvePromise(c.vm(), cancelled, {});
  }
  void cancelAll(Context& c, Value with) { resolvePromise(c.vm(), cancelled, cancelReadable(c, *stream, with)); }
  void failBoth(Context& c, Value e) {
    branch[0]->controller->error(c, e);
    branch[1]->controller->error(c, e);
  }
};

template <int I>
Value cancelBranch(VM& vm, Args& args) {
  auto* t = heldCell<Tee>(args, 0);
  t->isCancelled[I] = true;
  t->reason[I] = args[0];
  if (t->isDone()) t->cancelAll(Context::of(vm), vm.arrayFrom({t->reason[0], t->reason[1]}));
  return t->cancelled;
}

// Of any values. A copy for the second one, if that is asked for.
Value copyOf(Context& c, Value v) {
  VM& vm = c.vm();
  Message m;
  const ValueList none(vm);
  return pack(c, v, none, m) ? unpack(c, std::move(m)) : Value();
}

Value pullAny(VM& vm, Args& args);
class TeeRequest final : public ReadRequest {
 public:
  explicit TeeRequest(Tee* t) : tee_(t) {}
  void trace(Tracer& t) override { t.visit(tee_); }
  void chunk(Context& c, Value v) override {
    inMicrotask(c, [](VM& vm, Args& args) -> Value {
      Context& cc = Context::of(vm);
      auto* t = static_cast<Tee*>(args[0].asCell());
      t->readsAgain[0] = false;
      Value second = args[1];
      if (!t->isCancelled[1] && t->clones) {
        second = copyOf(cc, second);
        if (vm.hasException()) {
          const Value e = vm.takeException();
          t->failBoth(cc, e);
          t->cancelAll(cc, e);
          return {};
        }
      }
      if (!t->isCancelled[0]) t->any(0).enqueue(cc, args[1]);
      if (!t->isCancelled[1]) t->any(1).enqueue(cc, second);
      if (vm.hasException()) vm.takeException();  // the branch says it
      t->isReading = false;
      if (t->readsAgain[0]) t->any(0).pull.run(cc, {});
      return {};
    }, Value::cell(tee_), v);
  }
  void close(Context& c, Value) override {
    tee_->isReading = false;
    for (int i = 0; i < 2; ++i) {
      if (!tee_->isCancelled[i]) tee_->any(i).close(c);
    }
    tee_->finish(c);
  }
  void error(Context&, Value) override { tee_->isReading = false; }

 private:
  Tee* const tee_;
};
void readForTee(Context& c, Tee* t) {
  t->isReading = true;
  readFrom(c, *t->reader, c.vm().heap().make<TeeRequest>(t));
}
Value pullAny(VM& vm, Args& args) {
  auto* t = heldCell<Tee>(args, 0);
  if (t->isReading) {
    t->readsAgain[0] = true;
  } else {
    readForTee(Context::of(vm), t);
  }
  return {};
}

// Of bytes. The buffer of one branch is given to the stream, and the other gets a copy.
void pullBytes(Context& c, Tee* t, int i);

void forwardErrors(Context& c, Tee* t) {
  thenNative(c.vm(), t->reader->closed, [](VM&, Args&) -> Value { return {}; }, [](VM& vm, Args& args) -> Value {
    auto* tee = heldCell<Tee>(args, 0);
    if (captured(args, 1) != Value(tee->reader)) return {};
    tee->failBoth(Context::of(vm), args[0]);
    tee->finish(Context::of(vm));
    return {};
  }, {Value::cell(t), t->reader});
}

void afterBytes(Context& c, Tee* t) {
  if (c.vm().hasException()) c.vm().takeException();  // the branch says it
  t->isReading = false;
  if (t->readsAgain[0]) {
    pullBytes(c, t, 0);
  } else if (t->readsAgain[1]) {
    pullBytes(c, t, 1);
  }
}
// Null if there is not enough memory, which ends all of them.
Value copyBytes(Context& c, Tee* t, Value v) {
  VM& vm = c.vm();
  View view;
  viewOf(v, view);
  const Value copy = bytesArray(c, {reinterpret_cast<const char*>(view.buffer->data) + view.offset, view.length});
  if (!vm.hasException()) return copy;
  const Value e = vm.takeException();
  t->failBoth(c, e);
  t->cancelAll(c, e);
  return Value::null();
}

class ByteTeeRequest final : public ReadRequest {
 public:
  // `into`: the branch whose buffer is filled, or -1.
  ByteTeeRequest(Tee* t, int into) : tee(t), into_(into) {}
  void trace(Tracer& t) override { t.visit(tee); }
  void chunk(Context& c, Value v) override {
    inMicrotask(c, [](VM& vm, Args& args) -> Value {
      static_cast<ByteTeeRequest*>(args[0].asCell())->give(Context::of(vm), args[1]);
      return {};
    }, Value::cell(this), v);
  }
  void close(Context& c, Value v) override {
    Tee* const t = tee;
    t->isReading = false;
    for (const int i : {std::max(into_, 0), 1 - std::max(into_, 0)}) {
      if (!t->isCancelled[i]) t->bytes(i).close(c);
    }
    if (into_ >= 0 && !v.isUndefined() && !t->isCancelled[into_]) t->bytes(into_).respondWithView(c, v);
    if (into_ < 0 || !v.isUndefined()) {
      for (int i = 0; i < 2; ++i) {
        if (i != into_ && !(into_ >= 0 && t->isCancelled[i]) && !t->bytes(i).pending.empty()) t->bytes(i).respond(c, 0);
      }
    }
    if (c.vm().hasException()) c.vm().takeException();
    t->finish(c);
  }
  void error(Context&, Value) override { tee->isReading = false; }

 private:
  void give(Context& c, Value v) {
    Tee* const t = tee;
    t->readsAgain[0] = t->readsAgain[1] = false;
    if (into_ < 0) {
      Value second = v;
      if (!t->isCancelled[0] && !t->isCancelled[1]) {
        second = copyBytes(c, t, v);
        if (second.isNull()) return;
      }
      if (!t->isCancelled[0]) t->bytes(0).enqueue(c, v);
      if (!t->isCancelled[1]) t->bytes(1).enqueue(c, second);
    } else {
      const int other = 1 - into_;
      Value copy;
      if (!t->isCancelled[other]) {
        copy = copyBytes(c, t, v);
        if (copy.isNull()) return;
      }
      if (!t->isCancelled[into_]) t->bytes(into_).respondWithView(c, v);
      if (!t->isCancelled[other]) t->bytes(other).enqueue(c, copy);
    }
    afterBytes(c, t);
  }
  Tee* const tee;
  const int into_;
};

void changeReader(Context& c, Tee* t, bool isByob) {
  if (t->reader->isByob() == isByob) return;
  releaseReader(c, *t->reader);
  t->reader = acquireReader(c, *t->stream, isByob);
  forwardErrors(c, t);
}
void pullBytes(Context& c, Tee* t, int i) {
  if (t->isReading) {
    t->readsAgain[i] = true;
    return;
  }
  t->isReading = true;
  if (const ReadableStreamBYOBRequest* r = t->bytes(i).request(c)) {
    TypedArray* const view = r->view;
    changeReader(c, t, true);
    readInto(c, *t->reader, view, 1, c.vm().heap().make<ByteTeeRequest>(t, i));
  } else {
    changeReader(c, t, false);
    readFrom(c, *t->reader, c.vm().heap().make<ByteTeeRequest>(t, -1));
  }
}
template <int I>
Value pullBranch(VM& vm, Args& args) {
  pullBytes(Context::of(vm), heldCell<Tee>(args, 0), I);
  return {};
}

}  // namespace

std::pair<ReadableStream*, ReadableStream*> teeReadable(Context& c, ReadableStream& s, bool clonesForSecond) {
  auto* t = c.vm().heap().make<Tee>();
  const Value held = Value::cell(t);
  t->stream = &s;
  t->clones = clonesForSecond;
  t->cancelled = newPromise(c.vm());
  t->reader = acquireReader(c, s);
  if (s.controller->isA(Id::ReadableByteStreamController)) {
    t->branch[0] = makeByteStream(c, native(c, pullBranch<0>, {held}), native(c, cancelBranch<0>, {held}));
    t->branch[1] = makeByteStream(c, native(c, pullBranch<1>, {held}), native(c, cancelBranch<1>, {held}));
    forwardErrors(c, t);
    return {t->branch[0], t->branch[1]};
  }
  const Algorithm pull = native(c, pullAny, {held});
  t->branch[0] = makeReadable(c, {}, pull, native(c, cancelBranch<0>, {held}));
  t->branch[1] = makeReadable(c, {}, pull, native(c, cancelBranch<1>, {held}));
  forwardErrors(c, t);
  return {t->branch[0], t->branch[1]};
}

Value ReadableStream_tee(Context& c, ReadableStream& self) {
  if (isLocked(self)) return c.vm().throwTypeError("the stream has a reader");
  const auto [a, b] = teeReadable(c, self, false);
  return c.vm().arrayFrom({a, b});
}

// ---- Going through a stream ----

namespace {

class StreamIterator final : public Wrapper {
 public:
  explicit StreamIterator(Shape* shape) : Wrapper(shape, Id::ReadableStreamAsyncIterator) {}
  void trace(Tracer& t) override {
    Wrapper::trace(t);
    t.visit(reader);
    t.visit(ongoing);
  }
  ReadableStreamReader* reader = nullptr;
  PromiseObject* ongoing = nullptr;
  bool preventCancel = false, isFinished = false, isAtEnd = false;
};

class IteratorRequest final : public ReadRequest {
 public:
  IteratorRequest(StreamIterator* i, PromiseObject* p) : iterator_(i), promise_(p) {}
  void trace(Tracer& t) override {
    t.visit(iterator_);
    t.visit(promise_);
  }
  void chunk(Context& c, Value v) override { resolvePromise(c.vm(), promise_, v); }
  void close(Context& c, Value) override {
    iterator_->isAtEnd = true;
    releaseReader(c, *iterator_->reader);
    resolvePromise(c.vm(), promise_, {});
  }
  void error(Context& c, Value e) override {
    releaseReader(c, *iterator_->reader);
    rejectPromise(c.vm(), promise_, e);
  }

 private:
  StreamIterator* const iterator_;
  PromiseObject* const promise_;
};

Value nextStep(VM& vm, Args& args) {
  Context& c = Context::of(vm);
  auto* it = held<StreamIterator>(args, 0);
  if (it->isFinished) return resolvedWith(c, vm.iterResult(Value(), true));
  PromiseObject* next = newPromise(vm);
  readFrom(c, *it->reader, vm.heap().make<IteratorRequest>(it, next));
  return after(c, next, [](VM& v, Args& a) -> Value {
    auto* self = held<StreamIterator>(a, 0);
    self->ongoing = nullptr;
    if (!self->isAtEnd) return v.iterResult(a[0], false);
    self->isFinished = true;
    return v.iterResult(Value(), true);
  }, [](VM& v, Args& a) -> Value {
    auto* self = held<StreamIterator>(a, 0);
    self->ongoing = nullptr;
    self->isFinished = true;
    return v.throwValue(a[0]);
  }, {it});
}
Value returnStep(VM& vm, Args& args) {
  Context& c = Context::of(vm);
  auto* it = held<StreamIterator>(args, 0);
  const Value value = captured(args, 1);
  if (it->isFinished) return resolvedWith(c, vm.iterResult(value, true));
  it->isFinished = true;
  PromiseObject* const p = it->preventCancel ? resolvedWith(c, {}) : cancelReadable(c, *it->reader->stream, value);
  releaseReader(c, *it->reader);
  return after(c, p, [](VM& v, Args& a) -> Value { return v.iterResult(captured(a, 0), true); }, nullptr, {value});
}

Value step(VM& vm, Args& args, NativeCode code) {
  Context& c = Context::of(vm);
  StreamIterator* const it = objectOf<StreamIterator>(c, args.thisValue, Id::ReadableStreamAsyncIterator);
  if (!it) return refused(c, "'this' is no iterator of a stream");
  if (it->ongoing) {
    it->ongoing = after(c, it->ongoing, code, code, {it, args[0]});
  } else {
    it->ongoing = static_cast<PromiseObject*>(call(vm, makeClosure(vm, code, 0, {it, args[0]}), Value(), {}).asObject());
  }
  return it->ongoing;
}

Value streamValues(VM& vm, Args& args) {
  Context& c = Context::of(vm);
  auto* s = objectOf<ReadableStream>(c, args.thisValue, Id::ReadableStream);
  if (!s) return illegal(vm, "ReadableStream", "values");
  if (!isDictionary(vm, args[0], "the options")) return {};
  TRY(const Value prevent, member(vm, args[0], "preventCancel"));
  if (isLocked(*s)) return vm.throwTypeError("the stream has a reader already");
  auto* it = vm.heap().make<StreamIterator>(vm.rootShape(c.findSingle("ReadableStreamAsyncIterator")));
  it->reader = acquireReader(c, *s);
  it->preventCancel = toBoolean(prevent);
  return it;
}

}  // namespace

void installStreams(Context& c, Object* prototype) {
  VM& vm = c.vm();
  Object* const p = c.single("ReadableStreamAsyncIterator", [&] { return vm.objectWith(vm.intrinsic(Intrinsic::AsyncIteratorPrototype)); });
  p->setDirect(vm, vm.names.next, vm.function([](VM& v, Args& args) -> Value { return step(v, args, nextStep); }, "next", 0), kDefault);
  p->setDirect(vm, vm.names.return_, vm.function([](VM& v, Args& args) -> Value { return step(v, args, returnStep); }, "return", 1), kDefault);
  defineTag(vm, p, "ReadableStream AsyncIterator");
  Object* const values = vm.function(streamValues, "values", 0);
  prototype->setDirect(vm, vm.key("values"), values, kDefault);
  prototype->setDirect(vm, vm.symbols.asyncIterator, values, kHidden);
}

}  // namespace twb::bindings
