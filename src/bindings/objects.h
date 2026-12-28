#pragma once

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "bindings/context.h"
#include "bindings/streams.h"
#include "bindings/wrapper.h"
#include "html/encoding.h"
#include "url/url.h"

// The classes behind the interfaces that are no nodes.
namespace twb::bindings {

// ---- Events ----

class Event final : public Wrapper {
 public:
  Event(js::Shape* shape, Id i, std::string t, double time) : Wrapper(shape, i), type(std::move(t)), timeStamp(time) {}
  void trace(js::Tracer& t) override;

  std::string type;
  EventTarget *target = nullptr, *currentTarget = nullptr;
  dom::Node* targetNode = nullptr;  // `target` is its wrapper then
  // From the target outwards, while it is being sent.
  struct Step {
    dom::Node* node;
    dom::Node* target;   // as seen from here, if this is where that is; else null
    EventTarget* related;  // likewise, or null
    bool isClosedRoot;   // a shadow root that hides what is in it
    bool isInClosedSlot;
  };
  std::vector<Step> path;
  bool endsAtWindow = false;
  uint8_t phase = 0;
  bool bubbles = false, cancelable = false, composed = false, isTrusted = false;
  bool isStopped = false, isStoppedNow = false, isCancelled = false, isInPassive = false;
  bool isInitialised = true, isDispatching = false;
  double timeStamp;
  // What the interfaces derived from Event have, by name.
  std::vector<std::pair<std::string, js::Value>> fields;
  void setField(const char* name, js::Value v);
};
Event* Event_make(Context& c, Id id, const std::string& type, js::Value init);
js::Value field(Context& c, Event& e, std::string_view name);

class AbortSignal final : public EventTarget {
 public:
  using EventTarget::EventTarget;
  void trace(js::Tracer& t) override;
  bool isAborted = false;
  js::Value reason;
  // Done when it is aborted, before the event. What `run` works with has to be in `kept`.
  struct Algorithm {
    js::Value kept;
    std::function<void()> run;
  };
  std::vector<Algorithm> algorithms;
  std::vector<AbortSignal*> dependents;
};
void abortSignal(Context& c, AbortSignal& s, js::Value reason);
class AbortController final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    t.visit(signal);
  }
  AbortSignal* signal = nullptr;
};

// ---- Lists of nodes ----

class Collection final : public Exotic {
 public:
  using Fill = std::function<void(std::vector<dom::Node*>&)>;
  // A live one, which looks again after the document has changed. It must not
  // refer to nodes other than those in the tree of `root`.
  Collection(js::Shape* shape, Id i, dom::Node& r, Fill f) : Exotic(shape, i), root(&r), fill(std::move(f)) {}
  // One that stays the same.
  Collection(js::Shape* shape, Id i) : Exotic(shape, i) {}
  void trace(js::Tracer& t) override;

  const std::vector<dom::Node*>& nodes();
  uint32_t size(Context& c) override;
  js::Value at(Context& c, uint32_t i) override;
  js::Value named(Context& c, js::String* name) override;
  void names(Context& c, js::ValueList& out) override;
  bool areNamesEnumerable() const override { return false; }
  bool setAt(Context& c, uint32_t i, js::Value v) override;

  dom::Node* const root = nullptr;
  js::Object* rootWrapper = nullptr;
  js::ValueArray fixed;  // the wrappers

 private:
  const Fill fill;
  std::vector<dom::Node*> nodes_;
  const dom::Document* document_ = nullptr;
  uint64_t version_ = 0;
};
Collection* makeCollection(Context& c, Id id, dom::Node& root, Collection::Fill fill);
Collection* makeStaticList(Context& c, std::span<dom::Node* const> nodes);
Collection* elementsBelow(Context& c, dom::Node& root, std::function<bool(const dom::Element&)> filter);

