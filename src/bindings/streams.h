#pragma once

#include <deque>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include "bindings/wrapper.h"

// The streams of scripts, as in https://streams.spec.whatwg.org. The functions here have
// the steps of that standard; their names are shorter.
namespace twb::bindings {

class MessagePort;
struct PortEnd;
class ReadableStream;
class WritableStream;
class TransformStream;
class ReadableStreamController;
class WritableStreamDefaultWriter;
class AbortSignal;

// ---- Promises ----

js::PromiseObject* resolvedWith(Context& c, js::Value v);
js::PromiseObject* rejectedWith(Context& c, js::Value error);
// Nobody is told that nothing handles it.
void rejectQuietly(Context& c, js::PromiseObject* p, js::Value error);
// A promise for what becomes of the handlers, which find `data` with captured(). Null passes on
// what there was.
js::PromiseObject* after(Context& c, js::PromiseObject* p, js::NativeCode onFulfilled, js::NativeCode onRejected, std::initializer_list<js::Value> data);
// Does it as a microtask, with up to three values as arguments.
void inMicrotask(Context& c, js::NativeCode code, js::Value x, js::Value y = {});

// What a stream does with its source or sink: a function of a script, or one of ours, which
// returns a promise or nothing.
struct Algorithm {
  js::Value function, self;
  bool isNative = false;
  void trace(js::Tracer& t) const {
    t.visit(function);
    t.visit(self);
  }
  void clear() { function = self = {}; }
  js::PromiseObject* run(Context& c, std::initializer_list<js::Value> args) const;
};
Algorithm native(Context& c, js::NativeCode code, std::initializer_list<js::Value> data);

// ---- Strategies and what scripts give ----

// Undefined or null, or an object. Throws.
bool isDictionary(js::VM& vm, js::Value v, const char* what);
// A function with this name in the dictionary, or undefined. Throws.
js::Value functionMember(js::VM& vm, js::Value v, const char* name);

struct Strategy {
  js::Value highWaterMark, size;
  bool read(Context& c, js::Value v);                    // throws
  bool mark(Context& c, double other, double& out) const;  // likewise
};

class QueuingStrategy final : public Wrapper {
 public:
  QueuingStrategy(js::Shape* shape, Id i, double mark) : Wrapper(shape, i), highWaterMark(mark) {}
  const double highWaterMark;
};

struct ValueQueue {
  struct Entry {
    js::Value value;
    double size;
  };
  void trace(js::Tracer& t) const {
    for (const Entry& e : entries) t.visit(e.value);
  }
  bool push(js::VM& vm, js::Value v, double size);  // throws for a size that is none
  js::Value pop();
  void clear() {
    entries.clear();
    total = 0;
  }
  std::deque<Entry> entries;
  double total = 0;
};
// What the function of the strategy says; 1 without any. Throws.
double sizeOf(Context& c, js::Value size, js::Value chunk);

// ---- Reading ----

// What waits for a chunk.
class ReadRequest : public js::Cell {
 public:
  ReadRequest() : Cell(js::CellKind::Other) {}
  virtual void chunk(Context& c, js::Value v) = 0;
  virtual void close(Context& c, js::Value v) = 0;  // the view that was given, or undefined
  virtual void error(Context& c, js::Value e) = 0;
};

class ReadableStreamReader final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  void trace(js::Tracer& t) override;
  bool isByob() const { return id == Id::ReadableStreamBYOBReader; }
  ReadableStream* stream = nullptr;
  js::PromiseObject* closed = nullptr;
  std::deque<ReadRequest*> requests;
};

class ReadableStream final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  void trace(js::Tracer& t) override;
  enum class State : uint8_t { Readable, Closed, Errored } state = State::Readable;
  bool isDisturbed = false;
  ReadableStreamReader* reader = nullptr;  // it is locked while there is one
  ReadableStreamController* controller = nullptr;
  js::Value storedError;
};

// Of either kind.
class ReadableStreamController : public Wrapper {
 public:
  using Wrapper::Wrapper;
  void trace(js::Tracer& t) override;
  virtual js::PromiseObject* cancelSteps(Context& c, js::Value reason) = 0;
  virtual void pullSteps(Context& c, ReadRequest* r) = 0;
  virtual void releaseSteps() = 0;
  virtual void error(Context& c, js::Value e) = 0;
  virtual bool shouldPull() const = 0;
  virtual double total() const = 0;
  std::optional<double> desiredSize() const;
  void pullIfNeeded(Context& c);
  void start(Context& c, js::Value startResult);
  void clearAlgorithms();

