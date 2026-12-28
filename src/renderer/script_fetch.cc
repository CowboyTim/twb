#include "renderer/script_fetch.h"

#include "base/strings.h"
#include "renderer/data_url.h"

namespace twb::renderer {

using bindings::FetchRequest;

namespace {

ipc::CacheMode modeOf(FetchRequest::Cache c) {
  switch (c) {
    case FetchRequest::Cache::NoStore: return ipc::CacheMode::NoStore;
    case FetchRequest::Cache::Reload: return ipc::CacheMode::Bypass;
    case FetchRequest::Cache::NoCache: return ipc::CacheMode::Validate;
    case FetchRequest::Cache::ForceCache: return ipc::CacheMode::PreferCache;
    case FetchRequest::Cache::Default: break;
  }
  return ipc::CacheMode::Normal;
}

ipc::RedirectMode modeOf(FetchRequest::Redirect r) {
  return r == FetchRequest::Redirect::Error    ? ipc::RedirectMode::Error
         : r == FetchRequest::Redirect::Manual ? ipc::RedirectMode::Manual
                                               : ipc::RedirectMode::Follow;
}

ipc::RequestMode modeOf(FetchRequest::Mode m) {
  return m == FetchRequest::Mode::NoCors       ? ipc::RequestMode::NoCors
         : m == FetchRequest::Mode::SameOrigin ? ipc::RequestMode::SameOrigin
                                               : ipc::RequestMode::Cors;
}

ipc::Credentials credentialsOf(FetchRequest::Credentials c) {
  return c == FetchRequest::Credentials::Omit      ? ipc::Credentials::Omit
         : c == FetchRequest::Credentials::Include ? ipc::Credentials::Include
                                                   : ipc::Credentials::SameOrigin;
}

}  // namespace

ipc::FetchKind kindOf(FetchRequest::Kind k) {
  switch (k) {
    case FetchRequest::Kind::Script: return ipc::FetchKind::Script;
    case FetchRequest::Kind::Module: return ipc::FetchKind::Module;
    case FetchRequest::Kind::Worker: return ipc::FetchKind::Worker;
    case FetchRequest::Kind::Fetch: break;
  }
  return ipc::FetchKind::Fetch;
}

std::optional<ipc::StartFetch> messageFor(FetchRequest request, const url::Url& url) {
  ipc::StartFetch m{.kind = kindOf(request.kind),
                    .url = url.href(false),
                    .mode = modeOf(request.mode),
                    .credentials = credentialsOf(request.credentials),
                    .referrerPolicy = request.referrerPolicy,
                    .method = request.method,
                    .redirect = modeOf(request.redirect),
                    .cacheMode = modeOf(request.cache),
                    .isKeptAlive = request.isKeptAlive,
                    .nonce = request.policy.nonce,
                    .integrity = request.policy.integrity,
                    .isParserInserted = request.policy.isParserInserted,
                    .wantsProgress = request.wantsProgress,
                    .wantsOpaque = request.wantsOpaque};
  for (bindings::HttpHeader& h : request.headers) m.headers.push_back({std::move(h.name), std::move(h.value)});
  if (request.hasBody) {
    auto body = ipc::RequestBody::of(request.body);
    if (!body) return std::nullopt;
    m.body.push_back(std::move(*body));
  }
  return m;
}

bindings::ResponseHead headFrom(const ipc::ResponseStart& m) {
  bindings::ResponseHead head{.url = m.url,
                              .status = m.status,
                              .statusText = m.statusText,
                              .mimeType = m.mimeType,
                              .charset = m.charset,
                              .isRedirected = m.isRedirected,
                              .isOpaque = m.isOpaque,
                              .isCors = m.isCors,
                              .isDefault = m.isDefault,
                              .location = m.location};
  for (const ipc::HttpHeader& h : m.headers) head.headers.push_back({h.name, h.value});
  return head;
}

std::optional<LocalResponse> localResponse(const FetchRequest& request, bindings::Context& context) {
  const auto url = url::Url::parse(request.url);
  if (!url) return std::nullopt;
  auto data = parseDataUrl(*url);
  if (url->scheme() == "blob" && request.method == "GET") {
    if (const auto blob = context.blobAt(url->href(false))) data = DataUrl{blob->first, "", {blob->second->begin(), blob->second->end()}};
  }
  if (!data) return std::nullopt;
  const std::string type = data->mimeType;
  data->mimeType = toAsciiLower(type.substr(0, type.find_first_of("; ")));
  return LocalResponse{{.url = request.url,
                        .status = 200,
                        .statusText = "OK",
                        .mimeType = data->mimeType,
                        .charset = data->charset,
                        .headers = {{"Content-Type", type}, {"Content-Length", std::to_string(data->bytes.size())}}},
                       std::move(data->bytes)};
}

}  // namespace twb::renderer