class Attr final : public Wrapper {
 public:
  Attr(js::Shape* shape, Id i, dom::Attribute a) : Wrapper(shape, i), attribute(std::move(a)) {}
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    t.visit(owner);
  }
  dom::Element* element() const { return owner ? static_cast<dom::Element*>(owner->node) : nullptr; }
  std::string value() const;
  dom::Attribute attribute;  // its value only while there is no owner
  NodeWrapper* owner = nullptr;
};
class NamedNodeMap final : public Exotic {
 public:
  NamedNodeMap(js::Shape* shape, Id i, NodeWrapper* o) : Exotic(shape, i), owner(o) {}
  void trace(js::Tracer& t) override {
    Exotic::trace(t);
    t.visit(owner);
    for (const Attr* a : attrs) t.visit(a);
  }
  dom::Element& element() const { return static_cast<dom::Element&>(*owner->node); }
  uint32_t size(Context&) override { return static_cast<uint32_t>(element().attributes().size()); }
  js::Value at(Context& c, uint32_t i) override;
  js::Value named(Context& c, js::String* name) override;
  void names(Context& c, js::ValueList& out) override;
  bool areNamesEnumerable() const override { return false; }

  NodeWrapper* const owner;
  std::vector<Attr*> attrs;  // those that were asked for
};
NamedNodeMap* attributesOf(Context& c, dom::Element& e);

class DOMTokenList final : public Exotic {
 public:
  DOMTokenList(js::Shape* shape, Id i, NodeWrapper* o, const char* a) : Exotic(shape, i), owner(o), attribute(a) {}
  void trace(js::Tracer& t) override {
    Exotic::trace(t);
    t.visit(owner);
  }
  dom::Element& element() const { return static_cast<dom::Element&>(*owner->node); }
  std::vector<std::string> tokens() const;
  uint32_t size(Context&) override { return static_cast<uint32_t>(tokens().size()); }
  js::Value at(Context& c, uint32_t i) override;
  NodeWrapper* const owner;
  const char* const attribute;
};
DOMTokenList* tokenList(Context& c, dom::Element& e, const char* attribute);

class Dataset final : public Exotic {
 public:
  Dataset(js::Shape* shape, Id i, NodeWrapper* o) : Exotic(shape, i), owner(o) {}
  void trace(js::Tracer& t) override {
    Exotic::trace(t);
    t.visit(owner);
  }
  dom::Element& element() const { return static_cast<dom::Element&>(*owner->node); }
  bool hasIndices() const override { return false; }
  js::Value named(Context& c, js::String* name) override;
  bool canSetNames() const override { return true; }
  void setNamed(Context& c, js::String* name, js::Value v) override;
  void removeNamed(Context& c, js::String* name) override;
  void names(Context& c, js::ValueList& out) override;
  bool overridesBuiltIns() const override { return true; }
  NodeWrapper* const owner;
};

class DOMImplementation final : public Wrapper {
 public:
  using Wrapper::Wrapper;
};
class DOMException final : public Wrapper {
 public:
  DOMException(js::Shape* shape, Id i, std::string n, std::string m) : Wrapper(shape, i), name(std::move(n)), message(std::move(m)) {}
  const std::string name, message;
};

// ---- Geometry; each of them stands for its read-only version too ----

// An object that may be part of what an attribute of SVG says; see svg.h. Before its
// values are used, read() brings them up to date.
class Part : public Wrapper {
 public:
  using Wrapper::Wrapper;
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    t.visit(holder);
  }
  Wrapper* around() const override { return holder; }
  void read(Context& c) {
    if (holder) refreshAll(c);
  }
  bool mayChange(Context& c);  // has thrown if not
  void changed() {
    if (holder) writeAll();
  }
  Wrapper* holder = nullptr;
  bool isReadOnly = false;

 private:
  void refreshAll(Context& c);
  void writeAll();
};

