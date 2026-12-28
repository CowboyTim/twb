#pragma once

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "bindings/context.h"
#include "bindings/import_map.h"
#include "js/module.h"

namespace twb::bindings {

// Finds, loads and runs the scripts of a document in the order in which HTML
// says that they have to run.
class Scripts {
 public:
  explicit Scripts(Context& c) : c_(c) {}
  ~Scripts();

  // The attribute that says where a script is, if there is one. An SVG script has
  // it elsewhere, and one in some other namespace is something else.
  static const std::string* urlOf(const dom::Element& script);

  // A script that the parser has read to its end. Returns whether parsing can go
  // on at once; otherwise Client::resumeParser() is called later.
  bool parsed(dom::Element& script);
  // Scripts that came into the document otherwise. They run in run().
  void inserted(dom::Element& script) { inserted_.push_back(&script); }
  bool hasInserted() const { return !inserted_.empty(); }
  void runInserted();

  // The parser has seen the end. Runs what waited for that, and then fires
  // DOMContentLoaded.
  void parsingEnded();
  void sheetsLoaded();
  // Whether something still has to run before the load event.
  bool isWaiting() const { return !isContentLoaded_ || pendingAsync_ > 0 || parserBlocking_ != nullptr; }

  dom::Element* current() const { return current_; }
  bool isParserScriptRunning() const { return parserScripts_ > 0; }
  bool isContentLoaded() const { return isContentLoaded_; }
  void restart();  // for document.open()

  // `from` is what the code was loaded from. Only modules have a `referrer`.
  void importModule(js::Module* referrer, const std::string& from, const std::string& specifier, const std::string& type, uint32_t token);
  // The URL that a name stands for in the module at `base`, or else what is wrong.
  std::optional<std::string> resolveModule(const std::string& base, const std::string& name, std::string& problem) {
    return importMap_.resolve(base, name, problem);
  }
  std::string urlOf(const js::Module* m) const { return m->name; }
  // Runs what a worker consists of. The errors of scripts are reported as always. The answer, which
  // may come later, is false if something was missing or is no module.
  void runWorker(const std::string& source, const std::string& url, bool isModule, FetchRequest::Credentials credentials, std::function<void(bool)> then);
  // Elements that must not be freed.
  void keep(std::vector<dom::Node*>& out) const;
  void trace(js::Tracer& t);

 private:
  std::map<uint32_t, std::function<void(bool)>> evaluations_;  // waiting for runModule()
  uint32_t nextEvaluation_ = 1;
  // How a script is to be loaded. A module passes it on to those that it needs.
  struct Terms {
    FetchRequest::Mode mode = FetchRequest::Mode::NoCors;
    FetchRequest::Credentials credentials = FetchRequest::Credentials::Include;
    url::ReferrerPolicy referrerPolicy = url::ReferrerPolicy::Default;
    csp::Credentials policy = {};
    bool isForOwner = false;  // see FetchRequest
  };

  struct Script {
    dom::Element* element = nullptr;
    bool isModule = false, isReady = false, hasFailed = false, isExternal = false, isMuted = false;
    std::string url, source, charset;
    uint32_t fetch = 0;
    Terms terms;
    js::Module* module = nullptr;
    js::Value error;  // for a module that can't run, although all of it was found
    enum class When : uint8_t { Now, Blocking, Deferred, Async, InOrder } when = When::Now;
  };
  using ScriptPtr = std::shared_ptr<Script>;

  // One module, which may still be loading, and who waits for it.
  struct Entry {
    js::Module* module = nullptr;
    bool isLoading = true, hasFailed = false;
    bool isMissing = false;  // rather than wrong
    js::Value error;
    Terms terms;
    std::vector<std::function<void()>> waiting;
  };

  ScriptPtr prepare(dom::Element& e);
  void load(const ScriptPtr& s);
  void ready(const ScriptPtr& s);
  void execute(const ScriptPtr& s);
  bool canRun(const Script& s) const;
  // done, if any, gets whether the module was evaluated without a rejection, once that is known.
  void runModule(js::Module* m, std::function<void(bool)> done = nullptr);
  // The end of an evaluation that runModule() waits for: `id` is what it was given.
  void evaluated(uint32_t id, bool ok);
  void runBlocking();
  void runDeferred();
  void runInOrder();

  static Terms termsOf(const dom::Element& e, bool isModule);
  Entry& entry(const std::string& url, const std::string& type, const Terms& terms);
  // Those of the module with this name, which is the URL it was loaded from.
  Terms termsOfModule(const js::Module* m) const;
  void parseModule(Entry& e, const std::string& url, const std::string& type, const std::string& source);
  // Loads all that the module needs, and calls back after that.
  void loadGraph(js::Module* m, std::function<void(bool ok, js::Value error, bool isMissing)> then);
  struct Graph;
  void visitModule(const std::shared_ptr<Graph>& g, js::Module* start);
  void finishOne(const std::shared_ptr<Graph>& g);

  // An error that is only of interest to those who made the page.
  void complain(js::Value error);

  Context& c_;
  ImportMap importMap_;
  std::vector<dom::Element*> inserted_;
  ScriptPtr parserBlocking_;
  std::deque<ScriptPtr> deferred_, inOrder_;
  std::vector<ScriptPtr> all_;  // that have not run yet
  size_t pendingAsync_ = 0;
  bool isParsed_ = false, isContentLoaded_ = false, isRunningDeferred_ = false;
  int parserScripts_ = 0;
  dom::Element* current_ = nullptr;
  std::unordered_map<std::string, std::unique_ptr<Entry>> modules_;
  std::unordered_map<const js::Module*, Terms> terms_;
  // Those of other scripts that have run, by their URL.
  std::unordered_map<std::string, Terms> scriptTerms_;
};

// Whether the `type` attribute stands for JavaScript.
bool isJavaScriptType(std::string_view type);

}  // namespace twb::bindings
