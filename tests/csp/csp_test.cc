#include "csp/policy.h"
#include "csp/sandbox.h"

#include "test.h"

using namespace twb;
using namespace twb::csp;

namespace {

url::Url parsed(std::string_view s) { return *url::Url::parse(s); }

struct Site {
  explicit Site(std::string_view header, std::string_view page = "https://example.com/dir/page") : self(parsed(page)) {
    policies.addHeader(header, false);
  }
  bool loads(Load what, std::string_view target, const Credentials& c = {}, bool isRedirected = false) {
    seen.clear();
    return policies.allowsLoad(what, parsed(target), self, c, &seen, isRedirected);
  }
  bool image(std::string_view target, bool isRedirected = false) { return loads(Load::Image, target, {}, isRedirected); }
  bool runs(Inline what, std::string_view source, const Credentials& c = {}) {
    seen.clear();
    return policies.allowsInline(what, source, c, &seen);
  }
  Policies policies;
  url::Url self;
  std::vector<Violation> seen;
};

}  // namespace

TEST(names_of_hosts) {
  Site s("img-src a.example *.b.example https://c.example:8080 d.example:* http://e.example/dir/ e.example/file%2dname");
  EXPECT(s.image("https://a.example/x"));
  EXPECT(!s.image("http://a.example/x"));  // the page is secure, so this has to be
  EXPECT(!s.image("https://a.example:81/x"));
  EXPECT(!s.image("https://www.a.example/x"));
  EXPECT(s.image("https://x.b.example/"));
  EXPECT(s.image("https://y.x.b.example/"));
  EXPECT(!s.image("https://b.example/"));
  EXPECT(!s.image("https://xb.example/"));
  EXPECT(s.image("https://c.example:8080/"));
  EXPECT(!s.image("https://c.example/"));
  EXPECT(s.image("https://d.example:4711/"));
  EXPECT(s.image("http://e.example/dir/x"));
  EXPECT(s.image("https://e.example/dir/x/y"));
  EXPECT(!s.image("http://e.example/dir"));
  EXPECT(!s.image("http://e.example/other"));
  EXPECT(s.image("https://e.example/file-name"));
  EXPECT(!s.image("https://e.example/file-name/x"));
  // What a redirect led to must not be found out by trying paths.
  EXPECT(s.image("http://e.example/other", true));
  EXPECT(s.loads(Load::Script, "https://anywhere.example/"));
}

TEST(own_origin_and_schemes) {
  Site s("default-src 'self'; img-src 'self' data: https:", "http://example.com:8080/");
  EXPECT(s.loads(Load::Script, "http://example.com:8080/a.js"));
  EXPECT(s.loads(Load::Script, "https://example.com:8080/a.js"));
  EXPECT(!s.loads(Load::Script, "http://example.com/a.js"));
  EXPECT(s.image("data:image/png,x"));
  EXPECT(s.image("https://other.example/"));
  EXPECT(!s.image("http://other.example/"));
  Site plain("img-src 'self'", "http://example.com/");
  EXPECT(plain.image("https://example.com/"));
  EXPECT(!plain.image("https://example.com:444/"));
  Site star("img-src *");
  EXPECT(star.image("http://x.example/"));
  EXPECT(!star.image("data:image/png,x"));
  EXPECT(!star.image("blob:https://example.com/1"));
  Site self("script-src 'self'; img-src 'self' blob:");
  EXPECT(!self.loads(Load::Script, "blob:https://example.com/1"));  // it could be made from anything
  EXPECT(self.image("blob:https://example.com/1"));
  EXPECT(Site("img-src https://example.com:0443").image("https://example.com/1"));
}

TEST(lists_stand_in_for_others) {
  Site s("default-src 'none'; script-src a.example; style-src-elem b.example; child-src c.example");
  EXPECT(s.loads(Load::Script, "https://a.example/"));
  EXPECT(!s.loads(Load::Style, "https://a.example/"));
  EXPECT(s.loads(Load::Style, "https://b.example/"));
  EXPECT(s.loads(Load::Frame, "https://c.example/"));
  EXPECT(s.loads(Load::Worker, "https://c.example/"));
  EXPECT(!s.loads(Load::Connect, "https://a.example/"));
  EXPECT_EQ(s.seen.size(), size_t{1});
  EXPECT_EQ(s.seen[0].directive, "connect-src");
  EXPECT_EQ(s.seen[0].blocked, "https://a.example/");
  // This one has none standing in for it.
  EXPECT(s.policies.allowsTarget("form-action", parsed("https://x.example/"), s.self, nullptr));
}