class DOMPoint final : public Part {
 public:
  DOMPoint(js::Shape* shape, Id i, double x_, double y_, double z_ = 0, double w_ = 1) : Part(shape, i), x(x_), y(y_), z(z_), w(w_) {}
  double x, y, z, w;
};
class DOMRect final : public Part {
 public:
  DOMRect(js::Shape* shape, Id i, double x_, double y_, double w, double h) : Part(shape, i), x(x_), y(y_), width(w), height(h) {}
  double x, y, width, height;
};
DOMRect* makeRect(Context& c, const gfx::Rect& r);
class RectList final : public Exotic {
 public:
  using Exotic::Exotic;
  void trace(js::Tracer& t) override {
    Exotic::trace(t);
    for (const DOMRect* r : rects) t.visit(r);
  }
  uint32_t size(Context&) override { return static_cast<uint32_t>(rects.size()); }
  js::Value at(Context&, uint32_t i) override { return i < rects.size() ? js::Value(rects[i]) : js::Value(); }
  std::vector<DOMRect*> rects;
};
class DOMQuad final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    for (const DOMPoint* p : points) t.visit(p);
  }
  DOMPoint* points[4] = {};
};
class DOMMatrix final : public Part {
 public:
  DOMMatrix(js::Shape* shape, Id i, const css::Matrix& m, bool isFlat) : Part(shape, i), matrix(m), is2D(isFlat) {}
  css::Matrix matrix;
  bool is2D;
};
// From a DOMMatrixInit. Nothing if it has thrown.
struct MatrixInit {
  css::Matrix matrix;
  bool is2D = true;
};
std::optional<MatrixInit> matrixFrom(Context& c, js::Value v);
// The same with the members of a flat one only.
std::optional<css::Matrix> flatMatrixFrom(Context& c, js::Value v);

class MutationRecord final : public Wrapper {
 public:
  MutationRecord(js::Shape* shape, Id i, std::string t) : Wrapper(shape, i), type(std::move(t)) {}
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    for (const auto& [name, v] : fields) t.visit(v);
  }
  const std::string type;
  std::vector<std::pair<const char*, js::Value>> fields;
};
js::Value field(Context& c, MutationRecord& r, std::string_view name);
class MutationObserver final : public Wrapper {
 public:
  MutationObserver(js::Shape* shape, Id i, js::Value f) : Wrapper(shape, i), callback(f) {}
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    t.visit(callback);
    for (const MutationRecord* r : records) t.visit(r);
  }
  const js::Value callback;
  std::vector<MutationRecord*> records;
};

class Walker final : public Wrapper {  // also NodeIterator
 public:
  Walker(js::Shape* shape, Id i, NodeWrapper* r, uint32_t what, js::Value f) : Wrapper(shape, i), root(r), current(r), whatToShow(what), filter(f) {}
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    t.visit(root);
    t.visit(current);
    t.visit(filter);
  }
  ~Walker() override {
    if (known) known->erase(this);
  }
  // A node has gone from its parent, where that came before `next`.
  void removed(dom::Node& gone, dom::Node& parent, dom::Node* previous, dom::Node* next);
  // Those that there are, for a NodeIterator. It stays in what is left of the tree.
  std::shared_ptr<std::set<Walker*>> known;
  NodeWrapper *const root, *current;
  const uint32_t whatToShow;
  const js::Value filter;
  bool isBefore = true, isActive = false;
};

// ---- Styles ----

class MediaListObject;
class RuleObject;
class SheetObject;
class StyleDeclaration final : public Exotic {
 public:
  // The style attribute of the element, or what applies to it.
  StyleDeclaration(js::Shape* shape, Id i, NodeWrapper* o, bool computed, std::optional<css::PseudoElement> p)
      : Exotic(shape, i), owner(o), isComputed(computed), pseudo(p) {}
  // What a rule has between its braces.
  StyleDeclaration(js::Shape* shape, Id i, RuleObject& r) : Exotic(shape, i), rule(&r) {}
  void trace(js::Tracer& t) override;
  dom::Element& element() const { return static_cast<dom::Element&>(*owner->node); }
  uint32_t size(Context& c) override;
  js::Value at(Context& c, uint32_t i) override;
  js::Value named(Context& c, js::String* name) override;
  bool canSetNames() const override { return true; }
  bool canRemoveNames() const override { return false; }
  void setNamed(Context& c, js::String* name, js::Value v) override;

