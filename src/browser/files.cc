#include "browser/files.h"

#include <cstdlib>
#include <utility>

#include "base/log.h"
#include "browser/browser.h"
#include "files/user_dirs.h"
#include "storage/file.h"

namespace twb::browser {

using namespace ipc;

Files::~Files() {
  channel_ = nullptr;
  if (process_) process_->letGo();
}

bool Files::start(const std::string& downloads) {
  auto [ours, theirs] = createSocketPair();
  std::vector<std::string> args;
  if (!downloads.empty()) args.insert(args.end(), {"--downloads", downloads});
  if (browser_.options().headless && !browser_.options().usesDesktop) args.push_back("--no-desktop");
  const auto onGone = [this](const std::string& how) {
    if (!channel_) return;
    TWB_LOG(Error) << "the files process ended with " << how;
    channel_ = nullptr;
    handler_.onGone();
  };
  process_ = browser_.launch("twb-files", Browser::Isolation::Files, std::move(args), std::move(theirs), onGone);
  if (!process_) return false;
  channel_ = std::make_unique<Channel<FilesToBrowser, BrowserToFiles>>(
      browser_.loop(), std::move(ours),
      [this](FilesToBrowser m) {
        std::visit(
            [this](auto&& message) {
              using T = std::decay_t<decltype(message)>;
              if constexpr (std::is_same_v<T, DownloadCreated>) handler_.onCreated(std::move(message));
              if constexpr (std::is_same_v<T, DownloadFinished>) handler_.onFinished(std::move(message));
              if constexpr (std::is_same_v<T, DownloadFailed>) handler_.onFailed(std::move(message));
              if constexpr (std::is_same_v<T, DirectoryListed>) handler_.onListed(std::move(message));
              if constexpr (std::is_same_v<T, FileChosen>) handler_.onChosen(std::move(message));
              if constexpr (std::is_same_v<T, ChoiceEnded>) handler_.onChoiceEnded(std::move(message));
            },
            std::move(m));
      },
      [onGone](std::string_view reason) { onGone(std::string(reason)); });
  return true;
}

bool Files::send(BrowserToFiles m) {
  if (!channel_) return false;
  channel_->send(std::move(m));
  return true;
}

std::string defaultDownloadDirectory() {
  const char* const home = std::getenv("HOME");
  if (!home || home[0] != '/') return "";
  const char* const config = std::getenv("XDG_CONFIG_HOME");
  const std::string directory = config && config[0] == '/' ? config : std::string(home) + "/.config";
  const auto text = storage::readFile(directory + "/user-dirs.dirs");
  std::string found = text ? files::downloadDirectoryIn(*text, home) : "";
  return found.empty() ? std::string(home) + "/Downloads" : found;
}

}  // namespace twb::browser
