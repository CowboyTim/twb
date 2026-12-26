#include "bindings/glue.h"
#include "bindings/streams.h"

// The streams that are written to, and pipes from one that is read. See streams.h.
namespace twb::bindings {

using namespace js;

namespace {

template <typename T>
T* held(const Args& args, size_t i) { return static_cast<T*>(captured(args, i).asObject()); }

Object* typeErrorObject(Context& c, const char* message) { return c.vm().makeError(ErrorType::TypeError, message); }
Value refused(Context& c, const char* message) { return rejectedWith(c, typeErrorObject(c, message)); }

// What a writer promises; a new one if the old one is settled already.
void makeRejected(Context& c, PromiseObject*& p, Value e) {
  if (p->state != PromiseObject::State::Pending) p = newPromise(c.vm());
  rejectQuietly(c, p, e);
}

using State = WritableStream::State;

void failClosing(Context& c, WritableStream& s) {
  if (s.closeRequest) rejectPromise(c.vm(), std::exchange(s.closeRequest, nullptr), s.storedError);
  if (s.writer) rejectQuietly(c, s.writer->closed, s.storedError);
}

void finishErroring(Context& c, WritableStream& s) {
  s.state = State::Errored;
  s.controller->queue.clear();
  ValueList requests(c.vm());
  for (PromiseObject* p : std::exchange(s.writeRequests, {})) requests.push(p);
  for (const Value v : requests) rejectPromise(c.vm(), static_cast<PromiseObject*>(v.asObject()), s.storedError);
  if (!s.abortRequest) return failClosing(c, s);
  PromiseObject* const request = std::exchange(s.abortRequest, nullptr);
  const Value reason = std::exchange(s.abortReason, Value());
  if (s.wasErroring) {
    rejectPromise(c.vm(), request, s.storedError);
    return failClosing(c, s);
  }
  PromiseObject* const p = s.controller->abort.run(c, {reason});
  s.controller->clearAlgorithms();
  thenNative(c.vm(), p, [](VM& vm, Args& args) -> Value {
    resolvePromise(vm, held<PromiseObject>(args, 1), {});
    failClosing(Context::of(vm), *held<WritableStream>(args, 0));
    return {};
  }, [](VM& vm, Args& args) -> Value {
    rejectPromise(vm, held<PromiseObject>(args, 1), args[0]);
    failClosing(Context::of(vm), *held<WritableStream>(args, 0));
    return {};
  }, {&s, request});
}

void startErroring(Context& c, WritableStream& s, Value reason) {
  s.state = State::Erroring;
  s.storedError = reason;
  if (s.writer) makeRejected(c, s.writer->ready, reason);
  if (!s.inFlightWrite && !s.inFlightClose && s.controller->isStarted) finishErroring(c, s);
}
void dealWithRejection(Context& c, WritableStream& s, Value e) {
  if (s.state == State::Writable) return startErroring(c, s, e);
  finishErroring(c, s);
}

void updateBackpressure(Context& c, WritableStream& s, bool has) {
  if (s.writer && has != s.hasBackpressure) {
    if (has) {
      s.writer->ready = newPromise(c.vm());
    } else {
      resolvePromise(c.vm(), s.writer->ready, {});
    }
  }
  s.hasBackpressure = has;
}

void finishClose(Context& c, WritableStream& s) {
  resolvePromise(c.vm(), std::exchange(s.inFlightClose, nullptr), {});
  if (s.state == State::Erroring) {
    s.storedError = {};
    if (s.abortRequest) resolvePromise(c.vm(), std::exchange(s.abortRequest, nullptr), {});
  }
  s.state = State::Closed;
  if (s.writer) resolvePromise(c.vm(), s.writer->closed, {});
}
void failClose(Context& c, WritableStream& s, Value e) {
  rejectPromise(c.vm(), std::exchange(s.inFlightClose, nullptr), e);
  if (s.abortRequest) rejectPromise(c.vm(), std::exchange(s.abortRequest, nullptr), e);
  dealWithRejection(c, s, e);
}

}  // namespace

// ---- The stream ----

void WritableStream::trace(Tracer& t) {
  Wrapper::trace(t);
  t.visit(storedError);
  t.visit(writer);
  t.visit(controller);
  for (const PromiseObject* p : writeRequests) t.visit(p);
  for (const PromiseObject* p : {inFlightWrite, closeRequest, inFlightClose, abortRequest}) t.visit(p);
  t.visit(abortReason);
}
void WritableStreamDefaultWriter::trace(Tracer& t) {
  Wrapper::trace(t);
  t.visit(stream);
  t.visit(ready);
  t.visit(closed);
}
void WritableStreamDefaultController::trace(Tracer& t) {
  Wrapper::trace(t);
  t.visit(stream);
  queue.trace(t);
  t.visit(size);
  for (const Algorithm* a : {&write, &close, &abort}) a->trace(t);
  t.visit(signal);
}

PromiseObject* abortWritable(Context& c, WritableStream& s, Value reason) {
  if (s.state == State::Closed || s.state == State::Errored) return resolvedWith(c, {});
  abortSignal(c, *s.controller->signal, reason);
  if (s.state == State::Closed || s.state == State::Errored) return resolvedWith(c, {});
  if (s.abortRequest) return s.abortRequest;
  s.wasErroring = s.state == State::Erroring;
  s.abortReason = s.wasErroring ? Value() : reason;
  PromiseObject* const p = s.abortRequest = newPromise(c.vm());
  if (!s.wasErroring) startErroring(c, s, reason);
  return p;
}

PromiseObject* closeWritable(Context& c, WritableStream& s) {
  if (s.state == State::Closed || s.state == State::Errored) return rejectedWith(c, typeErrorObject(c, "the stream is closed already"));
  PromiseObject* const p = s.closeRequest = newPromise(c.vm());
  if (s.writer && s.hasBackpressure && s.state == State::Writable) resolvePromise(c.vm(), s.writer->ready, {});
  s.controller->queue.push(c.vm(), Value::empty(), 0);  // the end
  s.controller->advance(c);
  return p;
}

WritableStreamDefaultWriter* acquireWriter(Context& c, WritableStream& s) {
  auto* w = c.make<WritableStreamDefaultWriter>(Id::WritableStreamDefaultWriter);
  VM& vm = c.vm();
  w->stream = &s;
  s.writer = w;
  w->ready = newPromise(vm);
  w->closed = newPromise(vm);
  switch (s.state) {
    case State::Writable:
      if (s.isClosing() || !s.hasBackpressure) resolvePromise(vm, w->ready, {});
      break;
    case State::Erroring:
      rejectQuietly(c, w->ready, s.storedError);
      break;
    case State::Closed:
      resolvePromise(vm, w->ready, {});
      resolvePromise(vm, w->closed, {});
      break;
    case State::Errored:
      rejectQuietly(c, w->ready, s.storedError);
      rejectQuietly(c, w->closed, s.storedError);
      break;
  }
  return w;
}
void releaseWriter(Context& c, WritableStreamDefaultWriter& w) {
  Object* const e = typeErrorObject(c, "the writer has been released");
  makeRejected(c, w.ready, e);
  makeRejected(c, w.closed, e);
  w.stream->writer = nullptr;
  w.stream = nullptr;
}

PromiseObject* writeTo(Context& c, WritableStreamDefaultWriter& w, Value chunk) {
  VM& vm = c.vm();
  WritableStream& s = *w.stream;
  WritableStreamDefaultController& k = *s.controller;
  double size = sizeOf(c, k.size, chunk);
  if (vm.hasException()) {
    k.errorIfNeeded(c, vm.takeException());
    size = 1;
  }
  if (w.stream != &s) return rejectedWith(c, typeErrorObject(c, "the writer has been released"));
  if (s.state == State::Errored) return rejectedWith(c, s.storedError);
  if (s.isClosing() || s.state == State::Closed) return rejectedWith(c, typeErrorObject(c, "the stream is closed"));
  if (s.state == State::Erroring) return rejectedWith(c, s.storedError);
  PromiseObject* const p = newPromise(vm);
  s.writeRequests.push_back(p);
  if (!k.queue.push(vm, chunk, size)) {
    k.errorIfNeeded(c, vm.takeException());
    return p;
  }
  if (!s.isClosing() && s.state == State::Writable) updateBackpressure(c, s, k.hasBackpressure());
  k.advance(c);
  return p;
}

// ---- The controller ----

void WritableStreamDefaultController::clearAlgorithms() {
  write.clear();
  close.clear();
  abort.clear();
  size = {};
}
void WritableStreamDefaultController::error(Context& c, Value e) {
  clearAlgorithms();
  startErroring(c, *stream, e);
}
void WritableStreamDefaultController::errorIfNeeded(Context& c, Value e) {
  if (stream->state == State::Writable) error(c, e);
}

void WritableStreamDefaultController::advance(Context& c) {
  WritableStream& s = *stream;
  if (!isStarted || s.inFlightWrite) return;
  if (s.state == State::Erroring) return finishErroring(c, s);
  if (queue.entries.empty()) return;
  const Value next = queue.entries.front().value;
  if (next.isEmpty()) {
    s.inFlightClose = std::exchange(s.closeRequest, nullptr);
    queue.pop();
    PromiseObject* const p = close.run(c, {});
    clearAlgorithms();
    thenNative(c.vm(), p, [](VM& vm, Args& args) -> Value {
      finishClose(Context::of(vm), *held<WritableStream>(args, 0));
      return {};
    }, [](VM& vm, Args& args) -> Value {
      failClose(Context::of(vm), *held<WritableStream>(args, 0), args[0]);
      return {};
    }, {&s});
    return;
  }
  s.inFlightWrite = s.writeRequests.front();
  s.writeRequests.pop_front();
  thenNative(c.vm(), write.run(c, {next, this}), [](VM& vm, Args& args) -> Value {
    Context& cc = Context::of(vm);
    auto* self = held<WritableStreamDefaultController>(args, 0);
    WritableStream& to = *self->stream;
    resolvePromise(vm, std::exchange(to.inFlightWrite, nullptr), {});
    if (!self->queue.entries.empty()) self->queue.pop();
    if (!to.isClosing() && to.state == State::Writable) updateBackpressure(cc, to, self->hasBackpressure());
    self->advance(cc);
    return {};
  }, [](VM& vm, Args& args) -> Value {
    auto* self = held<WritableStreamDefaultController>(args, 0);
    WritableStream& to = *self->stream;
    if (to.state == State::Writable) self->clearAlgorithms();
    rejectPromise(vm, std::exchange(to.inFlightWrite, nullptr), args[0]);
    dealWithRejection(Context::of(vm), to, args[0]);
    return {};
  }, {this});
}

AbortSignal* WritableStreamDefaultController_signal(Context&, WritableStreamDefaultController& self) { return self.signal; }
void WritableStreamDefaultController_error(Context& c, WritableStreamDefaultController& self, Value e) { self.errorIfNeeded(c, e); }

namespace {
WritableStream* prepare(Context& c, double highWaterMark, Value size) {
  auto* s = c.make<WritableStream>(Id::WritableStream);
  auto* k = c.make<WritableStreamDefaultController>(Id::WritableStreamDefaultController);
  s->controller = k;
  k->stream = s;
  k->signal = c.make<AbortSignal>(Id::AbortSignal);
  k->highWaterMark = highWaterMark;
  k->size = size;
  s->hasBackpressure = k->hasBackpressure();
  return s;
}
void start(Context& c, WritableStream& s, Value result) {
  thenNative(c.vm(), resolvedWith(c, result), [](VM& vm, Args& args) -> Value {
    auto* k = held<WritableStreamDefaultController>(args, 0);
    k->isStarted = true;
    k->advance(Context::of(vm));
    return {};
  }, [](VM& vm, Args& args) -> Value {
    auto* k = held<WritableStreamDefaultController>(args, 0);
    k->isStarted = true;
    dealWithRejection(Context::of(vm), *k->stream, args[0]);
    return {};
  }, {s.controller});
}
}  // namespace

WritableStream* makeWritable(Context& c, Value startResult, Algorithm write, Algorithm close, Algorithm abort, double highWaterMark, Value size) {
  WritableStream* s = prepare(c, highWaterMark, size);
  s->controller->write = write;
  s->controller->close = close;
  s->controller->abort = abort;
  start(c, *s, startResult);
  return s;
}

WritableStream* WritableStream_new(Context& c, Value sink, Value strategy) {
  VM& vm = c.vm();
  if (!sink.isUndefined() && !sink.isObject()) return vm.throwTypeError("the sink must be an object");
  Strategy given;
  if (!given.read(c, strategy)) return nullptr;
  TRY(const Value abort, functionMember(vm, sink, "abort"));
  TRY(const Value close, functionMember(vm, sink, "close"));
  TRY(const Value begin, functionMember(vm, sink, "start"));
  TRY(const Value type, member(vm, sink, "type"));
  TRY(const Value write, functionMember(vm, sink, "write"));
  if (!type.isUndefined()) return vm.throwRangeError("a sink cannot have a type");
  double mark = 0;
  if (!given.mark(c, 1, mark)) return nullptr;
  WritableStream* const s = prepare(c, mark, given.size);
  s->controller->write = {write, sink};
  s->controller->close = {close, sink};
  s->controller->abort = {abort, sink};
  Value result;
  if (!begin.isUndefined()) {
    TRY(result, call(vm, begin, sink, {s->controller}));
  }
  start(c, *s, result);
  return s;
}
bool WritableStream_locked(Context&, WritableStream& self) { return isLocked(self); }
Value WritableStream_abort(Context& c, WritableStream& self, Value reason) {
  return isLocked(self) ? refused(c, "the stream has a writer") : abortWritable(c, self, reason);
}
Value WritableStream_close(Context& c, WritableStream& self) {
  if (isLocked(self)) return refused(c, "the stream has a writer");
  return self.isClosing() ? refused(c, "the stream is being closed already") : closeWritable(c, self);
}
WritableStreamDefaultWriter* WritableStreamDefaultWriter_new(Context& c, WritableStream* stream) {
  if (isLocked(*stream)) return c.vm().throwTypeError("the stream has a writer already");
  return acquireWriter(c, *stream);
}
WritableStreamDefaultWriter* WritableStream_getWriter(Context& c, WritableStream& self) { return WritableStreamDefaultWriter_new(c, &self); }

// ---- The writer ----

Value WritableStreamDefaultWriter_closed(Context&, WritableStreamDefaultWriter& self) { return self.closed; }
Value WritableStreamDefaultWriter_ready(Context&, WritableStreamDefaultWriter& self) { return self.ready; }
std::optional<double> WritableStreamDefaultWriter_desiredSize(Context& c, WritableStreamDefaultWriter& self) {
  if (!self.stream) return typeError(c, "the writer has been released"), std::nullopt;
  const State state = self.stream->state;
  if (state == State::Errored || state == State::Erroring) return std::nullopt;
  return state == State::Closed ? 0 : self.stream->controller->desiredSize();
}
Value WritableStreamDefaultWriter_abort(Context& c, WritableStreamDefaultWriter& self, Value reason) {
  return self.stream ? Value(abortWritable(c, *self.stream, reason)) : refused(c, "the writer has been released");
}
Value WritableStreamDefaultWriter_close(Context& c, WritableStreamDefaultWriter& self) {
  if (!self.stream) return refused(c, "the writer has been released");
  return self.stream->isClosing() ? refused(c, "the stream is being closed already") : closeWritable(c, *self.stream);
}
void WritableStreamDefaultWriter_releaseLock(Context& c, WritableStreamDefaultWriter& self) {
  if (self.stream) releaseWriter(c, self);
}
Value WritableStreamDefaultWriter_write(Context& c, WritableStreamDefaultWriter& self, Value chunk) {
  return self.stream ? Value(writeTo(c, self, chunk)) : refused(c, "the writer has been released");
}

// ---- Pipes ----

namespace {

Value nothing(VM&, Args&) { return {}; }

class Pipe final : public Cell {
 public:
  Pipe() : Cell(CellKind::Other) {}
  void trace(Tracer& t) override {
    t.visit(from);
    t.visit(to);
    t.visit(reader);
    t.visit(writer);
    t.visit(signal);
    t.visit(result);
    t.visit(lastWrite);
    t.visit(error);
  }