  NodeWrapper* const owner = nullptr;
  RuleObject* const rule = nullptr;  // one of them is there
  const bool isComputed = false;
  const std::optional<css::PseudoElement> pseudo = std::nullopt;
  bool isEmpty = false;  // of a pseudo-element that is not known
};

class RuleList final : public Exotic {
 public:
  RuleList(js::Shape* shape, Id i, std::shared_ptr<css::RuleNode> n, SheetObject* s, RuleObject* p)
      : Exotic(shape, i), node(std::move(n)), sheet(s), parent(p), objects(node->rules().size()) {}
  void trace(js::Tracer& t) override;
  uint32_t size(Context&) override { return static_cast<uint32_t>(objects.size()); }
  js::Value at(Context& c, uint32_t i) override;

  const std::shared_ptr<css::RuleNode> node;  // whose rules these are
  SheetObject* const sheet;
  RuleObject* const parent;          // null for those of the sheet
  std::vector<RuleObject*> objects;  // null until someone asks
};
class SheetObject final : public Wrapper {
 public:
  SheetObject(js::Shape* shape, Id i, std::shared_ptr<css::SheetModel> m) : Wrapper(shape, i), model(std::move(m)) {}
  void trace(js::Tracer& t) override;

  const std::shared_ptr<css::SheetModel> model;
  NodeWrapper* owner = nullptr;   // the element
  RuleObject* import = nullptr;   // or the rule
  const void* maker = nullptr;    // or the document whose scripts have made it; only to compare
  RuleList* rules = nullptr;      // made when asked for
  MediaListObject* media = nullptr;
};
class RuleObject final : public Exotic {
 public:
  RuleObject(js::Shape* shape, Id i, std::shared_ptr<css::RuleNode> n, SheetObject* s, RuleObject* p)
      : Exotic(shape, i), node(std::move(n)), sheet(s), parent(p) {}
  void trace(js::Tracer& t) override;
  bool hasIndices() const override { return id == Id::CSSKeyframesRule; }
  uint32_t size(Context& c) override;
  js::Value at(Context& c, uint32_t i) override;

  const std::shared_ptr<css::RuleNode> node;
  SheetObject* sheet;  // these are null once it has been removed
  RuleObject* parent;
  RuleList* rules = nullptr;
  StyleDeclaration* style = nullptr;
  MediaListObject* media = nullptr;
  SheetObject* imported = nullptr;
};
class MediaListObject final : public Exotic {
 public:
  MediaListObject(js::Shape* shape, Id i, SheetObject* s, RuleObject* r) : Exotic(shape, i), sheet(s), rule(r) {}
  void trace(js::Tracer& t) override;
  uint32_t size(Context& c) override;
  js::Value at(Context& c, uint32_t i) override;
  SheetObject* const sheet;  // or
  RuleObject* const rule;
};
class SheetList final : public Exotic {
 public:
  SheetList(js::Shape* shape, Id i, bool e, NodeWrapper* s = nullptr) : Exotic(shape, i), isEmpty(e), shadow(s) {}
  void trace(js::Tracer& t) override {
    Exotic::trace(t);
    t.visit(shadow);
  }
  std::vector<dom::Element*> owners(Context& c) const;
  uint32_t size(Context& c) override;
  js::Value at(Context& c, uint32_t i) override;
  const bool isEmpty;
  NodeWrapper* const shadow;  // the root whose tree they are in; null: the document
};
class MediaQueryList final : public EventTarget {
 public:
  MediaQueryList(js::Shape* shape, Id i, std::string q, bool m) : EventTarget(shape, i), query(std::move(q)), matches(m) {}
  const std::string query;
  bool matches;
};

