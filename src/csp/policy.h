#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/sha2.h"
#include "url/url.h"

// Content Security Policy level 3, and the hashes of Subresource Integrity. The
// renderer asks it about everything that it loads or runs, and the network
// process about where redirects lead.
namespace twb::csp {

// A hash as pages write it: "sha256-" and base64.
struct Hash {
  Sha2 kind = Sha2::Sha256;
  std::string value;  // base64 of the usual alphabet
  static std::optional<Hash> parse(std::string_view text);
  bool operator==(const Hash&) const = default;
};

// The value of an `integrity` attribute.
class Integrity {
 public:
  explicit Integrity(std::string_view text);
  // Without a hash that is understood, everything is right.
  bool isEmpty() const { return hashes_.empty(); }
  // Only the strongest kind of hash counts, and one of that has to be right.
  bool matches(std::string_view data) const;
  const std::vector<Hash>& hashes() const { return hashes_; }

 private:
  std::vector<Hash> hashes_;
};

// What a page may load from where. The names are those of the directives.
enum class Load : uint8_t { Connect, Font, Image, Manifest, Media, Object, Script, Style, Worker, Frame, kLast = Frame };
enum class Inline : uint8_t { Script, ScriptAttribute, Navigation, Style, StyleAttribute };

std::string_view directiveOf(Load what);
std::string_view directiveOf(Inline what);

// What a script or stylesheet has to say for itself.
struct Credentials {
  std::string nonce, integrity;
  bool isParserInserted = true;
};

struct SourceList {
  std::vector<std::string> urls;  // schemes, hosts, and "*", in lower case except for paths
  std::vector<std::string> nonces;
  std::vector<Hash> hashes;
  bool hasSelf = false, isInlineAllowed = false, isEvalAllowed = false, isTrustedEvalAllowed = false, isStrictDynamic = false, hasUnsafeHashes = false,
       isSampleWanted = false;

  static SourceList parse(std::string_view text);
  // After a redirect paths do not count, as that would tell where it led.
  bool matches(const url::Url& target, const url::Url& self, bool isRedirected) const;
  bool hasNonce(std::string_view nonce) const;
};

struct Directive {
  std::string name;   // lower case
  std::string value;  // as written
  SourceList sources;
};

class Policy {
 public:
  // Nullopt if there is no directive in it.
  static std::optional<Policy> parse(std::string_view text, bool isReportOnly);

  const std::string& text() const { return text_; }
  bool isReportOnly() const { return isReportOnly_; }
  const Directive* find(std::string_view name) const;
  // The first of those that the list for this may come from. Null: all is allowed.
  const Directive* sourcesFor(std::string_view name) const;
  // Takes out those that a <meta> cannot have.
  void limitToMeta();
  bool isEmpty() const { return directives_.empty(); }

 private:
  std::string text_;
  bool isReportOnly_ = false;
  std::vector<Directive> directives_;
};

// Something that a policy forbids.
struct Violation {
  std::string directive;  // the one for this, even if the list is that of another
  std::string blocked;    // a URL, or a word such as "inline"
  std::string sample;     // the start of the code, if the policy wants it
  std::string policy;
  size_t index = 0;  // of the policy among those of the page
  bool isReportOnly = false;
  std::vector<std::string> reportTo;  // URLs, relative to the page
};

inline constexpr size_t kMaxPolicies = 64;

// All policies of one page. Each of them has to agree.
class Policies {
 public:
  // The value of the header, perhaps of several joined by commas.
  void addHeader(std::string_view value, bool isReportOnly);
  void addMeta(std::string_view content);
  bool isEmpty() const { return policies_.empty(); }
  bool hasHeader() const { return hasHeader_; }
  const std::vector<Policy>& all() const { return policies_; }

  // These return whether it is allowed. Every policy that is against it adds to
  // `violations`, those that only report as well.
  bool allowsLoad(Load what, const url::Url& target, const url::Url& self, const Credentials& credentials,
                  std::vector<Violation>* violations, bool isRedirected = false) const;
  bool allowsInline(Inline what, std::string_view source, const Credentials& credentials,
                    std::vector<Violation>* violations) const;
  bool allowsEval(std::string_view source, std::vector<Violation>* violations) const;
  // Trusted Types: text that becomes HTML or code has to come from a policy that
  // the page has made in JavaScript, so that few places need a review.
  bool requiresTrustedTypes() const;  // perhaps only to report about it
  // For text that no such policy has seen. `sink` is where it goes, such as
  // "Element innerHTML".
  bool allowsUntrusted(std::string_view sink, std::string_view source, std::vector<Violation>* violations) const;
  // Whether a policy with this name may be made. `isKnown`: there already is one.
  bool allowsTrustedTypePolicy(std::string_view name, bool isKnown, std::vector<Violation>* violations) const;
  // For `base-uri` and `form-action`.
  bool allowsTarget(std::string_view directive, const url::Url& target, const url::Url& self,
                    std::vector<Violation>* violations, bool isRedirected = false) const;
  // What `sandbox` takes away; see csp::Sandbox.
  uint32_t sandbox() const;
  // Whether one that is enforced has this directive.
  bool has(std::string_view directive) const;
  // What a policy says about a request that was forbidden elsewhere.
  Violation violationOf(size_t index, Load what, const url::Url& target) const;
  // Whether insecure URLs are to be made secure.
  bool upgradesRequests() const;

 private:
  std::vector<Policy> policies_;
  bool hasHeader_ = false;
};

}  // namespace twb::csp