  void start(Context& c) {
    // What has happened already goes first.
    whenErrored(c, from->state == ReadableStream::State::Errored, from->storedError, reader->closed, SourceError);
    whenErrored(c, to->state == State::Errored, to->storedError, writer->closed, TargetError);
    if (from->state == ReadableStream::State::Closed) {
      sourceClosed(c);
    } else {
      thenNative(c.vm(), reader->closed, [](VM& vm, Args& args) -> Value {
        of(args)->sourceClosed(Context::of(vm));
        return {};
      }, nothing, {Value::cell(this)});
    }
    if (to->isClosing() || to->state == State::Closed) {
      end(c, options.preventCancel ? Nothing : Cancel, true, typeErrorObject(c, "the stream to write to is closed"));
    }
    next(c);
  }

  void abort(Context& c) { end(c, AbortBoth, true, signal->reason); }

  ReadableStream* from = nullptr;
  WritableStream* to = nullptr;
  ReadableStreamReader* reader = nullptr;
  WritableStreamDefaultWriter* writer = nullptr;
  AbortSignal* signal = nullptr;
  PipeOptions options;
  PromiseObject *result = nullptr, *lastWrite = nullptr;

 private:
  enum Cause : uint8_t { SourceError, TargetError };
  enum Action : uint8_t { Nothing, Abort, Cancel, Close, AbortBoth };

