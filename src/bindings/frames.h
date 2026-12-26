#pragma once

#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "bindings/wrapper.h"
#include "dom/dom.h"
#include "js/vm.h"

// Documents within documents. Those of one origin can reach into each other, so
// their scripts share a JavaScript engine, a World. All others have one of their
// own: a script cannot even hold an object of another origin.
namespace twb::bindings {

class BroadcastChannel;
class Context;

// What the blob: URLs of one origin stand for, in all windows and workers of a tab. Any
// thread may ask.
class BlobUrls {
 public:
  struct Entry {
    std::string type;
    std::shared_ptr<const std::string> bytes;
  };
  void add(const std::string& url, Entry entry, const void* owner);
  std::optional<Entry> find(const std::string& url) const;
  void remove(const std::string& url);
  void removeOf(const void* owner);

 private:
  mutable std::mutex mutex_;
  std::unordered_map<std::string, std::pair<Entry, const void*>> entries_;
};

class WindowProxy;
struct Observers;  // see mutation.cc

// A place that shows one document after the other: the tab, or an <iframe>.
class Frame : public std::enable_shared_from_this<Frame> {
 public:
  // Whoever loads and shows the documents.
  class Owner {
   public:
    virtual ~Owner() = default;
    // Later, never at once. The one who asks is allowed to.
    virtual void navigateFrame(const std::string& url, bool replace, Context& initiator) = 0;
    // There may be none yet. If it matters, this is the time to make one.
    virtual void needDocument() {}
    virtual void focusFrame() {}
  };

  explicit Frame(Frame* parent = nullptr, dom::Element* element = nullptr) : parent_(parent), element_(element) {
    if (parent_) parent_->children_.push_back(this);
  }
  ~Frame() { close(); }
  Frame(const Frame&) = delete;
  Frame& operator=(const Frame&) = delete;

  // It is not shown any more, nor what is in it.
  void close();
  bool isClosed() const { return isClosed_; }

  Frame* parent() const { return parent_; }  // null for the tab, and once closed
  Frame& top();
  const std::vector<Frame*>& children() const { return children_; }
  Frame* child(std::string_view name) const;
  // Those that scripts can count: not the ones in shadow trees.
  std::vector<Frame*> visibleChildren() const;
  Frame* visibleChild(std::string_view name) const;
  bool isWithin(const Frame& ancestor) const;  // or the same
  dom::Element* element() const { return element_; }

  // The scripts and objects of its document. Null: it has none.
  Context* context();
  Context* knownContext() const { return context_; }  // without asking for one
  void setContext(Context* c) { context_ = c; }

  Owner* owner = nullptr;
  std::string name;

 private:
  Frame* parent_;
  std::vector<Frame*> children_;  // in the order in which they came
  dom::Element* element_;         // in the document of the parent
  Context* context_ = nullptr;
  bool isClosed_ = false;
};

// Documents of one origin in one tab, and the engine that runs their scripts.
class World final : public std::enable_shared_from_this<World>, private js::Host {
 public:
  World();
  ~World() override;

  js::VM& vm() { return vm_; }
  // Between two scripts of a page that is being loaded, what the first has left to do runs.
  void checkpointBetweenScripts();
  // What a change that no generated function has made leads to.
  void afterOperation();
  bool hasCustomElements = false;  // any, by now
  // Those that are open, in the order in which they were made.
  std::shared_ptr<std::vector<BroadcastChannel*>> broadcasts = std::make_shared<std::vector<BroadcastChannel*>>();
  std::shared_ptr<BlobUrls> blobs = std::make_shared<BlobUrls>();
  std::shared_ptr<void> ofClient;  // for whatever that needs
  std::shared_ptr<std::set<Walker*>> iterators = std::make_shared<std::set<Walker*>>();
  // A message, as clone.cc makes it, for all of them with this name but one.
  void broadcast(const std::string& name, const std::string& bytes, const std::string& origin, const BroadcastChannel* from = nullptr);
  // The window of a frame, as scripts here see it.
  WindowProxy* proxy(Frame& frame);

