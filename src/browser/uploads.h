#pragma once

#include <memory>
#include <string>
#include <vector>

#include "browser/files.h"
#include "ipc/messages.h"

namespace twb::browser {

class Browser;
class Tab;

// Files that the user chooses for pages. With the chooser of the desktop if there is one, else with our
// own, which the window shows. A page only gets the open files with their names, never a path.
class Uploads {
 public:
  Uploads(Browser& browser, Files& files) : browser_(browser), files_(files) {}

  // The page has asked for this. It always gets an answer, as long as it is there.
  void ask(const std::shared_ptr<Tab>& tab, uint32_t page, ipc::AskForFiles m);

  // ---- For our own chooser ----
  void list(ipc::ChoiceId id, const std::string& path);
  void openTyped(ipc::ChoiceId id, const std::string& path);  // a file, or a directory to look at
  void open(ipc::ChoiceId id, std::vector<std::string> paths);
  void cancel(ipc::ChoiceId id);

  void on(ipc::FileChosen m);
  void on(const ipc::ChoiceEnded& m);
  void on(ipc::DirectoryListed m);
  void onFilesGone();

 private:
  struct Choice {
    ipc::ChoiceId id = 0;
    std::weak_ptr<Tab> tab;
    uint32_t page = 0;
    ipc::AskForFiles asked;
    bool isOwn = false;      // our own chooser is open
    bool hasFiles = false;
    std::string typed;       // may be a file
  };
  Choice* find(ipc::ChoiceId id);
  void end(ipc::ChoiceId id, bool isCancelled);

  Browser& browser_;
  Files& files_;
  std::vector<Choice> choices_;
};

}  // namespace twb::browser
