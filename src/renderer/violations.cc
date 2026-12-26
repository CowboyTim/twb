#include "renderer/violations.h"

#include <algorithm>

#include "bindings/objects.h"
#include "ipc/shared_blob.h"

namespace twb::renderer {
namespace {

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

csp::Load loadOf(ipc::FetchKind kind) {
  switch (kind) {
    case ipc::FetchKind::Image: return csp::Load::Image;
    case ipc::FetchKind::Stylesheet: return csp::Load::Style;
    case ipc::FetchKind::Font: return csp::Load::Font;
    case ipc::FetchKind::Script:
    case ipc::FetchKind::Module: return csp::Load::Script;
    case ipc::FetchKind::Document: return csp::Load::Frame;
    case ipc::FetchKind::Worker: return csp::Load::Worker;
    case ipc::FetchKind::Fetch:
    case ipc::FetchKind::Report: break;
  }
  return csp::Load::Connect;
}

void ViolationPlace::setScript(const bindings::Context* c) {
  if (!c) return;
  std::tie(source, line, column) = c->position();
  source = forReport(source);
}

std::string violationText(const csp::Violation& v) {
  return "The policy of the page " + std::string(v.isReportOnly ? "would forbid" : "forbids") + " this (" + v.directive + "): " + v.blocked +
         (v.sample.empty() ? "" : ": " + v.sample);
}

bindings::Event* violationEvent(bindings::Context& c, const csp::Violation& v, const ViolationPlace& place) {
  js::VM& vm = c.vm();
  const auto text = [&](const std::string& s) { return js::Value(vm.string(s)); };
  bindings::Event* const e = c.event(bindings::Id::SecurityPolicyViolationEvent, "securitypolicyviolation", true, false,
                                     {{"documentURI", text(place.page)},
                                      {"referrer", text(place.referrer)},
                                      {"blockedURI", text(v.blocked)},
                                      {"violatedDirective", text(v.directive)},
                                      {"effectiveDirective", text(v.directive)},
                                      {"originalPolicy", text(v.policy)},
                                      {"sourceFile", text(place.source)},
                                      {"sample", text(v.sample)},
                                      {"disposition", text(v.isReportOnly ? "report" : "enforce")},
                                      {"statusCode", place.status},
                                      {"lineNumber", place.line},
                                      {"columnNumber", place.column}});
  e->composed = true;
  return e;
}

std::vector<ipc::StartFetch> violationReports(const csp::Violation& v, const ViolationPlace& place, int& reports) {
  std::vector<ipc::StartFetch> out;
  if (v.reportTo.empty() || reports >= kMaxReports) return out;
  std::string body = "{\"csp-report\":{\"document-uri\":" + json(place.page) + ",\"referrer\":" + json(place.referrer) +
                     ",\"violated-directive\":" + json(v.directive) + ",\"effective-directive\":" + json(v.directive) +
                     ",\"original-policy\":" + json(v.policy) + ",\"disposition\":" + json(v.isReportOnly ? "report" : "enforce") +
                     ",\"blocked-uri\":" + json(v.blocked) + ",\"status-code\":" + std::to_string(place.status) +
                     ",\"script-sample\":" + json(v.sample);
  if (!place.source.empty()) {
    body += ",\"source-file\":" + json(place.source) + ",\"line-number\":" + std::to_string(place.line) +
            ",\"column-number\":" + std::to_string(place.column);
  }
  body += "}}";
  const auto page = url::Url::parse(place.page);
  for (const std::string& to : v.reportTo) {
    const auto target = url::Url::parse(to, page ? &*page : nullptr);
    if (!target || !target->isHttp() || ++reports > kMaxReports) continue;
    ipc::StartFetch m{.kind = ipc::FetchKind::Report, .url = target->href(false), .credentials = ipc::Credentials::SameOrigin, .method = "POST"};
    m.body.push_back(ipc::SharedBlob::create({reinterpret_cast<const uint8_t*>(body.data()), body.size()}));
    out.push_back(std::move(m));
  }
  return out;
}

}  // namespace twb::renderer
