// What the Content Security Policy of the page allows, and telling about what it
// does not.

#include "bindings/objects.h"
#include "csp/sandbox.h"
#include "renderer/fetch_router.h"
#include "renderer/page.h"
#include "renderer/violations.h"

namespace twb::renderer {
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

ipc::ServiceFetchHead Page::serviceHeadOf(const ipc::StartFetch& request) {
  // The referrer is the one that the request sends; the address of an opaque document is not given to anyone.
  const auto target = url::Url::parse(request.url);
  const bool isShown = target && url_ && !isOpaque();
  return serviceFetchHeadOf(request, isShown ? url::referrerFor(selfUrl(), *target, request.referrerPolicy) : std::string());
}

ipc::FetchId Page::load(ipc::StartFetch request) {
  request.referrerPolicy = effective(request.referrerPolicy);
  request.document = options_.document;
  // Of the page itself; see fetchForWorker() for the others.
  const bool isWorker = request.kind == ipc::FetchKind::Worker;
  const auto start = [&] {
    if (isWorker) {
      request.parent = options_.document;
      request.frame = ++tab_->lastDocument;
      workerDocuments_[request.frame] = request.parent;
    }
    const ipc::DocumentId made = request.frame;
    const ipc::FetchId id = host_.fetchFor(options_.document, headMaker(), std::move(request));
    if (isWorker) madeByFetch_[id] = made;
    return id;
  };
  if (policies_.isEmpty()) return start();
  if (request.url.starts_with("http:") && policies_.upgradesRequests()) request.url.insert(4, 1, 's');
  if (!mayLoad(request)) {
    const ipc::FetchId id = ++tab_->lastLocalFetch;
    runAfter(std::chrono::milliseconds(0), [this, id] { onResponseEnd({id, "the policy of the page forbids it"}); });
    return id;
  }
  const csp::Load what = loadOf(request.kind);
  const std::string address = request.url;
  const ipc::FetchId id = start();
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

bool Page::allowsEvalSilently() {
  // Eval is allowed or not for every source alike, so the empty text tells.
  return policies_.isEmpty() || policies_.allowsEval(std::string_view(), nullptr);
}

bool Page::hasServiceWorkerContainer() {
  // A sandboxed frame without an origin of its own has no client, but its navigator has the container, which throws.
  return serviceClient_ || (host_.hasServiceWorkers() && (sandbox_ & csp::kNoOrigin));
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

void Page::report(const std::vector<csp::Violation>& violations, dom::Element* element) {
  if (violations.empty()) return;
  ViolationPlace place{.page = url_ ? url_->href(false) : "", .referrer = options_.referrer, .status = status_};
  place.setScript(context_.get());
  for (const csp::Violation& v : violations) {
    host_.console("error", violationText(v));
    if (context_) {
      auto target = std::make_shared<js::Handle<bindings::NodeWrapper>>(context_->vm(), context_->wrap(element ? *element : static_cast<dom::Node&>(document_)));
      context_->post([this, v, place, target] {
        // One that is gone by now cannot tell anyone.
        const bool isThere = target->get()->node->isConnected() && &target->get()->node->document() == &document_;
        context_->dispatch(*violationEvent(*context_, v, place), isThere ? *target->get() : *context_->wrap(document_));
      });
    }
    for (ipc::StartFetch& m : violationReports(v, place, reports_)) {
      m.document = options_.document;
      m.referrerPolicy = effective(url::ReferrerPolicy::Default);
      host_.fetch(std::move(m));
    }
  }
}

}  // namespace twb::renderer