class FontFace final : public Wrapper {
 public:
  FontFace(js::Shape* shape, Id i, uint32_t n) : Wrapper(shape, i), number(n) {}
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    t.visit(loaded);
  }
  const uint32_t number;  // that of the client; 0: it has never been valid
  js::PromiseObject* loaded = nullptr;
  FontBook::State known = FontBook::State::Unloaded;
};
class FontFaceSet final : public EventTarget {
 public:
  using EventTarget::EventTarget;
  void trace(js::Tracer& t) override {
    EventTarget::trace(t);
    for (const auto& [number, face] : faces) t.visit(face);
    t.visit(ready);
  }
  FontFace* face(Context& c, uint32_t number);
  std::map<uint32_t, FontFace*> faces;  // those that scripts have seen
  js::PromiseObject* ready = nullptr;
  bool isReady = false, isLoading = false;
  // Since the last time that all was done.
  std::vector<uint32_t> loadingNow;
};

class TimelineObject final : public Wrapper {
 public:
  TimelineObject(js::Shape* shape, Id i, double o) : Wrapper(shape, i), origin(o) {}
  const double origin;  // when it begins
};
// A keyframe as a script gave it.
struct ScriptFrame {
  std::optional<double> offset;
  css::Term easing = css::Term::word("linear");
  std::optional<css::Composite> composite;
  std::vector<std::pair<std::string, std::string>> values;  // by the names that scripts use
  std::string css;                                          // all of them, as declarations
};
class AnimationObject;
class EffectObject final : public Wrapper {
 public:
  EffectObject(js::Shape* shape, Id i, std::shared_ptr<css::Animation> d) : Wrapper(shape, i), data(std::move(d)) {}
  void trace(js::Tracer& t) override;
  // That of the owner, or else one that nothing runs.
  std::shared_ptr<css::Animation> data;
  AnimationObject* owner = nullptr;
  NodeWrapper* targetWrapper = nullptr;  // keeps the element
  std::vector<ScriptFrame> frames;
};
class AnimationObject final : public EventTarget {
 public:
  AnimationObject(js::Shape* shape, Id i, std::shared_ptr<css::Animation> d) : EventTarget(shape, i), data(std::move(d)) {}
  ~AnimationObject() override;
  void trace(js::Tracer& t) override {
    EventTarget::trace(t);
    t.visit(effect);
    t.visit(timeline);
    t.visit(ready);
    t.visit(finished);
  }
  const std::shared_ptr<css::Animation> data;
  std::shared_ptr<std::set<AnimationObject*>> all;  // of the context
  EffectObject* effect = nullptr;                   // null until someone asks, for those of stylesheets
  TimelineObject* timeline = nullptr;
  js::PromiseObject *ready = nullptr, *finished = nullptr;
  bool isReady = false, isFinished = false, isSettling = false;
  std::string name;
};
inline void EffectObject::trace(js::Tracer& t) {
  Wrapper::trace(t);
  t.visit(owner);
  t.visit(targetWrapper);
}

class ValidityState final : public Wrapper {
 public:
  ValidityState(js::Shape* shape, Id i, NodeWrapper* o) : Wrapper(shape, i), owner(o) {}
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    t.visit(owner);
  }
  NodeWrapper* const owner;
};

// ---- The window ----

class Location final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  bool setPrototype(js::VM& vm, js::Object* prototype) override { return getPrototype(vm) == prototype; }
};
class Storage final : public Exotic {
 public:
  Storage(js::Shape* shape, Id i, StorageArea& a) : Exotic(shape, i), area(a) {}
  bool hasIndices() const override { return false; }
  js::Value named(Context& c, js::String* name) override;
  bool canSetNames() const override { return true; }
  void setNamed(Context& c, js::String* name, js::Value v) override;
  void removeNamed(Context& c, js::String* name) override;
  void names(Context& c, js::ValueList& out) override;
  StorageArea& area;
};
class Performance final : public EventTarget {
 public:
  using EventTarget::EventTarget;
};

// ---- The Async Clipboard API, for text only ----