TEST(code_in_the_page) {
  const std::string source = "alert(1)";
  EXPECT(Site("img-src 'none'").runs(Inline::Script, source));
  EXPECT(!Site("default-src *").runs(Inline::Script, source));
  EXPECT(Site("script-src 'unsafe-inline'").runs(Inline::Script, source));
  EXPECT(Site("script-src 'unsafe-inline'").runs(Inline::ScriptAttribute, source));
  // More exact words make the coarse one void.
  EXPECT(!Site("script-src 'unsafe-inline' 'nonce-abc'").runs(Inline::Script, source));
  EXPECT(!Site("script-src 'unsafe-inline' 'strict-dynamic'").runs(Inline::Script, source));
  EXPECT(Site("style-src 'unsafe-inline' 'strict-dynamic'").runs(Inline::Style, source));
  EXPECT(Site("script-src 'nonce-aBc='").runs(Inline::Script, source, {.nonce = "aBc="}));
  EXPECT(!Site("script-src 'nonce-aBc='").runs(Inline::Script, source, {.nonce = "abc="}));
  EXPECT(!Site("script-src 'nonce-aBc='").runs(Inline::ScriptAttribute, source, {.nonce = "aBc="}));
  EXPECT(!Site("script-src 'nonce-'").runs(Inline::Script, source));

  Site attr("script-src-attr 'none'; script-src 'unsafe-inline' 'report-sample'");
  EXPECT(attr.runs(Inline::Script, source));
  EXPECT(!attr.runs(Inline::ScriptAttribute, source));
  EXPECT_EQ(attr.seen[0].directive, "script-src-attr");
  EXPECT_EQ(attr.seen[0].blocked, "inline");
  EXPECT_EQ(attr.seen[0].sample, "");
  Site sample("script-src 'report-sample'");
  EXPECT(!sample.runs(Inline::Script, source));
  EXPECT_EQ(sample.seen[0].sample, source);
}

TEST(hashes_of_code) {
  const std::string source = "alert('Hello, world.');", hash = "sha256-qznLcsROx4GACP2dm0UCKCzCG+HiZ1guq6ZZDob/Tng=";  // from the standard
  EXPECT(Site("script-src '" + hash + "'").runs(Inline::Script, source));
  EXPECT(Site("script-src 'sha256-qznLcsROx4GACP2dm0UCKCzCG-HiZ1guq6ZZDob_Tng='").runs(Inline::Script, source));
  EXPECT(!Site("script-src '" + hash + "'").runs(Inline::Script, source + " "));
  EXPECT(!Site("script-src '" + hash + "'").runs(Inline::ScriptAttribute, source));
  EXPECT(Site("script-src 'unsafe-hashes' '" + hash + "'").runs(Inline::ScriptAttribute, source));
  EXPECT(Site("script-src 'unsafe-hashes' '" + hash + "'").runs(Inline::Navigation, source));
  // A script from outside whose content has to be this.
  EXPECT(Site("script-src '" + hash + "'").loads(Load::Script, "https://x.example/", {.integrity = hash}));
  EXPECT(!Site("script-src '" + hash + "'").loads(Load::Script, "https://x.example/", {.integrity = hash + " sha256-AAAA"}));
  EXPECT(!Site("script-src '" + hash + "'").loads(Load::Script, "https://x.example/"));
}

TEST(trust_that_is_passed_on) {
  Site s("script-src 'nonce-abc' 'strict-dynamic' https://a.example 'self'");
  EXPECT(s.loads(Load::Script, "https://x.example/", {.nonce = "abc"}));
  EXPECT(!s.loads(Load::Script, "https://a.example/", {}));
  EXPECT(s.loads(Load::Script, "https://x.example/", {.isParserInserted = false}));
  EXPECT(!s.runs(Inline::Script, "x", {.isParserInserted = false}));
}

TEST(several_policies) {
  Site s("default-src a.example b.example, img-src b.example c.example,, ;");
  EXPECT_EQ(s.policies.all().size(), size_t{2});
  EXPECT(!s.image("https://a.example/"));
  EXPECT(s.image("https://b.example/"));
  EXPECT(!s.image("https://c.example/"));
  s.policies.addHeader("img-src 'none'; report-uri /tell https://t.example/x", true);
  EXPECT(s.image("https://b.example/"));
  EXPECT_EQ(s.seen.size(), size_t{1});
  EXPECT(s.seen[0].isReportOnly);
  EXPECT_EQ(s.seen[0].reportTo.size(), size_t{2});
  EXPECT_EQ(s.seen[0].policy, "img-src 'none'; report-uri /tell https://t.example/x");
}

TEST(odd_policies) {
  // Only the first of two directives counts, and names are in any case.
  EXPECT(!Site("IMG-SRC 'NONE'; img-src *").image("https://a.example/"));
  EXPECT(!Site("img-src").image("https://a.example/"));
  EXPECT(!Site("img-src https//a.example ://x a.example:b 'self").image("https://a.example/"));
  EXPECT(Site("img-src 'none' A.example").image("https://a.example/"));
  EXPECT(Site(" ; ;").policies.isEmpty());
}