  static Pipe* of(const Args& args) { return static_cast<Pipe*>(captured(args, 0).asCell()); }

  void whenErrored(Context& c, bool isErrored, Value e, PromiseObject* closed, Cause cause) {
    if (isErrored) return failed(c, cause, e);
    thenNative(c.vm(), closed, nothing, [](VM& vm, Args& args) -> Value {
      of(args)->failed(Context::of(vm), static_cast<Cause>(captured(args, 1).asInt()), args[0]);
      return {};
    }, {Value::cell(this), static_cast<int32_t>(cause)});
  }
  void failed(Context& c, Cause cause, Value e) {
    if (cause == SourceError) return end(c, options.preventAbort ? Nothing : Abort, true, e);
    end(c, options.preventCancel ? Nothing : Cancel, true, e);
  }
  void sourceClosed(Context& c) { end(c, options.preventClose ? Nothing : Close, false, {}); }

  // Reads one chunk once there is room for it.
  void next(Context& c) {
    if (isEnding) return;
    if (to->state == State::Writable && !to->controller->hasBackpressure()) return readFrom(c, *reader, c.vm().heap().make<Request>(this));
    thenNative(c.vm(), writer->ready, [](VM& vm, Args& args) -> Value {
      of(args)->next(Context::of(vm));
      return {};
    }, nothing, {Value::cell(this)});
  }
  class Request final : public ReadRequest {
   public:
    explicit Request(Pipe* p) : pipe_(p) {}
    void trace(Tracer& t) override { t.visit(pipe_); }
    void chunk(Context& c, Value v) override {
      // Whoever gives the chunk must not see it written before that has returned.
      PromiseObject* const written = newPromise(c.vm());
      pipe_->lastWrite = written;
      written_ = written;
      inMicrotask(c, [](VM& vm, Args& args) -> Value {
        static_cast<Request*>(args[0].asCell())->write(Context::of(vm), args[1]);
        return {};
      }, Value::cell(this), v);
    }
    void close(Context&, Value) override {}
    void error(Context&, Value) override {}

