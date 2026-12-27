#include <map>
#include <memory>
#include <thread>

#include "js/builtins/builtins.h"
#include "js/module.h"
#include "js/operations.h"
#include "js/vm.h"
#include "test.h"

// The language itself is tested by test262. These tests are about what it does
// not cover: the interface for the rest of the browser, limits and memory.

using namespace twb::js;

namespace {

// Modules from a table, which may arrive late.
class TestHost final : public Host {
 public:
  Module* load(VM& vm, const std::string& name) {
    if (const auto it = loaded_.find(name); it != loaded_.end()) return it->second->get();
    const auto it = sources.find(name);
    if (it == sources.end()) return vm.throwTypeError("there is no module " + name);
    Module* m = Module::parse(vm, fromUtf8(it->second), name);
    if (!m) return nullptr;
    loaded_[name] = std::make_unique<Handle<Module>>(vm, m);
    for (const auto& r : m->requests) {
      Module* other = load(vm, r.specifier->toUtf8());
      if (!other) return nullptr;
      m->requested.push_back(other);
    }
    return m;
  }
  void loadModule(VM&, Module* referrer, const std::string&, String* specifier, const std::string& type, uint32_t token) override {
    asked.push_back({referrer ? referrer->name : "", specifier->toUtf8(), type, token});
  }
  void answer(VM& vm) {
    for (const auto& a : std::exchange(asked, {})) vm.finishImport(a.token, load(vm, a.specifier));
    vm.runJobs();
  }
  bool allowsCode(VM& vm, const TextCode&) override {
    if (!isEvalAllowed) vm.throwError(ErrorType::EvalError, "not here");
    return isEvalAllowed;
  }
  void onRejection(PromiseObject*, bool isHandled) override { rejections += isHandled ? "handled " : "rejected "; }
  void clear() { loaded_.clear(); }

  struct Asked {
    std::string referrer, specifier, type;
    uint32_t token;
  };
  std::map<std::string, std::string> sources;
  std::vector<Asked> asked;
  bool isEvalAllowed = true;
  std::string rejections;

 private:
  std::map<std::string, std::unique_ptr<Handle<Module>>> loaded_;
};

struct Page {
  Page() : vm(&host) {}
  ~Page() { host.clear(); }
  // The result as text, or the exception.
  std::string run(std::string_view source) {
    Value v = vm.runScriptUtf8(source, "test.js");
    std::string prefix;
    if (vm.isTerminating()) {
      vm.resetTermination();
      return "ended";
    }
    if (vm.hasException()) {
      v = vm.takeException();
      prefix = "throws ";
    }
    vm.runJobs();
    if (v.isSymbol()) return prefix + describe(v);
    const String* s = toString(vm, v);
    if (vm.hasException()) return "no text";
    return prefix + s->toUtf8();
  }
  TestHost host;
  VM vm;
};

std::string run(std::string_view source) { return Page().run(source); }

}  // namespace

TEST(values) {
  EXPECT_EQ(run("[1 + 1, 'a' + 1n, 0.1 + 0.2, -0, 1e21, 2 ** 53 + 1, 5e-324].join()"),
            "2,a1,0.30000000000000004,0,1e+21,9007199254740992,5e-324");
  EXPECT_EQ(run("var a = [1, , 3]; a.length = 5; a[7] = 8; a + ''"), "1,,3,,,,,8");
  EXPECT_EQ(run("`${[1.5, 1e300, 123456789012345680000].map(x => x.toString(16))}`").substr(0, 4), "1.8,");
  EXPECT_EQ(run("(2n ** 200n).toString() + (-7n / 2n) + (-7n % 2n) + BigInt.asIntN(8, 255n)"),
            "1606938044258990275541962092341162602522202993782792835301376-3-1-1");
}

TEST(numbers_as_text) {
  // Text that was in the same memory before must not show up in the exponent.
  EXPECT_EQ(run("const out = []; for (let i = 0; i < 3; ++i) out.push(String(1e22), (123.456).toExponential(), String(9007199254740991));"
                "out.join()"),
            "1e+22,1.23456e+2,9007199254740991,1e+22,1.23456e+2,9007199254740991,1e+22,1.23456e+2,9007199254740991");
}

TEST(errors_have_places) {
  EXPECT_EQ(run("\n  let 5;"), "throws SyntaxError: unexpected '5' (test.js:2:7)");
  EXPECT_EQ(run("function f() {\n  null.x;\n}\nlet s;\ntry { f(); } catch (e) { s = e.stack; }\n"
                "[s.includes('test.js:2:'), s.includes('test.js:5:'), s.includes('f')].join()"),
            "true,true,true");
}