TEST(policies_in_a_meta_element) {
  Policies p;
  p.addMeta("report-uri /x; frame-ancestors 'none'; sandbox");
  EXPECT(p.isEmpty());
  p.addMeta("report-uri /x; img-src 'none'");
  EXPECT(!p.isEmpty() && !p.hasHeader());
  std::vector<Violation> seen;
  EXPECT(!p.allowsLoad(Load::Image, parsed("https://a.example/"), parsed("https://a.example/"), {}, &seen));
  EXPECT(seen[0].reportTo.empty());
}

TEST(code_from_text) {
  EXPECT(Site("img-src 'none'").policies.allowsEval("1", nullptr));
  EXPECT(!Site("default-src 'self'").policies.allowsEval("1", nullptr));
  EXPECT(Site("script-src 'unsafe-eval'").policies.allowsEval("1", nullptr));
  EXPECT(Site("upgrade-insecure-requests").policies.upgradesRequests());
}

TEST(integrity) {
  const std::string text = "alert('Hello, world.');", right = "sha256-qznLcsROx4GACP2dm0UCKCzCG+HiZ1guq6ZZDob/Tng=";
  EXPECT(Integrity("").matches(text) && Integrity("md5-abc nonsense").isEmpty());
  EXPECT(Integrity(right).matches(text) && !Integrity(right).matches("x"));
  EXPECT(Integrity("sha256-AAAA " + right + "?option").matches(text));
  // The stronger one counts, though it is wrong.
  EXPECT(!Integrity(right + " sha384-AAAA").matches(text));
}

TEST(sandbox) {
  EXPECT_EQ(parseSandbox(""), uint32_t{kEverything});
  EXPECT_EQ(parseSandbox(" allow-scripts\tALLOW-FORMS allow-nothing "), uint32_t{kEverything} & ~(kNoScripts | kNoForms));
  EXPECT_EQ(parseSandbox("allow-top-navigation-by-user-activation") & (kNoTopNavigation | kNoTopNavigationByUser), uint32_t{kNoTopNavigation});
  EXPECT_EQ(Site("sandbox allow-scripts, sandbox allow-forms").policies.sandbox(), uint32_t{kEverything});
  EXPECT_EQ(Site("script-src 'none'").policies.sandbox(), uint32_t{0});
  EXPECT(Site("frame-ancestors 'none'").policies.has("frame-ancestors"));
}

TEST(trusted_types) {
  EXPECT(!Site("script-src 'none'; trusted-types a").policies.requiresTrustedTypes());
  EXPECT(Site("script-src 'none'").policies.allowsUntrusted("eval", "1", nullptr));
  Site s("require-trusted-types-for 'script'; trusted-types one two");
  EXPECT(s.policies.requiresTrustedTypes());
  std::vector<Violation> seen;
  EXPECT(!s.policies.allowsUntrusted("Element innerHTML", std::string(50, 'x'), &seen));
  EXPECT_EQ(seen[0].directive, "require-trusted-types-for");
  EXPECT_EQ(seen[0].blocked, "trusted-types-sink");
  EXPECT_EQ(seen[0].sample, "Element innerHTML|" + std::string(40, 'x'));
  seen.clear();
  EXPECT(!s.policies.allowsUntrusted("Function", "async function* anonymous(a\n) {", &seen));
  EXPECT(seen[0].sample.starts_with("Function|(a"));
  seen.clear();
  EXPECT(s.policies.allowsTrustedTypePolicy("one", false, &seen) && seen.empty());
  EXPECT(!s.policies.allowsTrustedTypePolicy("One", false, &seen));
  EXPECT(seen[0].directive == "trusted-types" && seen[0].blocked == "trusted-types-policy" && seen[0].sample == "One");
  EXPECT(!s.policies.allowsTrustedTypePolicy("one", true, nullptr));
  EXPECT(Site("trusted-types * 'allow-duplicates'").policies.allowsTrustedTypePolicy("x", true, nullptr));
  EXPECT(!Site("trusted-types *x").policies.allowsTrustedTypePolicy("*x", false, nullptr));
  for (const char* none : {"trusted-types", "trusted-types 'none'"}) EXPECT(!Site(none).policies.allowsTrustedTypePolicy("'none'", false, nullptr));
  EXPECT(Site("trusted-types 'none' x").policies.allowsTrustedTypePolicy("x", false, nullptr));
  EXPECT(Site("script-src 'trusted-types-eval'; require-trusted-types-for 'script'").policies.allowsEval("1", nullptr));
  EXPECT(!Site("script-src 'trusted-types-eval'").policies.allowsEval("1", nullptr));
}