class Clipboard final : public EventTarget {
 public:
  using EventTarget::EventTarget;
};
// What a ClipboardItem holds for one type: a string, a Blob, or a promise of one of those.
class ClipboardItem final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  struct Entry {
    std::string type;
    js::Value data;
  };
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    for (const Entry& e : entries) t.visit(e.data);
  }
  std::vector<Entry> entries;
};

// ---- URLs and loading ----

using Pairs = std::vector<std::pair<std::string, std::string>>;
Pairs parsePairs(std::string_view query);
std::string serializePairs(const Pairs& pairs);

class UrlObject;
class URLSearchParams final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  void trace(js::Tracer& t) override;
  Pairs pairs;
  UrlObject* owner = nullptr;
};
class UrlObject final : public Wrapper {
 public:
  UrlObject(js::Shape* shape, Id i, url::Url u) : Wrapper(shape, i), url(std::move(u)) {}
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    t.visit(params);
  }
  url::Url url;
  URLSearchParams* params = nullptr;
};

class Headers final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  enum class Guard : uint8_t { None, Request, NoCors, Immutable } guard = Guard::None;
  std::vector<HttpHeader> list;  // with names in lower case
};
class Blob final : public Wrapper {  // also File
 public:
  Blob(js::Shape* shape, Id i, Content b, std::string t) : Wrapper(shape, i), content(std::move(b)), type(std::move(t)) {}
  const Content content;
  std::string type, name;
  double lastModified = 0;
};
// Of what scripts can have in memory at once.
inline constexpr size_t kMaxBody = size_t{512} << 20;
// All of it, or null after an exception.
std::shared_ptr<const std::string> readAll(Context& c, const Content& content);

class FormData final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    for (const auto& [name, v] : entries) t.visit(v);
  }
  std::vector<std::pair<std::string, js::Value>> entries;  // strings and files
};

// What Request and Response have in common.
class BodyObject : public Wrapper {
 public:
  using Wrapper::Wrapper;
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    t.visit(headers);
    t.visit(error);
    t.visit(stream);
    t.visit(source);
    for (const Waiting& w : waiting) t.visit(w.promise);
  }
  enum class Form : uint8_t { Text, Json, Buffer, Bytes, Blob, FormData };
  struct Waiting {
    js::PromiseObject* promise;
    Form form;
  };
  Headers* headers = nullptr;
  Content body;
  bool hasBody = false, isUsed = false;
  bool isLoading = false;
  js::Value error;  // if loading has failed
  std::vector<Waiting> waiting;  // until everything is there
  // What is in the body, instead of `body`, once a script has asked for it as a stream or has given one.
  ReadableStream* stream = nullptr;
  ReadableStream* source = nullptr;  // that is to be filled while it loads; another one after clone()
  uint32_t fetch = 0;                // that brings it; 0 if others need that as well
};
class Request final : public BodyObject {
 public:
  using BodyObject::BodyObject;
  void trace(js::Tracer& t) override {
    BodyObject::trace(t);
    t.visit(signal);
    t.visit(blob);
  }
  const Blob* blob = nullptr;  // what the URL stands for, if that is known here
  std::string method = "GET", url;
  std::string mode = "cors", credentials = "same-origin", cache = "default", redirect = "follow", integrity;
  std::string referrer = "about:client", referrerPolicy;
  // Only for the requests of fetch events: what the browser says of the navigation or the destination.
  std::string destination;
  bool isKeptAlive = false, isReload = false, isHistory = false;
  AbortSignal* signal = nullptr;
};
// What an opaque response of a no-cors fetch of a service worker holds back from its script: the real address, status,
// headers and body, which respondWith() and the caches pass on, as the network gave them (see fetch.cc). Scripts see
// the response as opaque, with none of it. The body is a stream, filled as it loads, like the one of a response.
struct OpaqueHold {
  std::string url, statusText, location;
  uint32_t status = 0;
  bool isRedirected = false;
  std::vector<HttpHeader> headers;
  ReadableStream* stream = nullptr;  // null without a body
  ReadableStream* source = nullptr;  // what is filled while it loads; the stream is a branch of it after clone()
};