  ReadableStream* stream = nullptr;
  double highWaterMark = 0;
  Algorithm pull, cancel;
  js::Value size;
  bool isClosing = false, isPulling = false, pullsAgain = false, isStarted = false;
};

class DefaultController final : public ReadableStreamController {
 public:
  using ReadableStreamController::ReadableStreamController;
  void trace(js::Tracer& t) override {
    ReadableStreamController::trace(t);
    queue.trace(t);
  }
  js::PromiseObject* cancelSteps(Context& c, js::Value reason) override;
  void pullSteps(Context& c, ReadRequest* r) override;
  void releaseSteps() override {}
  void error(Context& c, js::Value e) override;
  bool shouldPull() const override;
  double total() const override { return queue.total; }
  bool isOpen() const { return !isClosing && stream->state == ReadableStream::State::Readable; }
  void close(Context& c);
  void enqueue(Context& c, js::Value chunk);  // throws

  ValueQueue queue;
};

// A buffer that a script has given to be filled, or that we have made for it.
class PullInto final : public js::Cell {
 public:
  PullInto() : Cell(js::CellKind::Other) {}
  void trace(js::Tracer& t) override { t.visit(buffer); }
  js::ArrayBuffer* buffer = nullptr;
  size_t bufferLength = 0, offset = 0, length = 0, filled = 0, least = 0, elementSize = 1;
  std::optional<js::ElementType> type = js::ElementType::Uint8;  // else a DataView
  enum class For : uint8_t { Default, Byob, Nobody } reader = For::Default;
};

class ByteController;
class ReadableStreamBYOBRequest final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  void trace(js::Tracer& t) override;
  ByteController* controller = nullptr;
  js::TypedArray* view = nullptr;
};

class ByteController final : public ReadableStreamController {
 public:
  using ReadableStreamController::ReadableStreamController;
  void trace(js::Tracer& t) override;
  js::PromiseObject* cancelSteps(Context& c, js::Value reason) override;
  void pullSteps(Context& c, ReadRequest* r) override;
  void releaseSteps() override;
  void error(Context& c, js::Value e) override;
  bool shouldPull() const override;
  double total() const override { return static_cast<double>(queued); }
  void close(Context& c);                       // throws
  void enqueue(Context& c, js::Value view);     // throws
  void enqueueBytes(Context& c, std::string_view bytes);
  void pullInto(Context& c, js::Value view, size_t least, ReadRequest* r);
  void respond(Context& c, size_t written);     // throws
  void respondWithView(Context& c, js::Value view);  // throws
  ReadableStreamBYOBRequest* request(Context& c);

  struct Chunk {
    js::ArrayBuffer* buffer;
    size_t offset, length;
  };
  std::deque<Chunk> queue;
  size_t queued = 0;
  size_t autoAllocate = 0;  // 0: does not
  std::deque<PullInto*> pending;
  ReadableStreamBYOBRequest* byobRequest = nullptr;

 private:
  void enqueueChunk(js::ArrayBuffer* b, size_t offset, size_t length);
  bool enqueueClone(Context& c, js::ArrayBuffer* b, size_t offset, size_t length);
  bool enqueueDetached(Context& c, PullInto* p);
  void afterTaking(Context& c);
  void serveFromQueue(Context& c, ReadRequest* r);
  bool fill(PullInto* p);
  void fillAll(js::ValueList& out);
  void commit(Context& c, PullInto* p);
  void commitAll(Context& c, const js::ValueList& list);
  void respondInternally(Context& c, size_t written);
  void invalidateRequest();
  void clearPending();
};

inline bool isLocked(const ReadableStream& s) { return s.reader; }
ReadableStream* makeReadable(Context& c, js::Value startResult, Algorithm pull, Algorithm cancel, double highWaterMark = 1, js::Value size = {});
ReadableStream* makeByteStream(Context& c, Algorithm pull, Algorithm cancel);
void closeReadable(Context& c, ReadableStream& s);
void errorReadable(Context& c, ReadableStream& s, js::Value e);
js::PromiseObject* cancelReadable(Context& c, ReadableStream& s, js::Value reason);
ReadableStreamReader* acquireReader(Context& c, ReadableStream& s, bool isByob = false);
void releaseReader(Context& c, ReadableStreamReader& r);
void readFrom(Context& c, ReadableStreamReader& r, ReadRequest* request);
std::pair<ReadableStream*, ReadableStream*> teeReadable(Context& c, ReadableStream& s, bool clonesForSecond);
// Reads the rest of it, and gives a promise for one Uint8Array.
js::PromiseObject* readAllBytes(Context& c, ReadableStream& s);
// Another stream with what is in this one, which cannot be used any more.
ReadableStream* throughAnother(Context& c, ReadableStream& s);
// What is in it as text, from UTF-8.
ReadableStream* decodedText(Context& c, ReadableStream& s);
// Ends one that is filled with ByteController::enqueueBytes().
void finishBytes(Context& c, ReadableStream& s);
// Adds what scripts go through a stream with.
void installStreams(Context& c, js::Object* prototype);