TEST(continue_keeps_the_iterator) {
  EXPECT_EQ(run("let closed = 0, seen = []; const it = { i: 0, [Symbol.iterator]() { return this; },"
                "next() { return { done: this.i > 3, value: this.i++ }; }, return() { ++closed; return {}; } };"
                "for (const x of it) { if (x % 2) continue; try { continue; } finally { seen.push(x); } }"
                "outer: for (const a of [1, 2]) for (const b of { [Symbol.iterator]: () => ({ next: () => ({ value: 1 }), return() { ++closed; return {}; } }) })"
                "  continue outer;"
                "seen + ' ' + closed"),
            "0,2 2");
}

TEST(endless_scripts_can_be_ended) {
  for (const char* source : {"for (;;);", "for (;;) try { for (;;); } catch {} finally { for (;;); }", "Array(1e9).join().replace(/x/g, '')",
                             "/(x+x+)+y/.exec('x'.repeat(60))", "[...{ *[Symbol.iterator]() { for (;;) yield 1; } }].length",
                             "(function f() { f(); try { f(); } catch { f(); } })()", "new Array(4e9).indexOf(1)"}) {
    Page page;
    page.vm.heap().setLimit(size_t{256} << 20);
    std::atomic<bool> isDone = false;
    std::thread other([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      while (!isDone) {
        page.vm.terminate();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    });
    page.vm.runScriptUtf8(source, "test.js");
    isDone = true;
    other.join();
    page.vm.resetTermination();
    // It can be used again.
    EXPECT_EQ(page.run("1 + 1"), "2");
  }
}

TEST(memory_is_limited) {
  for (const char* source : {"const a = []; for (;;) a.push({});", "let s = 'ab'; const a = []; for (;;) a.push(s = s + s.length);",
                             "const m = new Map(); for (let i = 0;; ++i) m.set(i, i);", "'x'.repeat(5e7).split('')",
                             // Much in every round of the loop.
                             "const a = []; for (let i = 0;; ++i) a.push(String(i).padEnd(1e6));"}) {
    Page page;
    page.vm.heap().setLimit(size_t{64} << 20);
    EXPECT_EQ(page.run(source), "ended");
    // It ends soon after the limit: tables that grow may have taken the double.
    EXPECT(page.vm.heap().usedBytes() < size_t{192} << 20);
  }
}

TEST(buffers_that_do_not_fit_are_refused) {
  Page page;
  page.vm.heap().setLimit(size_t{64} << 20);
  EXPECT_EQ(page.run("const a = []; try { for (;;) a.push(new Uint8Array(1e6)); } catch (e) { e.name + ' ' + (a.length > 50 && a.length < 68); }"),
            "RangeError true");
  EXPECT_EQ(page.run("a.length = 0; try { new ArrayBuffer(1e9); } catch (e) { e.name; }"), "RangeError");
  // Those that are gone make room.
  EXPECT_EQ(page.run("for (let i = 0; i < 1000; ++i) new Uint8Array(1e6); 'fine'"), "fine");
}

TEST(deep_recursion_throws) {
  EXPECT_EQ(run("function f() { f(); } try { f(); } catch (e) { e.name + ': ' + e.message; }"), "RangeError: too much recursion");
  EXPECT_EQ(run("let a = []; for (let i = 0; i < 1e5; ++i) a = [a]; try { JSON.stringify(a); } catch (e) { e.name; }"), "RangeError");
  EXPECT_EQ(run("let p = {}; for (let i = 0; i < 1e5; ++i) p = new Proxy(p, {}); try { p.x; } catch (e) { e.name; }"), "RangeError");
  EXPECT_EQ(run("try { eval('('.repeat(1e6)); } catch (e) { e.name; }"), "SyntaxError");
  EXPECT_EQ(run("try { eval('1' + '+1'.repeat(1000)); } catch (e) { e.name; }"), "1001");
  EXPECT_EQ(run("try { new RegExp('('.repeat(1e6)); } catch (e) { e.name; }"), "SyntaxError");
}

TEST(garbage_is_collected) {
  Page page;
  page.run("globalThis.kept = { a: [1, { b: 'text' }] }; void 0");
  page.vm.heap().collect();
  const size_t before = page.vm.heap().cellCount();
  page.run("for (let i = 0; i < 2e5; ++i) ({ i, a: [i], f() { return i; } });"
           "for (let i = 0; i < 1000; ++i) { const a = {}, b = { a }; a.b = b; }");
  EXPECT(page.vm.heap().collections() > 0);
  page.vm.heap().collect();
  // The rest is the code itself and what was left on the stack.
  EXPECT(page.vm.heap().cellCount() < before + 2000);
  EXPECT_EQ(page.run("JSON.stringify(kept)"), "{\"a\":[1,{\"b\":\"text\"}]}");
}

TEST(weak_references) {
  Page page;
  page.run("var log = [], registry = new FinalizationRegistry(x => log.push(x)), weak = [], map = new WeakMap(), strong = {};"
           "for (let i = 0; i < 100; ++i) { const o = { i }; registry.register(o, i); weak.push(new WeakRef(o)); map.set(o, { o }); }"
           "registry.register(strong, 'strong'); map.set(strong, 7); void 0");
  page.run("(function clear(n) { if (n) clear(n - 1); })(50)");
  page.vm.heap().collect();
  page.vm.runJobs();
  // One or two may still be on the stack.
  EXPECT_EQ(page.run("log.length >= 95 && !log.includes('strong') && weak.filter(w => w.deref()).length <= 5 && map.get(strong)"), "7");
}

TEST(handles_keep_values) {
  Page page;
  Handle<Object> kept(page.vm, page.vm.object());
  kept->put(page.vm, page.vm.key("name"), page.vm.string(Chars("still here")));
  ValueList list(page.vm);
  for (int i = 0; i < 100; ++i) list.push(page.vm.string(std::to_string(i) + " of them"));
  page.run("for (let i = 0; i < 1e5; ++i) ({ i });");
  page.vm.heap().collect();
  EXPECT_EQ(toString(page.vm, kept->get(page.vm, page.vm.key("name")))->toUtf8(), "still here");
  EXPECT_EQ(list[99].asString()->toUtf8(), "99 of them");
}

TEST(collecting_all_the_time) {
  Page page;
  page.vm.heap().setStress(1);
  EXPECT_EQ(page.run("class A { #p = 'p'; get p() { return this.#p; } } const m = new Map([['k', new A()]]);"
                     "function* g() { yield* [1, 2n, 'x'.repeat(3)]; }"
                     "const o = JSON.parse('{\"a\":[1,2,{\"b\":\"c\"}]}');"
                     "[m.get('k').p, ...g(), 'a-b'.split('-').map(s => s.toUpperCase()).join(''), /(?<n>\\d+)/.exec('ab12').groups.n,"
                     " JSON.stringify(o), [3, 1, 2].sort((a, b) => a - b), `${new Date(0).toISOString()}`].join('|')"),
            "p|1|2|xxx|AB|12|{\"a\":[1,2,{\"b\":\"c\"}]}|1,2,3|1970-01-01T00:00:00.000Z");
}

TEST(arguments_survive_what_new_does) {
  Page page;
  const char* const source =
      "function F() { return { sum: arguments[0].v + arguments[1].v + arguments.length }; }"
      "let bad = 0;"
      "for (let i = 0; i < 20; ++i) if (new F(...[{ v: 1 }, { v: 2 }]).sum !== 5) ++bad;"
      // Looking up the prototype runs a function in between.
      "const G = new Proxy(F, { get(t, k) { return (function () { return arguments.length + 1 && t[k]; })(7, 8, 9); } });"
      "for (let i = 0; i < 20; ++i) if (Reflect.construct(F, [{ v: 1 }, { v: 2 }], G).sum !== 5) ++bad;"
      "bad";
  EXPECT_EQ(page.run(source), "0");
  page.vm.heap().setStress(1);
  EXPECT_EQ(page.run("{" + std::string(source) + "}"), "0");
}

TEST(realms_are_separate) {
  Page page;
  page.run("var x = 1; Array.prototype.own = 2; void 0");
  Realm* const other = page.vm.createRealm();
  {
    RealmScope scope(page.vm, other);
    EXPECT_EQ(page.run("typeof x + [].own"), "undefinedundefined");
  }
  page.vm.realm()->global->put(page.vm, page.vm.key("theirs"), other->global);
  EXPECT_EQ(page.run("new theirs.Array() instanceof Array"), "false");
  EXPECT_EQ(page.run("Array.isArray(new theirs.Array())"), "true");
}

TEST(functions_of_the_host) {
  Page page;
  defineFunctions(page.vm, page.vm.realm()->global, {{"add", [](VM& vm, Args& args) -> Value {
    if (!args[0].isNumber()) return vm.throwTypeError("a number is needed");
    return Value::number(args[0].asNumber() + args[1].asNumber());
  }, 2}});
  EXPECT_EQ(page.run("add(1, 2) + add.length + add.name"), "5add");
  EXPECT_EQ(page.run("add('1')"), "throws TypeError: a number is needed");
  EXPECT_EQ(page.run("new add(1, 2)"), "throws TypeError: a function is not a constructor");
}

TEST(code_from_text_can_be_forbidden) {
  Page page;
  page.host.isEvalAllowed = false;
  for (const char* source : {"eval('1')", "(0, eval)('1')", "new Function('return 1')", "(function* () {}).constructor('')", "(async () => {}).constructor('')"}) {
    EXPECT_EQ(page.run(source).substr(0, 17), "throws EvalError:");
  }
  // Only text becomes code.
  EXPECT_EQ(page.run("eval(5)"), "5");
}

TEST(rejections_are_reported) {
  Page page;
  page.run("Promise.reject(1).catch(() => {}); void 0");
  EXPECT_EQ(std::exchange(page.host.rejections, ""), "rejected handled ");
  page.run("var p = (async () => { throw 1; })(); void 0");
  EXPECT_EQ(std::exchange(page.host.rejections, ""), "rejected ");
  page.run("p.catch(() => {}); void 0");
  EXPECT_EQ(page.host.rejections, "handled ");
}

TEST(jobs_run_in_order) {
  EXPECT_EQ(run("var log = []; (async () => { log.push(1); await null; log.push(3); })(); Promise.resolve().then(() => log.push(4)); log.push(2);"
                "({ toString: () => log.join() })"),
            "1,2,3,4");
}

TEST(modules) {
  Page page;
  page.host.sources = {
      {"main", "import { count, add } from 'counter'; import * as all from 'counter'; add(); globalThis.result = count + Object.keys(all).join();"
               "export let live = 1; export default 5;"},
      {"counter", "export let count = 0; export function add() { ++count; }"},
      {"late", "import d, { live } from 'main'; await null; export const sum = d + live;"},
      {"broken", "import { nothing } from 'counter';"},
      {"fails", "throw new Error('no');"},
      {"wrong", "let let;"},
  };
  Module* m = page.host.load(page.vm, "main");
  EXPECT(m && m->link(page.vm));
  m->evaluate(page.vm);
  page.vm.runJobs();
  EXPECT_EQ(page.run("result"), "1add,count");

  const auto import = [&](const std::string& name) {
    page.run("var out = 'waits'; import('" + name + "', { with: { type: 'x' } }).then(ns => out = ns.sum, e => out = String(e)); void 0");
    EXPECT_EQ(page.run("out"), "waits");
    EXPECT_EQ(page.host.asked.size(), size_t{1});
    EXPECT_EQ(page.host.asked[0].type, "x");
    page.host.answer(page.vm);
    return page.run("out");
  };
  EXPECT_EQ(import("late"), "6");
  EXPECT_EQ(import("broken"), "SyntaxError: 'nothing' is not exported");
  EXPECT_EQ(import("fails"), "Error: no");
  EXPECT_EQ(import("missing"), "TypeError: there is no module missing");
  EXPECT_EQ(import("wrong").substr(0, 12), "SyntaxError:");
}

TEST(sparse_arrays) {
  EXPECT_EQ(run("const a = []; a[4294967294] = 1; a[5] = 2; a.length + ' ' + Object.keys(a)"), "4294967295 5,4294967294");
  // Always twice as far out, which must not fill up the memory.
  EXPECT_EQ(run("const a = []; for (let k = 2; k < 2 ** 32; k *= 2) a[k] = k; Object.keys(a).length + a[2 ** 31]"), "2147483679");
}

TEST(exact_sums) {
  EXPECT_EQ(run("[Math.sumPrecise([1e308, 1e308, -1e308]), Math.sumPrecise([1e100, 1, -1e100]), Math.sumPrecise([0.1, 0.2, 0.3]),"
                " Math.sumPrecise([5e-324, -5e-324]), Math.sumPrecise([1.7976931348623157e308, 1e291]), Math.sumPrecise([1, 2 ** -53, 2 ** -1074]),"
                " Object.is(Math.sumPrecise([]), -0), Math.sumPrecise([-5e-324, -5e-324]), Math.sumPrecise([1.7976931348623157e308, 1e308])].join()"),
            "1e+308,1,0.6,0,1.7976931348623157e+308,1.0000000000000002,true,-1e-323,Infinity");
}

TEST(regexps_nested_in_lookarounds) {
  EXPECT_EQ(run("[/(?<=a(?=(b))b)c/.exec('abc'), /(?<=((?:b\\d)+))c/.exec('b1b2c'), /(?=(a(?=(b)))+)a/.exec('ab')].join('|')"),
            "c,b|c,b1b2|a,a,b");
}

TEST(languages) {
  EXPECT_EQ(run("(1234567.891).toLocaleString() + ' ' + (1234.5).toLocaleString('de-DE', {style: 'currency', currency: 'EUR'})"), "1,234,567.891 1.234,50\u00a0\u20ac");
  EXPECT_EQ(run("new Date(0).toLocaleDateString('nl', {timeZone: 'UTC', dateStyle: 'long'}) + new Date(0).toLocaleTimeString([], {timeZone: 'UTC'})"),
            "1 januari 197012:00:00 AM");
  EXPECT_EQ(run("['z', '\u00e4', 'a'].sort(new Intl.Collator('sv').compare).join('') + ['z', '\u00e4', 'a'].sort(new Intl.Collator('de').compare).join('')"),
            "az\u00e4a\u00e4z");
  EXPECT_EQ(run("const p = new Intl.PluralRules('en', {type: 'ordinal'}); [1, 2, 3, 4, 11].map(n => p.select(n)).join()"), "one,two,few,other,other");
  EXPECT_EQ(run("new Intl.ListFormat('en').format(['a', 'b', 'c']) + new Intl.RelativeTimeFormat('en', {numeric: 'auto'}).format(-1, 'day')"),
            "a, b, and cyesterday");
  EXPECT_EQ(run("[...new Intl.Segmenter('en', {granularity: 'word'}).segment('Hi you')].filter(s => s.isWordLike).map(s => s.segment + s.index).join()"),
            "Hi0,you3");
  EXPECT_EQ(run("Intl.getCanonicalLocales('EN-us-U-ca-GREGORY') + new Intl.Locale('zh').maximize().script + new Intl.DisplayNames('en', {type: 'region'}).of('BE')"),
            "en-US-u-ca-gregoryHansBelgium");
  EXPECT_EQ(run("'I'.toLocaleLowerCase('tr') + 'i'.toLocaleUpperCase('tr')"), "\u0131\u0130");
}

TEST(duration_format) {
  EXPECT_EQ(run("new Intl.DurationFormat('en').format({hours: 1, minutes: 30})"), "1 hr, 30 min");
  EXPECT_EQ(run("new Intl.DurationFormat('en', {style: 'long'}).format({days: 2, hours: 1, minutes: 0})"), "2 days, 1 hour");
  EXPECT_EQ(run("new Intl.DurationFormat('en', {style: 'digital'}).format({hours: 1, minutes: 2, seconds: 3, milliseconds: 456})"), "1:02:03.456");
  EXPECT_EQ(run("new Intl.DurationFormat('en', {seconds: 'numeric', fractionalDigits: 2}).format({seconds: 1, milliseconds: 999})"), "1.99");
  EXPECT_EQ(run("new Intl.DurationFormat('en').format({hours: -1, minutes: -30})"), "-1 hr, 30 min");
  EXPECT_EQ(run("const o = new Intl.DurationFormat('en', {hours: 'numeric'}).resolvedOptions(); [o.hours, o.hoursDisplay, o.minutes, o.minutesDisplay].join()"),
            "numeric,always,2-digit,always");
  EXPECT_EQ(run("new Intl.DurationFormat('en').formatToParts({hours: 1, minutes: 2}).map(p => p.type).join()"), "integer,literal,unit,literal,integer,literal,unit");
  EXPECT_EQ(run("try { new Intl.DurationFormat('en').format({hours: 1, minutes: -1}); } catch (e) { e.name; }"), "RangeError");
  EXPECT_EQ(run("try { new Intl.DurationFormat('en').format({years: 2 ** 32}); } catch (e) { e.name; }"), "RangeError");
  EXPECT_EQ(run("try { new Intl.DurationFormat('en').format({seconds: 2 ** 53}); } catch (e) { e.name; }"), "RangeError");
  EXPECT_EQ(run("typeof new Intl.DurationFormat('en').format({nanoseconds: Number.MAX_SAFE_INTEGER * 1e9})"), "string");
  EXPECT_EQ(run("try { new Intl.DurationFormat('en').format({days: NaN}); } catch (e) { e.name; }"), "RangeError");
}
