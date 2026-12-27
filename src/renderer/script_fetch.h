#pragma once

#include <optional>
#include <vector>

#include "bindings/context.h"
#include "ipc/network_messages.h"

// What scripts of pages and of workers load.
namespace twb::renderer {

ipc::FetchKind kindOf(bindings::FetchRequest::Kind k);
// Nothing if what it sends cannot be read.
std::optional<ipc::StartFetch> messageFor(bindings::FetchRequest request, const url::Url& url);
bindings::ResponseHead headFrom(const ipc::ResponseStart& m);

// The answer for a URL that no other process has to be asked about: data: and blob:. Nullopt
// if it is something else, or there is nothing.
struct LocalResponse {
  bindings::ResponseHead head;
  std::vector<uint8_t> bytes;
};
std::optional<LocalResponse> localResponse(const bindings::FetchRequest& request, bindings::Context& context);

}  // namespace twb::renderer