   private:
    void write(Context& c, Value v) {
      if (pipe_->writer->stream) {
        const NativeCode done = [](VM& vm, Args& args) -> Value {
          resolvePromise(vm, held<PromiseObject>(args, 0), {});
          return {};
        };
        thenNative(c.vm(), writeTo(c, *pipe_->writer, v), done, done, {written_});
      } else {
        resolvePromise(c.vm(), written_, {});
      }
      pipe_->next(c);
    }
    Pipe* const pipe_;
    PromiseObject* written_ = nullptr;  // the pipe has it, or nobody needs it
  };

  void end(Context& c, Action a, bool isError, Value e) {
    if (isEnding) return;
    isEnding = true;
    action = a;
    hasError = isError;
    error = e;
    if (to->state == State::Writable && !to->isClosing()) return waitForWrites(c);
    act(c);
  }
  // Until what was read has been written.
  void waitForWrites(Context& c) {
    const NativeCode then = [](VM& vm, Args& args) -> Value {
      Pipe* p = of(args);
      if (captured(args, 1) != Value(p->lastWrite)) {
        p->waitForWrites(Context::of(vm));
      } else {
        p->act(Context::of(vm));
      }
      return {};
    };
    thenNative(c.vm(), lastWrite, then, then, {Value::cell(this), lastWrite});
  }
  void act(Context& c) {
    PromiseObject* p = nullptr;
    switch (action) {
      case Nothing: return finish(c, hasError, error);
      case Abort: p = abortWritable(c, *to, error); break;
      case Cancel: p = cancelReadable(c, *from, error); break;
      case Close:
        if (to->isClosing() || to->state == State::Closed) {
          p = resolvedWith(c, {});
        } else {
          p = to->state == State::Errored ? rejectedWith(c, to->storedError) : closeWritable(c, *to);
        }
        break;
      case AbortBoth: {
        PromiseObject* const first = !options.preventAbort && to->state == State::Writable ? abortWritable(c, *to, error) : resolvedWith(c, {});
        PromiseObject* const second =
            !options.preventCancel && from->state == ReadableStream::State::Readable ? cancelReadable(c, *from, error) : resolvedWith(c, {});
        // Both, but the first error counts.
        p = newPromise(c.vm());
        const NativeCode reject = [](VM& vm, Args& args) -> Value {
          rejectPromise(vm, held<PromiseObject>(args, 0), args[0]);
          return {};
        };
        thenNative(c.vm(), first, [](VM& vm, Args& args) -> Value {
          thenNative(vm, held<PromiseObject>(args, 1), [](VM& v, Args& a) -> Value {
            resolvePromise(v, held<PromiseObject>(a, 0), {});
            return {};
          }, nothing, {captured(args, 0)});
          return {};
        }, reject, {p, second});
        thenNative(c.vm(), second, nothing, reject, {p});
        break;
      }
    }
    thenNative(c.vm(), p, [](VM& vm, Args& args) -> Value {
      of(args)->finish(Context::of(vm), of(args)->hasError, of(args)->error);
      return {};
    }, [](VM& vm, Args& args) -> Value {
      of(args)->finish(Context::of(vm), true, args[0]);
      return {};
    }, {Value::cell(this)});
  }
  void finish(Context& c, bool isError, Value e) {
    releaseWriter(c, *writer);
    releaseReader(c, *reader);
    isError ? rejectPromise(c.vm(), result, e) : resolvePromise(c.vm(), result, {});
    isFinished = true;
  }

