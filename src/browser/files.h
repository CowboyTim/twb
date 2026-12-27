#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "ipc/channel.h"
#include "ipc/files_messages.h"
#include "sandbox/process.h"

namespace twb::browser {

class Browser;

// The process that gets at the user's files. It is started before the browser gives up its own
// right to them, so there is no other if it crashes.
class Files {
 public:
  struct Handler {
    std::function<void(ipc::DownloadCreated)> onCreated;
    std::function<void(ipc::DownloadFinished)> onFinished;
    std::function<void(ipc::DownloadFailed)> onFailed;
    std::function<void(ipc::DirectoryListed)> onListed;
    std::function<void(ipc::FileChosen)> onChosen;
    std::function<void(ipc::ChoiceEnded)> onChoiceEnded;
    std::function<void()> onGone;
  };
  Files(Browser& browser, Handler handler) : browser_(browser), handler_(std::move(handler)) {}
  // Lets it remove what is not complete.
  ~Files();

  // Without a directory nothing can be saved.
  bool start(const std::string& downloads);
  // Returns false if it is not there any more.
  bool send(ipc::BrowserToFiles m);

 private:
  Browser& browser_;
  const Handler handler_;
  std::unique_ptr<sandbox::Process> process_;
  std::unique_ptr<ipc::Channel<ipc::FilesToBrowser, ipc::BrowserToFiles>> channel_;
};

// Where the user keeps downloads, following xdg-user-dirs. Empty if there is no home directory.
std::string defaultDownloadDirectory();

}  // namespace twb::browser
