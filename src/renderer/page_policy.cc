// What the Content Security Policy of the page allows, and telling about what it
// does not.

#include "bindings/objects.h"
#include "ipc/shared_blob.h"
#include "renderer/page.h"

namespace twb::renderer {
namespace {

constexpr int kMaxReports = 100;  // sent for one page

csp::Load loadOf(ipc::FetchKind kind) {
  switch (kind) {
    case ipc::FetchKind::Image: return csp::Load::Image;
    case ipc::FetchKind::Stylesheet: return csp::Load::Style;
    case ipc::FetchKind::Font: return csp::Load::Font;
    case ipc::FetchKind::Script:
    case ipc::FetchKind::Module: return csp::Load::Script;
    case ipc::FetchKind::Document: return csp::Load::Frame;
    case ipc::FetchKind::Fetch:
    case ipc::FetchKind::Report: break;
  }
  return csp::Load::Connect;
}

std::string json(const std::string& s) {
  std::string out = "\"";
  for (const char c : s) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (static_cast<uint8_t>(c) < 0x20) {
      out += "\\u00";
      out += "0123456789abcdef"[c >> 4];
      out += "0123456789abcdef"[c & 15];
    } else {
      out += c;
    }
  }
  return out + '"';
}

}  // namespace

void Page::takePolicies(const std::vector<ipc::HttpHeader>& headers) {
  if (options_.inherited) {
    policies_ = options_.inherited->policies;
    referrerPolicy_ = options_.inherited->referrerPolicy;
  }
  for (const ipc::HttpHeader& h : headers) {
    if (h.name == "Referrer-Policy") referrerPolicy_ = url::referrerPolicyFromHeader(h.value).value_or(referrerPolicy_);
    // The network process has them in the same order.
    if (h.name.starts_with("Content-Security-Policy")) policies_.addHeader(h.value, h.name.ends_with("Report-Only"));
  }
  sandbox_ |= policies_.sandbox();
}

void Page::addMetaPolicy(const std::string& text) {
  policies_.addMeta(text);
  host_.addPolicy(text, options_.document);
}

// ---- Loading ----

bool Page::mayLoad(const ipc::StartFetch& request) {
  if (policies_.isEmpty() || !url_) return true;
  const auto target = url::Url::parse(request.url);
  if (!target) return true;  // it fails anyway
  std::vector<csp::Violation> violations;
  const bool isAllowed = policies_.allowsLoad(loadOf(request.kind), *target, selfUrl(),
                                              {request.nonce, request.integrity, request.isParserInserted}, &violations);
  report(violations, nullptr);
  return isAllowed;
}

ipc::FetchId Page::load(ipc::StartFetch request) {
  request.referrerPolicy = effective(request.referrerPolicy);
  request.document = options_.document;
  if (policies_.isEmpty()) return host_.fetch(std::move(request));
  if (request.url.starts_with("http:") && policies_.upgradesRequests()) request.url.insert(4, 1, 's');
  if (!mayLoad(request)) {
    const ipc::FetchId id = ++tab_->lastLocalFetch;
    runAfter(std::chrono::milliseconds(0), [this, id] { onResponseEnd({id, "the policy of the page forbids it"}); });
    return id;
  }
  const csp::Load what = loadOf(request.kind);
  const std::string address = request.url;
  const ipc::FetchId id = host_.fetch(std::move(request));
  policyFetches_[id] = {what, address};
  return id;
}

// A fetch has ended, perhaps because of where a redirect led.
void Page::checkEnd(const ipc::ResponseEnd& m) {
  const auto fetch = policyFetches_.extract(m.fetch);
  if (!fetch || m.forbiddenBy == 0) return;
  const auto target = url::Url::parse(fetch.mapped().second);
  std::vector<csp::Violation> violations;
  for (size_t i = 0; i < policies_.all().size(); ++i) {
    // The page knows only which address it asked for.
    if (m.forbiddenBy >> i & 1) violations.push_back(policies_.violationOf(i, fetch.mapped().first, *target));
  }
  report(violations, nullptr);
}

// ---- In the page ----

bool Page::allowsInline(csp::Inline what, const std::string& source, const csp::Credentials& credentials, dom::Element* element,
                        bool isQuiet) {
  if (policies_.isEmpty()) return true;
  std::vector<csp::Violation> violations;
  const bool isAllowed = policies_.allowsInline(what, source, credentials, &violations);
  if (!isQuiet) report(violations, element);
  return isAllowed;
}

bool Page::allowsEval(const std::string& source) {
  if (policies_.isEmpty()) return true;
  std::vector<csp::Violation> violations;
  const bool isAllowed = policies_.allowsEval(source, &violations);
  report(violations, nullptr);
  return isAllowed;
}

bool Page::allowsUntrusted(const std::string& sink, const std::string& source) {
  std::vector<csp::Violation> violations;
  const bool isAllowed = policies_.allowsUntrusted(sink, source, &violations);
  report(violations, nullptr);
  return isAllowed;
}

bool Page::allowsTrustedTypePolicy(const std::string& name, bool isKnown) {
  std::vector<csp::Violation> violations;
  const bool isAllowed = policies_.allowsTrustedTypePolicy(name, isKnown, &violations);
  report(violations, nullptr);
  return isAllowed;
}