// ---- Writing ----

class WritableStreamDefaultController final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  void trace(js::Tracer& t) override;
  double desiredSize() const { return highWaterMark - queue.total; }
  bool hasBackpressure() const { return desiredSize() <= 0; }
  void clearAlgorithms();
  void advance(Context& c);
  void error(Context& c, js::Value e);
  void errorIfNeeded(Context& c, js::Value e);

  WritableStream* stream = nullptr;
  ValueQueue queue;
  double highWaterMark = 0;
  js::Value size;
  Algorithm write, close, abort;
  AbortSignal* signal = nullptr;
  bool isStarted = false;
};

class WritableStreamDefaultWriter final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  void trace(js::Tracer& t) override;
  WritableStream* stream = nullptr;
  js::PromiseObject *ready = nullptr, *closed = nullptr;
};

class WritableStream final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  void trace(js::Tracer& t) override;
  bool isClosing() const { return closeRequest || inFlightClose; }
  enum class State : uint8_t { Writable, Closed, Erroring, Errored } state = State::Writable;
  bool hasBackpressure = false;
  js::Value storedError;
  WritableStreamDefaultWriter* writer = nullptr;
  WritableStreamDefaultController* controller = nullptr;
  std::deque<js::PromiseObject*> writeRequests;
  js::PromiseObject *inFlightWrite = nullptr, *closeRequest = nullptr, *inFlightClose = nullptr;
  js::PromiseObject* abortRequest = nullptr;
  js::Value abortReason;
  bool wasErroring = false;  // when it was aborted
};

inline bool isLocked(const WritableStream& s) { return s.writer; }
WritableStream* makeWritable(Context& c, js::Value startResult, Algorithm write, Algorithm close, Algorithm abort, double highWaterMark = 1, js::Value size = {});
js::PromiseObject* abortWritable(Context& c, WritableStream& s, js::Value reason);
js::PromiseObject* closeWritable(Context& c, WritableStream& s);
WritableStreamDefaultWriter* acquireWriter(Context& c, WritableStream& s);
void releaseWriter(Context& c, WritableStreamDefaultWriter& w);
js::PromiseObject* writeTo(Context& c, WritableStreamDefaultWriter& w, js::Value chunk);

struct PipeOptions {
  bool preventClose = false, preventAbort = false, preventCancel = false;
  AbortSignal* signal = nullptr;
};
js::PromiseObject* pipe(Context& c, ReadableStream& from, WritableStream& to, const PipeOptions& options);

// ---- Handing over ----

// Streams whose other end is where the port leads.
ReadableStream* readableFrom(Context& c, MessagePort& port);
WritableStream* writableTo(Context& c, MessagePort& port);
// The ends of what stands for this one elsewhere. From now on it is locked.
std::shared_ptr<PortEnd> handOver(Context& c, ReadableStream& s);
std::shared_ptr<PortEnd> handOver(Context& c, WritableStream& s);

// ---- Both ----

class TransformStreamDefaultController final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  void trace(js::Tracer& t) override;
  void enqueue(Context& c, js::Value chunk);  // throws
  void error(Context& c, js::Value e);
  void terminate(Context& c);
  void clearAlgorithms();
  TransformStream* stream = nullptr;
  js::PromiseObject* finish = nullptr;
  Algorithm transform, flush, cancel;
};

// Also those that have a certain work to do, such as CompressionStream.
class TransformStream final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  void trace(js::Tracer& t) override;
  ReadableStream* readable = nullptr;
  WritableStream* writable = nullptr;
  bool hasBackpressure = false;
  js::PromiseObject* backpressureChange = nullptr;
  TransformStreamDefaultController* controller = nullptr;
  js::Cell* worker = nullptr;  // what our own transformations work with
};

}  // namespace twb::bindings
