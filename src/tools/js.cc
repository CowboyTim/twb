#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>

#include "js/builtins/builtins.h"
#include "js/module.h"
#include "js/operations.h"
#include "js/vm.h"

// Runs JavaScript from files, from the command line or line by line.
namespace {

using namespace twb;
using namespace twb::js;

bool readFile(const std::string& path, std::string& out) {
  std::error_code problem;
  if (!std::filesystem::is_regular_file(path, problem)) return false;
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  out.assign(std::istreambuf_iterator<char>(in), {});
  return true;
}

std::string textOf(VM& vm, Value v) {
  if (v.isSymbol()) return describe(v);
  const String* s = toString(vm, v);
  if (vm.hasException()) {
    vm.takeException();
    return "(a value without a text)";
  }
  std::string out = s->toUtf8();
  if (v.isObject() && v.asObject()->objectClass() == ObjectClass::Error) {
    const Value stack = v.asObject()->get(vm, vm.names.stack);
    if (vm.hasException()) vm.takeException();
    if (stack.isString()) out += "\n" + stack.asString()->toUtf8();
  }
  return out;
}

// Finds modules in files.
class Shell final : public Host {
 public:
  Module* load(VM& vm, const std::string& path) {
    const auto it = modules_.find(path);
    if (it != modules_.end()) return it->second->get();
    std::string text;
    if (!readFile(path, text)) return vm.throwTypeError("cannot read " + path);
    Module* m = Module::parse(vm, fromUtf8(text), path);
    if (!m) return nullptr;
    modules_[path] = std::make_unique<Handle<Module>>(vm, m);
    for (const auto& r : m->requests) {
      Module* other = load(vm, resolve(path, r.specifier->toUtf8()));
      if (!other) return nullptr;
      m->requested.push_back(other);
    }
    return m;
  }
  void loadModule(VM& vm, Module* referrer, const std::string&, String* specifier, const std::string&, uint32_t token) override {
    vm.finishImport(token, load(vm, resolve(referrer ? referrer->name : "./", specifier->toUtf8())));
  }

 private:
  static std::string resolve(const std::string& from, const std::string& to) {
    return (std::filesystem::path(from).parent_path() / to).lexically_normal().string();
  }
  std::map<std::string, std::unique_ptr<Handle<Module>>> modules_;
};

// Reports an exception, if there is one.
bool isFine(VM& vm) {
  if (!vm.hasException()) return true;
  const Value e = vm.takeException();
  std::fprintf(stderr, "%s\n", textOf(vm, e).c_str());
  return false;
}

int usage() {
  std::fprintf(stderr, "usage: twb-js [--gc-stress=N] [-e CODE | FILE.js | FILE.mjs]...\n");
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  auto host = std::make_unique<Shell>();
  VM vm(host.get());
  // Has handles, so it has to go first.
  const auto finish = [&](int code) {
    host.reset();
    return code;
  };
  defineFunctions(vm, vm.realm()->global, {{"print", [](VM& v, Args& args) -> Value {
    for (uint32_t i = 0; i < args.count; ++i) std::printf("%s%s", i > 0 ? " " : "", textOf(v, args[i]).c_str());
    std::printf("\n");
    return {};
  }, 0}});
  bool hasRun = false;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg.starts_with("--gc-stress=")) {
      vm.heap().setStress(static_cast<uint32_t>(std::atoi(arg.c_str() + 12)));
      continue;
    }
    hasRun = true;
    if (arg == "-e") {
      if (++i == argc) return finish(usage());
      const Value v = vm.runScriptUtf8(argv[i], "command line");
      if (!isFine(vm)) return finish(1);
      vm.runJobs();
      if (!v.isUndefined()) std::printf("%s\n", textOf(vm, v).c_str());
    } else if (arg.starts_with("-")) {
      return finish(usage());
    } else if (arg.ends_with(".mjs")) {
      Module* m = host->load(vm, arg);
      if (!m || !m->link(vm)) {
        isFine(vm);
        return finish(1);
      }
      const PromiseObject* p = m->evaluate(vm);
      vm.runJobs();
      if (p->state == PromiseObject::State::Rejected) {
        std::fprintf(stderr, "%s\n", textOf(vm, p->result).c_str());
        return finish(1);
      }
    } else {
      std::string text;
      if (!readFile(arg, text)) {
        std::fprintf(stderr, "cannot read %s\n", arg.c_str());
        return finish(1);
      }
      vm.runScriptUtf8(text, arg);
      if (!isFine(vm)) return finish(1);
      vm.runJobs();
    }
  }
  if (hasRun) return finish(0);
  const bool isTerminal = isatty(0);
  std::string line;
  while (isTerminal && std::printf("> "), std::fflush(stdout), std::getline(std::cin, line)) {
    const Value v = vm.runScriptUtf8(line, "input");
    if (isFine(vm)) std::printf("%s\n", textOf(vm, v).c_str());
    vm.runJobs();
  }
  return finish(0);
}
