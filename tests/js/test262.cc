#include <signal.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <new>
#include <set>

#include "js/builtins/builtins.h"
#include "js/module.h"
#include "js/operations.h"
#include "js/vm.h"

// Runs the tests of the standard, each in an engine of its own, in several
// processes. What fails must be in the list of expected failures, and what is
// in there has to fail.
namespace {

using namespace twb;
using namespace twb::js;

// Parts of the language that TWB does not have, or not yet. See docs/PLAN.md.
const std::set<std::string, std::less<>> kExcludedFeatures = {
    // Proposals that are not part of the standard.
    "ShadowRealm", "decorators", "source-phase-imports", "source-phase-imports-module-source", "import-defer",
    "export-defer", "import-text", "import-bytes", "immutable-arraybuffer", "nonextensible-applies-to-private",
    "await-dictionary", "error-stack-accessor", "Iterator.prototype.join", "regexp-buffer-boundaries", "legacy-regexp",
    // Needs threads that share memory, which TWB does not allow.
    "Atomics", "Atomics.pause", "Atomics.waitAsync", "SharedArrayBuffer",
    // Not done yet.
    "Temporal", "explicit-resource-management", "Intl.DurationFormat",
    // No other browser but Safari has it.
    "tail-call-optimization"};

struct Metadata {
  std::vector<std::string> flags, features, includes;
  std::string negativePhase, negativeType;
  bool has(const char* flag) const { return std::find(flags.begin(), flags.end(), flag) != flags.end(); }
};

bool readFile(const std::string& path, std::string& out) {
  std::error_code problem;
  if (!std::filesystem::is_regular_file(path, problem)) return false;
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  out.assign(std::istreambuf_iterator<char>(in), {});
  return true;
}

std::string_view trimmed(std::string_view s) {
  while (!s.empty() && strchr(" \t\r\n", s.front())) s.remove_prefix(1);
  while (!s.empty() && strchr(" \t\r\n", s.back())) s.remove_suffix(1);
  return s;
}

// The little YAML that the tests use.
Metadata parseMetadata(const std::string& text) {
  Metadata m;
  const size_t from = text.find("/*---"), to = text.find("---*/");
  if (from == std::string::npos || to == std::string::npos) return m;
  std::string_view rest(text.data() + from + 5, to - from - 5);
  std::string key;
  while (!rest.empty()) {
    const size_t end = std::min(rest.find_first_of("\r\n"), rest.size());
    const std::string_view line = rest.substr(0, end);
    rest.remove_prefix(std::min(end + 1, rest.size()));
    const std::string_view text2 = trimmed(line);
    if (text2.empty() || text2.front() == '#') continue;
    const auto add = [&](std::string_view item) {
      item = trimmed(item);
      if (item.empty()) return;
      if (key == "flags") m.flags.emplace_back(item);
      if (key == "features") m.features.emplace_back(item);
      if (key == "includes") m.includes.emplace_back(item);
    };
    const auto addList = [&](std::string_view list) {
      while (!list.empty()) {
        const size_t comma = std::min(list.find_first_of(",]"), list.size());
        add(list.substr(0, comma));
        list.remove_prefix(std::min(comma + 1, list.size()));
      }
    };
    if (line.front() != ' ' && line.front() != '-') {
      const size_t colon = line.find(':');
      if (colon == std::string_view::npos) continue;
      key = std::string(line.substr(0, colon));
      std::string_view value = trimmed(line.substr(colon + 1));
      if (!value.empty() && value.front() == '[') addList(value.substr(1));
    } else if (key == "negative") {
      if (text2.starts_with("phase:")) m.negativePhase = std::string(trimmed(text2.substr(6)));
      if (text2.starts_with("type:")) m.negativeType = std::string(trimmed(text2.substr(5)));
    } else if (text2.front() == '-') {
      add(text2.substr(1));
    } else {
      addList(text2);
    }
  }
  return m;
}

// ---- One test ----

class TestHost final : public Host {
 public:
  Module* load(VM& vm, const std::string& file, const std::string& type) {
    const std::string name = file + "|" + type;
    const auto it = modules_.find(name);
    if (it != modules_.end()) return it->second->get();
    std::string text;
    if (!readFile(file, text)) return vm.throwTypeError("cannot read " + file);
    Module* m = nullptr;
    if (type == "json") {
      const Value v = callMethod(vm, vm.realm()->global->get(vm, vm.key("JSON")), vm.key("parse"), {vm.string(text)});
      if (vm.hasException()) return nullptr;
      m = Module::fromValue(vm, v, file);
    } else if (!type.empty()) {
      return vm.throwTypeError("unknown type of module");
    } else {
      m = Module::parse(vm, fromUtf8(text), file);
    }
    if (!m) return nullptr;
    return finish(vm, m, name) ? m : nullptr;
  }
  // Loads what it needs. The test itself is parsed by the caller.
  bool finish(VM& vm, Module* m, const std::string& name) {
    modules_[name] = std::make_unique<Handle<Module>>(vm, m);
    for (const auto& r : m->requests) {
      Module* other = load(vm, resolve(m->name, r.specifier->toUtf8()), r.type);
      if (!other) return false;
      m->requested.push_back(other);
    }
    return true;
  }
  void loadModule(VM& vm, Module* referrer, const std::string&, String* specifier, const std::string& type, uint32_t token) override {
    vm.finishImport(token, load(vm, resolve(referrer ? referrer->name : path, specifier->toUtf8()), type));
  }
  std::string path;  // of the test
  std::string printed;