  bool isEnding = false, hasError = false;
  Action action = Nothing;
  Value error;

 public:
  bool isFinished = false;
};

bool readOptions(Context& c, Value v, PipeOptions& out) {
  VM& vm = c.vm();
  if (!isDictionary(vm, v, "the options")) return false;
  TRY(const Value abort, member(vm, v, "preventAbort"));
  TRY(const Value cancel, member(vm, v, "preventCancel"));
  TRY(const Value close, member(vm, v, "preventClose"));
  TRY(const Value signal, member(vm, v, "signal"));
  out = {toBoolean(close), toBoolean(abort), toBoolean(cancel), objectOf<AbortSignal>(c, signal, Id::AbortSignal)};
  if (!out.signal && !signal.isUndefined()) return typeError(c, "'signal' is not an AbortSignal"), false;
  return true;
}

}  // namespace

PromiseObject* pipe(Context& c, ReadableStream& from, WritableStream& to, const PipeOptions& options) {
  VM& vm = c.vm();
  auto* p = vm.heap().make<Pipe>();
  p->from = &from;
  p->to = &to;
  p->options = options;
  p->signal = options.signal;
  p->reader = acquireReader(c, from);
  p->writer = acquireWriter(c, to);
  from.isDisturbed = true;
  p->result = newPromise(vm);
  p->lastWrite = resolvedWith(c, {});
  if (p->signal) {
    if (p->signal->isAborted) {
      p->abort(c);
      return p->result;
    }
    p->signal->algorithms.push_back({Value::cell(p), [&c, p] {
      if (!p->isFinished) p->abort(c);
    }});
  }
  p->start(c);
  return p->result;
}

Value ReadableStream_pipeTo(Context& c, ReadableStream& self, WritableStream* destination, Value options) {
  PipeOptions o;
  if (!readOptions(c, options, o)) return {};
  if (isLocked(self)) return refused(c, "the stream has a reader");
  if (isLocked(*destination)) return refused(c, "the stream to write to has a writer");
  return pipe(c, self, *destination, o);
}
ReadableStream* ReadableStream_pipeThrough(Context& c, ReadableStream& self, Value transform, Value options) {
  VM& vm = c.vm();
  if (!isDictionary(vm, transform, "the transformation")) return nullptr;
  TRY(const Value readable, member(vm, transform, "readable"));
  auto* const out = objectOf<ReadableStream>(c, readable, Id::ReadableStream);
  if (!out) return vm.throwTypeError("'readable' is no ReadableStream");
  TRY(const Value writable, member(vm, transform, "writable"));
  auto* const in = objectOf<WritableStream>(c, writable, Id::WritableStream);
  if (!in) return vm.throwTypeError("'writable' is no WritableStream");
  PipeOptions o;
  if (!readOptions(c, options, o)) return nullptr;
  if (isLocked(self)) return vm.throwTypeError("the stream has a reader");
  if (isLocked(*in)) return vm.throwTypeError("the stream to write to has a writer");
  pipe(c, self, *in, o)->isHandled = true;
  return out;
}

}  // namespace twb::bindings
