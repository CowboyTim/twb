#pragma once

#include <string>

#include "bindings/context.h"
#include "csp/policy.h"
#include "ipc/network_messages.h"

// How those who should know hear of what a policy forbids.
namespace twb::renderer {

inline constexpr int kMaxReports = 100;  // sent for one page or worker

csp::Load loadOf(ipc::FetchKind kind);

// Where it has happened.
struct ViolationPlace {
  std::string page, referrer;
  int status = 0;  // of the page
  std::string source = {};
  int line = 0, column = 0;

  // The script that is running, if there is one.
  void setScript(const bindings::Context* c);
};

std::string violationText(const csp::Violation& v);  // for the console
bindings::Event* violationEvent(bindings::Context& c, const csp::Violation& v, const ViolationPlace& place);
// To the servers that the policy names. `reports` counts them.
std::vector<ipc::StartFetch> violationReports(const csp::Violation& v, const ViolationPlace& place, int& reports);

}  // namespace twb::renderer