 private:
  static std::string resolve(const std::string& from, const std::string& to) {
    return (std::filesystem::path(from).parent_path() / to).lexically_normal().string();
  }
  std::map<std::string, std::unique_ptr<Handle<Module>>> modules_;
};

Object* makeTestObject(VM& vm, Realm* realm);

Realm* realmOf(VM& vm, Args& args) { return static_cast<Realm*>(captured(args, 0).asCell()) ? static_cast<Realm*>(captured(args, 0).asCell()) : vm.realm(); }

Object* makeTestObject(VM& vm, Realm* realm) {
  RealmScope scope(vm, realm);
  Object* o = vm.object();
  const auto add = [&](const char* name, NativeCode code, int length) {
    NativeFunction* f = makeNative(vm, code, vm.key(name), length);
    f->data[0] = Value::cell(realm);
    o->setDirect(vm, vm.key(name), f, kHidden);
  };
  o->setDirect(vm, vm.key("global"), realm->global, kHidden);
  add("createRealm", [](VM& v, Args&) -> Value { return makeTestObject(v, v.createRealm()); }, 0);
  add("evalScript", [](VM& v, Args& args) -> Value {
    const String* s = toString(v, args[0]);
    if (v.hasException()) return {};
    RealmScope inner(v, realmOf(v, args));
    return v.runScript(s->toU16(), "evalScript");
  }, 1);
  add("detachArrayBuffer", [](VM& v, Args& args) -> Value {
    auto* b = as<ArrayBuffer>(args[0]);
    if (!b) return v.throwTypeError("not an ArrayBuffer");
    b->detach();
    return Value::null();
  }, 1);
  add("gc", [](VM& v, Args&) -> Value {
    v.heap().collect();
    return {};
  }, 0);
  auto* dda = makeNative(vm, [](VM&, Args&) -> Value { return Value::null(); }, vm.names.empty, 0);
  dda->setHtmlDda();
  o->setDirect(vm, vm.key("IsHTMLDDA"), dda, kHidden);
  return o;
}

std::atomic<VM*> running = nullptr;

std::string describeError(VM& vm, Value e, std::string* type) {
  std::string name;
  if (e.isObject()) {
    const Value c = e.asObject()->get(vm, vm.names.constructor);
    if (!vm.hasException() && c.isObject()) {
      const Value n = c.asObject()->get(vm, vm.names.name);
      if (!vm.hasException() && n.isString()) name = n.asString()->toUtf8();
    }
    if (vm.hasException()) vm.takeException();
  }
  if (type) *type = name;
  std::string text = e.isSymbol() ? "a symbol" : "";
  if (!e.isSymbol()) {
    const String* s = toString(vm, e);
    if (vm.hasException()) {
      vm.takeException();
    } else {
      text = s->toUtf8();
    }
  }
  return text.empty() ? name : text;
}

uint32_t gcStress = 0;

// Returns what is wrong, or nothing.
std::string runOnce(const std::string& root, const std::string& path, const std::string& text, const Metadata& m, bool isStrict) {
  static std::map<std::string, std::u16string> harness;
  auto host = std::make_unique<TestHost>();
  host->path = root + "/" + path;
  VM vm(host.get());
  struct Running {
    explicit Running(VM* v) { running = v; }
    ~Running() { running = nullptr; }
  } guard(&vm);
  vm.heap().setLimit(size_t{1} << 30);
  Object* global = vm.realm()->global;
  defineFunctions(vm, global, {{"print", [](VM& v, Args& args) -> Value {
    const String* s = toString(v, args[0]);
    if (!v.hasException()) static_cast<TestHost&>(v.host()).printed += s->toUtf8() + "\n";
    return {};
  }, 1}});
  global->setDirect(vm, vm.key("$262"), makeTestObject(vm, vm.realm()), kHidden);
  vm.heap().setStress(gcStress);

  const auto finish = [&](std::string problem) {
    host.reset();  // it has handles
    return problem;
  };
  if (!m.has("raw")) {
    std::vector<std::string> files = {"assert.js", "sta.js"};
    if (m.has("async")) files.emplace_back("doneprintHandle.js");
    files.insert(files.end(), m.includes.begin(), m.includes.end());
    for (const std::string& f : files) {
      std::u16string& source = harness[f];
      if (source.empty()) {
        std::string s;
        if (!readFile(root + "/harness/" + f, s)) return finish("cannot read " + f);
        source = fromUtf8(s);
      }
      vm.runScript(source, f);
      if (vm.hasException()) return finish(f + ": " + describeError(vm, vm.takeException(), nullptr));
    }
  }

  std::string phase = "runtime";
  Value error;
  bool hasError = false;
  const auto fail = [&](const char* where) {
    hasError = true;
    phase = where;
    error = vm.takeException();
  };
  if (m.has("module")) {
    Module* module = Module::parse(vm, fromUtf8(text), host->path);
    if (!module) {
      fail("parse");
    } else if (!host->finish(vm, module, host->path + "|") || !module->link(vm)) {
      fail("resolution");
    } else {
      PromiseObject* p = module->evaluate(vm);
      vm.runJobs();
      if (vm.hasException()) {
        fail("runtime");
      } else if (p->state == PromiseObject::State::Rejected) {
        hasError = true;
        error = p->result;
      } else if (p->state == PromiseObject::State::Pending) {
        return finish("the module never ends");
      }
    }
  } else {
    const std::u16string source = (isStrict ? u"\"use strict\";\n" : u"") + fromUtf8(text);
    vm.runScript(source, path);
    if (vm.hasException()) {
      // Tests that must not be parsed fail with something else if they do run.
      fail(m.negativePhase == "parse" ? "parse" : "runtime");
    } else {
      vm.runJobs();
    }
  }
  if (vm.isTerminating()) {
    vm.resetTermination();
    return finish("timeout");
  }
  if (!m.negativeType.empty()) {
    if (!hasError) return finish("should fail with a " + m.negativeType);
    std::string type;
    const std::string what = describeError(vm, error, &type);
    if (type != m.negativeType) return finish("should fail with a " + m.negativeType + ", not with " + what);
    if (phase != m.negativePhase) return finish("should fail in phase " + m.negativePhase + ", not in " + phase);
    return finish("");
  }
  if (hasError) return finish(describeError(vm, error, nullptr));
  if (m.has("async") && host->printed.find("Test262:AsyncTestComplete") == std::string::npos) {
    return finish(host->printed.empty() ? "never calls $DONE" : host->printed);
  }
  return finish("");
}

// ---- All of them ----

enum class Status : uint8_t { Waiting, Skipped, Passed, Failed };
struct Slot {
  std::atomic<Status> status;
  char message[223];
};
struct Shared {
  std::atomic<uint32_t> next;
  struct {
    std::atomic<int64_t> index;  // -1: none
    std::atomic<int64_t> since;
  } workers[256];
  Slot* slots;  // right behind this
};

constexpr int kTimeout = 20;  // seconds; with sanitizers and GC stress tests are slow

int64_t seconds() {
  timespec t{};
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec;
}

void setResult(Slot& s, const std::string& problem) {
  std::snprintf(s.message, sizeof(s.message), "%s", problem.c_str());
  s.status = problem.empty() ? Status::Passed : Status::Failed;
}

int timeout = kTimeout;

void runTest(const std::string& root, const std::string& path, Slot& slot) {
  std::string text;
  if (!readFile(root + "/" + path, text)) return setResult(slot, "cannot read it");
  const Metadata m = parseMetadata(text);
  if (std::any_of(m.features.begin(), m.features.end(), [](const auto& f) { return kExcludedFeatures.contains(f); })) {
    slot.status = Status::Skipped;
    return;
  }
  std::string problem;
  const bool isOnce = m.has("module") || m.has("raw");
  for (const bool isStrict : {false, true}) {
    if (isStrict ? isOnce || m.has("noStrict") : !isOnce && m.has("onlyStrict")) continue;
    itimerval timer{};
    timer.it_value.tv_sec = timeout;
    setitimer(ITIMER_REAL, &timer, nullptr);
    problem = runOnce(root, path, text, m, isStrict);
    timer.it_value.tv_sec = 0;
    setitimer(ITIMER_REAL, &timer, nullptr);
    if (!problem.empty()) {
      if (isStrict) problem = "strict mode: " + problem;
      break;
    }
  }
  setResult(slot, problem);
}

[[noreturn]] void work(Shared* shared, size_t worker, const std::string& root, const std::vector<std::string>& tests) {
  struct sigaction action{};
  action.sa_handler = [](int) {
    if (VM* vm = running.load()) vm->terminate();
  };
  sigaction(SIGALRM, &action, nullptr);
  auto& state = shared->workers[worker];
  for (;;) {
    const uint32_t i = shared->next++;
    if (i >= tests.size()) break;
    state.since = seconds();
    state.index = i;
    runTest(root, tests[i], shared->slots[i]);
    state.index = -1;
  }
  std::fflush(nullptr);
  _exit(0);
}

void runAll(Shared* shared, const std::string& root, const std::vector<std::string>& tests, size_t jobs) {
  std::vector<pid_t> children(jobs, 0);
  const auto start = [&](size_t w) {
    shared->workers[w].index = -1;
    const pid_t pid = fork();
    if (pid == 0) work(shared, w, root, tests);
    children[w] = pid;
  };
  for (size_t w = 0; w < jobs; ++w) start(w);
  size_t left = jobs;
  while (left > 0) {
    int status = 0;
    const pid_t pid = waitpid(-1, &status, WNOHANG);
    if (pid <= 0) {
      for (size_t w = 0; w < jobs; ++w) {
        // Twice in both modes, and some time to end by itself.
        if (children[w] && shared->workers[w].index >= 0 && seconds() - shared->workers[w].since > 2 * timeout + 10) kill(children[w], SIGKILL);
      }
      usleep(20000);
      continue;
    }
    const auto it = std::find(children.begin(), children.end(), pid);
    if (it == children.end()) continue;
    const auto w = static_cast<size_t>(it - children.begin());
    const int64_t i = shared->workers[w].index;
    if (i < 0) {
      *it = 0;
      --left;
      continue;
    }
    setResult(shared->slots[i], WIFSIGNALED(status) ? std::string("crashed: ") + strsignal(WTERMSIG(status)) : "crashed");
    start(w);
  }
}

std::string escaped(std::string s) {
  std::replace(s.begin(), s.end(), '\n', ' ');
  return s;
}

}  // namespace