class Response final : public BodyObject {
 public:
  using BodyObject::BodyObject;
  void trace(js::Tracer& t) override {
    BodyObject::trace(t);
    for (const Response* r : copies) t.visit(r);
    if (hidden) {
      t.visit(hidden->stream);
      t.visit(hidden->source);
    }
  }
  std::vector<Response*> copies;  // that get what is still to come
  std::string type = "default", url, statusText;
  uint32_t status = 200;
  bool isRedirected = false;
  std::shared_ptr<OpaqueHold> hidden;  // of an opaque or opaqueredirect response; see OpaqueHold
};

class XhrUpload final : public EventTarget {
 public:
  using EventTarget::EventTarget;
};
class Xhr final : public EventTarget {
 public:
  using EventTarget::EventTarget;
  void trace(js::Tracer& t) override;
  XhrUpload* upload = nullptr;
  uint32_t state = 0;
  FetchRequest request;
  ResponseHead head;
  std::string body, responseType, overrideType, error;
  bool isSent = false, isWithCredentials = false;
  bool isSync = false;  // only in workers
  bool isUploaded = false;  // so that nothing more is said about that
  uint32_t fetch = 0, timeout = 0;
  uint32_t run = 0;  // grows with every open(), so that old answers are ignored
  double lastProgress = 0;
  js::Value response;  // made from the body, the first time
};
class FileReader final : public EventTarget {
 public:
  enum State : uint32_t { kEmpty, kLoading, kDone };
  using EventTarget::EventTarget;
  void trace(js::Tracer& t) override {
    EventTarget::trace(t);
    t.visit(result);
    t.visit(error);
  }
  uint32_t state = kEmpty;
  js::Value result = js::Value::null(), error = js::Value::null();
  uint32_t run = 0;  // grows with every read, so that the end of older ones is ignored
};
class TextDecoder final : public Wrapper {
 public:
  TextDecoder(js::Shape* shape, Id i, std::string n, bool f, bool b);
  void restart() { decoder = std::make_unique<html::StreamDecoder>(name, isFatal, ignoresBom); }
  const std::string name, encoding;  // the latter for scripts
  const bool isFatal, ignoresBom;
  std::unique_ptr<html::StreamDecoder> decoder;
};
TextDecoder* TextDecoder_new(Context& c, const std::string& label, js::Value options);

// ---- Copies of values, as structuredClone() makes them ----

// Text that parseClone() understands. Throws a DataCloneError for what cannot be copied.
std::string serializeClone(Context& c, js::Value v);
js::Value parseClone(Context& c, const std::string& s);

// For the console.
std::string inspect(Context& c, js::Value v);
void installConsole(Context& c);

// 32 hexadecimal digits with dashes, as crypto.randomUUID() gives them.
std::string randomUuid();
void fillRandom(std::span<uint8_t> out);

// The parts of URLs that scripts can set by themselves.
enum class UrlPart : uint8_t { Protocol, Username, Password, Host, Hostname, Port, Pathname, Search, Hash };
std::string urlPart(const url::Url& u, UrlPart part);
void setUrlPart(url::Url& u, UrlPart part, const std::string& value);

// A new Uint8Array with a buffer of its own.
js::TypedArray* bytesArray(Context& c, std::string_view bytes);
// Of any type, from what is in memory.
js::TypedArray* numberArray(Context& c, js::ElementType type, std::string_view bytes);
js::ArrayBuffer* bufferFrom(Context& c, std::string_view bytes);

// Lets the element handle attributes such as onclick, which it has already.
Id interfaceOf(const dom::Element& e);
Id interfaceOfHtml(const std::string& name);
// Whether a handler with this name on <body> is one of the window.
bool isForwardedToWindow(std::string_view type);

}  // namespace twb::bindings