bool Page::allowsConnection(const std::string& address) { return mayLoad({.kind = ipc::FetchKind::Fetch, .url = address}); }

bool Page::allowsStyle(dom::Element& e) {
  if (policies_.isEmpty()) return true;
  if (e.styleCheck == dom::Element::StyleCheck::Pending) {
    const std::string* text = e.attribute("style");
    if (!text) return true;
    e.styleCheck = allowsInline(csp::Inline::StyleAttribute, *text, {}, &e, false) ? dom::Element::StyleCheck::Allowed
                                                                                  : dom::Element::StyleCheck::Forbidden;
  }
  return e.styleCheck == dom::Element::StyleCheck::Allowed;
}

bool Page::allowsTarget(const char* directive, const url::Url& target) {
  if (policies_.isEmpty() || !url_) return true;
  std::vector<csp::Violation> violations;
  const bool isAllowed = policies_.allowsTarget(directive, target, selfUrl(), &violations);
  report(violations, nullptr);
  return isAllowed;
}

bool Page::allowsBase(const url::Url& base) {
  if (refusedBase_ == base.href()) return false;
  if (allowsTarget("base-uri", base)) return true;
  refusedBase_ = base.href();
  return false;
}

// ---- Violations ----

namespace {
// The address of a script, without what is nobody else's business.
std::string forReport(const std::string& source) {
  auto url = url::Url::parse(source);
  if (!url) return "";
  if (!url->isHttp() && url->scheme() != "ws" && url->scheme() != "wss") return url->scheme();
  std::string s = url->href(false);
  s.erase(std::min(s.find('?'), s.size()));
  const size_t host = s.find("//") + 2;
  if (const size_t at = s.find('@'); at != std::string::npos && at < s.find('/', host)) s.erase(host, at + 1 - host);
  return s;
}
}  // namespace

void Page::report(const std::vector<csp::Violation>& violations, dom::Element* element) {
  for (const csp::Violation& v : violations) {
    host_.console("error", "The policy of the page " + std::string(v.isReportOnly ? "would forbid" : "forbids") + " this (" + v.directive +
                               "): " + v.blocked + (v.sample.empty() ? "" : ": " + v.sample));
    const std::string page = url_ ? url_->href(false) : "";
    auto [source, line, column] = context_ ? context_->position() : std::tuple<std::string, int, int>{};
    source = forReport(source);
    const std::string disposition = v.isReportOnly ? "report" : "enforce";
    if (context_) {
      auto target = std::make_shared<js::Handle<bindings::NodeWrapper>>(context_->vm(), context_->wrap(element ? *element : static_cast<dom::Node&>(document_)));
      context_->post([this, v, page, target, disposition, source, line, column] {
        // One that is gone by now cannot tell anyone.
        const bool isThere = target->get()->node->isConnected() && &target->get()->node->document() == &document_;
        js::VM& vm = context_->vm();
        const auto text = [&](const std::string& s) { return js::Value(vm.string(s)); };
        bindings::Event* e = context_->event(bindings::Id::SecurityPolicyViolationEvent, "securitypolicyviolation", true, false,
                                             {{"documentURI", text(page)},
                                              {"referrer", text(options_.referrer)},
                                              {"blockedURI", text(v.blocked)},
                                              {"violatedDirective", text(v.directive)},
                                              {"effectiveDirective", text(v.directive)},
                                              {"originalPolicy", text(v.policy)},
                                              {"sourceFile", text(source)},
                                              {"sample", text(v.sample)},
                                              {"disposition", text(disposition)},
                                              {"statusCode", status_},
                                              {"lineNumber", line},
                                              {"columnNumber", column}});
        e->composed = true;
        context_->dispatch(*e, isThere ? *target->get() : *context_->wrap(document_));
      });
    }
    if (v.reportTo.empty() || reports_ >= kMaxReports) continue;
    std::string body = "{\"csp-report\":{\"document-uri\":" + json(page) + ",\"referrer\":" + json(options_.referrer) +
                       ",\"violated-directive\":" + json(v.directive) + ",\"effective-directive\":" + json(v.directive) +
                       ",\"original-policy\":" + json(v.policy) + ",\"disposition\":" + json(disposition) +
                       ",\"blocked-uri\":" + json(v.blocked) + ",\"status-code\":" + std::to_string(status_) +
                       ",\"script-sample\":" + json(v.sample);
    if (!source.empty()) {
      body += ",\"source-file\":" + json(source) + ",\"line-number\":" + std::to_string(line) + ",\"column-number\":" + std::to_string(column);
    }
    body += "}}";
    for (const std::string& to : v.reportTo) {
      const auto target = url::Url::parse(to, url_ ? &*url_ : nullptr);
      if (!target || !target->isHttp() || ++reports_ > kMaxReports) continue;
      ipc::StartFetch m{.kind = ipc::FetchKind::Report,
                        .url = target->href(false),
                        .document = options_.document,
                        .credentials = ipc::Credentials::SameOrigin,
                        .referrerPolicy = effective(url::ReferrerPolicy::Default),
                        .method = "POST"};
      m.body.push_back(ipc::SharedBlob::create({reinterpret_cast<const uint8_t*>(body.data()), body.size()}));
      host_.fetch(std::move(m));
    }
  }
}

}  // namespace twb::renderer
