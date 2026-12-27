#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/event_loop.h"

namespace twb::files {

// What the user's desktop does for programs, over D-Bus: choosing files and
// opening them. All of it works without, only not as well.
class Desktop {
 public:
  virtual ~Desktop() = default;

  enum class Outcome { Chosen, Cancelled, Unavailable };
  using ChoiceHandler = std::function<void(Outcome outcome, const std::vector<std::string>& paths)>;
  // The handler is called once, later.
  virtual void chooseFiles(bool isMultiple, const std::vector<std::string>& accept, ChoiceHandler handler) = 0;
  // With the program for its type, which the user may be asked for.
  virtual void open(const std::string& path) = 0;
  virtual void showInFolder(const std::string& path) = 0;
};

// Connects when it is first needed.
std::unique_ptr<Desktop> createDesktop(EventLoop& loop);

// The path of a file:// address, or nothing if it is none on this computer.
std::optional<std::string> pathOfFileUrl(const std::string& url);
std::string fileUrlOf(const std::string& path);

// How the portal wants what an <input> accepts: patterns for names, in any case, and types.
struct Filter {
  bool isType = false;
  std::string text;
  bool operator==(const Filter&) const = default;
};
std::vector<Filter> filtersFor(const std::vector<std::string>& accept);

}  // namespace twb::files