int main(int argc, char** argv) {
  std::string root, expectedPath, filter;
  size_t jobs = 1, shard = 0, shards = 1, step = 1;
  bool isUpdate = false, isVerbose = false;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const size_t equals = arg.find('=');
    const std::string name = arg.substr(0, equals), value = equals == std::string::npos ? "" : arg.substr(equals + 1);
    const auto number = static_cast<size_t>(std::atoi(value.c_str()));
    if (name == "--test262") root = value;
    else if (name == "--expected") expectedPath = value;
    else if (name == "--filter") filter = value;  // a part of the path
    else if (name == "--jobs") jobs = std::clamp<size_t>(number, 1, 256);
    else if (name == "--gc-stress") gcStress = static_cast<uint32_t>(number);
    else if (name == "--timeout") timeout = static_cast<int>(number);
    else if (name == "--step") step = std::max<size_t>(number, 1);  // only every nth
    else if (name == "--update") isUpdate = true;                    // writes the list
    else if (name == "--verbose") isVerbose = true;
    else if (name == "--shard" && std::sscanf(value.c_str(), "%zu/%zu", &shard, &shards) == 2 && shard < shards) {}
    else {
      std::fprintf(stderr, "unknown argument %s\n", arg.c_str());
      return 2;
    }
  }
  if (root.empty()) {
    std::fprintf(stderr, "usage: test262 --test262=DIR [--expected=FILE] [--filter=TEXT] [--jobs=N] [--shard=I/N] [--step=N]\n"
                         "               [--gc-stress=N] [--timeout=SECONDS] [--update] [--verbose]\n");
    return 2;
  }
  std::vector<std::string> tests;
  for (const char* part : {"annexB", "built-ins", "intl402", "language"}) {
    std::error_code problem;
    for (const auto& e : std::filesystem::recursive_directory_iterator(root + "/test/" + part, problem)) {
      const std::string path = e.path().string().substr(root.size() + 1);
      if (path.ends_with(".js") && path.find("_FIXTURE") == std::string::npos && path.find(filter) != std::string::npos) tests.push_back(path);
    }
    if (problem) {
      std::fprintf(stderr, "cannot read %s/test/%s\n", root.c_str(), part);
      return 2;
    }
  }
  std::sort(tests.begin(), tests.end());
  std::vector<std::string> mine;
  for (size_t i = 0; i < tests.size(); ++i) {
    if (i % step == 0 && i / step % shards == shard) mine.push_back(tests[i]);
  }

  std::set<std::string> expected;
  if (!expectedPath.empty()) {
    std::ifstream in(expectedPath);
    for (std::string line; std::getline(in, line);) {
      if (!line.empty() && line[0] != '#') expected.insert(line);
    }
  }

  const size_t size = sizeof(Shared) + mine.size() * sizeof(Slot);
  void* memory = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (memory == MAP_FAILED) return 2;
  auto* shared = new (memory) Shared;
  shared->slots = reinterpret_cast<Slot*>(shared + 1);
  std::fflush(nullptr);
  runAll(shared, root, mine, jobs);

  size_t passed = 0, skipped = 0, surprises = 0;
  std::vector<std::string> failed;
  for (size_t i = 0; i < mine.size(); ++i) {
    const Slot& s = shared->slots[i];
    if (s.status == Status::Skipped) {
      ++skipped;
      continue;
    }
    const bool isExpected = expected.contains(mine[i]);
    if (s.status == Status::Passed) {
      ++passed;
      if (isExpected && !isUpdate) {
        ++surprises;
        std::printf("PASSES, but is in the list: %s\n", mine[i].c_str());
      }
      continue;
    }
    failed.push_back(mine[i]);
    if (isVerbose || (!isExpected && !isUpdate)) std::printf("FAIL %s: %s\n", mine[i].c_str(), escaped(s.message).c_str());
    if (!isExpected) ++surprises;
  }
  const size_t run = passed + failed.size();
  std::printf("%zu of %zu tests passed (%.2f %%), %zu skipped\n", passed, run, run ? 100.0 * static_cast<double>(passed) / static_cast<double>(run) : 0.0, skipped);
  if (isUpdate) {
    std::ofstream out(expectedPath);
    out << "# Tests of test262 that fail. Written by `test262 --update`.\n";
    for (const std::string& f : failed) out << f << "\n";
    return 0;
  }
  return surprises == 0 ? 0 : 1;
}