 private:
  friend class Context;
  friend class NodeWrapper;

  // js::Host
  void onRejection(js::PromiseObject* p, bool isHandled) override;
  void loadModule(js::VM& vm, js::Module* referrer, const std::string& from, js::String* specifier, const std::string& type, uint32_t token) override;
  js::String* codeOf(js::VM& vm, js::Value v) override;
  bool allowsCode(js::VM& vm, const TextCode& code) override;
  void fillImportMeta(js::VM& vm, js::Module* m, js::Object* meta) override;

  void checkpoint();
  void purge();
  void trace(js::Tracer& t);
  void traceTree(js::Tracer& t, dom::Node& root);

  // Those whose documents are not shown any more, but that scripts may still
  // hold. They come before the engine, whose wrappers point to their nodes.
  class Gone : public std::vector<std::unique_ptr<Context>> {
   public:
    // One at a time, and off the list before: each looks at all that are on it while it goes.
    ~Gone();
    void free(size_t i);
  };
  Gone gone_;
  js::VM vm_;
  std::vector<Context*> live_;
  std::unordered_map<Frame*, WindowProxy*> proxies_;
  std::unique_ptr<Observers> observers_;
  int depth_ = 0;
  bool isInCheckpoint_ = false;
  // The trees whose wrappers the current collection has seen already.
  std::unordered_set<const dom::Node*> tracedRoots_;
  size_t tracedBy_ = SIZE_MAX;
};

// What one window sees of another. It stays the same when the frame goes on to
// another document. If that is of the same origin, all of it can be reached, and
// otherwise only what the standard lists.
class WindowProxy final : public js::Object {
 public:
  static constexpr js::ObjectClass kClass = js::ObjectClass::Host;
  WindowProxy(js::Shape* shape, World& world, std::shared_ptr<Frame> f);

  // Null if the document is of another origin.
  Context* context() const;
  Frame& frame() const { return *frame_; }

  const void* identity() const override { return frame_.get(); }
  void trace(js::Tracer& t) override;
  bool getOwnProperty(js::VM& vm, js::PropertyKey key, js::PropertyDescriptor& out) override;
  bool defineOwnProperty(js::VM& vm, js::PropertyKey key, const js::PropertyDescriptor& d) override;
  bool hasProperty(js::VM& vm, js::PropertyKey key) override;
  js::Value get(js::VM& vm, js::PropertyKey key, js::Value receiver) override;
  bool set(js::VM& vm, js::PropertyKey key, js::Value value, js::Value receiver) override;
  bool deleteProperty(js::VM& vm, js::PropertyKey key) override;
  void ownKeys(js::VM& vm, js::ValueList& out) override;
  js::Object* getPrototype(js::VM& vm) override;
  bool setPrototype(js::VM& vm, js::Object* prototype) override;
  bool isExtensible(js::VM&) override { return true; }
  bool preventExtensions(js::VM&) override { return false; }
  using Object::get;

 private:
  // What others may see. Value::empty(): nothing with this name, or an exception.
  js::Value visible(js::VM& vm, js::PropertyKey key, bool& isAccessible);
  js::Object* function(js::VM& vm, const char* name);
  js::Thrown refuse(js::VM& vm);

  World& world_;
  const std::shared_ptr<Frame> frame_;
  std::unordered_map<std::string, js::Object*> functions_;
};

// The context of a window or what stands for it. Null for one of another origin.
Context* contextOf(const js::Object& window);
// The one whose script has called the function that is running.
Context& callerOf(js::VM& vm);
// Whether a script may send the frame somewhere else.
bool mayNavigate(Context& c, Frame& target);

// What postMessage() of a window gets after the message. Throws.
bool readPostOptions(Context& c, js::Value options, js::Value list, bool hasList, js::Value& target, js::ValueList& transfer);
// Sends a message, which arrives later. `target` is an origin, "*" or "/". Throws.
void postMessage(Context& from, Frame& to, js::Value message, js::Value target, const js::ValueList& transfer);

}  // namespace twb::bindings
