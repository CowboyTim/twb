// twb-files: saves downloads, and opens the files that the user has chosen.

#include <dirent.h>
#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string_view>
#include <utility>

#include "base/event_loop.h"
#include "base/log.h"
#include "base/strings.h"
#include "files/desktop.h"
#include "files/folder.h"
#include "files/names.h"
#include "ipc/channel.h"
#include "ipc/files_messages.h"
#include "ipc/messages.h"
#include "sandbox/process.h"
#include "sandbox/sandbox.h"

namespace {

using namespace twb;
using namespace twb::ipc;

constexpr size_t kMaxFiles = 1000;
constexpr size_t kMaxListed = 32 * 1024;  // bytes of names, to fit into a message

class Service {
 public:
  Service(EventLoop& loop, const std::string& downloads, bool hasDesktop)
      : folder_(downloads),
        desktop_(hasDesktop ? files::createDesktop(loop) : nullptr),
        channel_(
            loop, UniqueFd(sandbox::kChannelFd),
            [this](BrowserToFiles m) { std::visit([this](auto&& message) { on(std::move(message)); }, std::move(m)); },
            // What is not complete goes with the folder.
            [&loop](std::string_view) { loop.quit(); }) {}

 private:
  void on(CreateDownload m) {
    auto made = folder_.create(m.download, m.name);
    if (auto* file = std::get_if<files::Folder::File>(&made)) {
      channel_.send(DownloadCreated{m.download, std::move(file->fd), std::move(file->name)});
    } else {
      channel_.send(DownloadFailed{m.download, std::get<files::Folder::Problem>(made).text});
    }
  }
  void on(WriteDownload m) {
    const auto bytes = m.bytes.map(kMaxSavedBytes);
    const std::string problem = bytes ? folder_.write(m.download, bytes->bytes()) : "it is too large";
    if (problem.empty()) return;
    folder_.discard(m.download);
    channel_.send(DownloadFailed{m.download, problem});
  }
  void on(FinishDownload m) {
    std::string name;
    const std::string problem = folder_.finish(m.download, name);
    if (problem.empty()) {
      channel_.send(DownloadFinished{m.download, name});
    } else {
      channel_.send(DownloadFailed{m.download, problem});
    }
  }
  void on(DiscardDownload m) { folder_.discard(m.download); }
  void on(OpenDownload m) {
    const std::string path = folder_.pathOf(m.download);
    if (path.empty() || !desktop_) return;
    if (m.isFolder) {
      desktop_->showInFolder(path);
    } else {
      desktop_->open(path);
    }
  }

  void on(ChooseFiles m) {
    if (!desktop_) return void(channel_.send(ChoiceEnded{m.choice, ChoiceResult::NoChooser}));
    desktop_->chooseFiles(m.isMultiple, m.accept, [this, id = m.choice](files::Desktop::Outcome outcome, const std::vector<std::string>& paths) {
      if (outcome == files::Desktop::Outcome::Chosen) return on(OpenFiles{id, paths});
      channel_.send(ChoiceEnded{id, outcome == files::Desktop::Outcome::Cancelled ? ChoiceResult::Cancelled : ChoiceResult::NoChooser});
    });
  }
  void on(OpenFiles m) {
    if (m.paths.size() > kMaxFiles) m.paths.resize(kMaxFiles);
    for (const std::string& path : m.paths) {
      // Something else than a file might wait for ever.
      UniqueFd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY));
      struct stat s {};
      if (!fd || ::fstat(fd.get(), &s) != 0 || !S_ISREG(s.st_mode)) {
        TWB_LOG(Info) << "a file that was chosen cannot be read";
        continue;
      }
      const std::string name = path.substr(path.rfind('/') + 1);
      channel_.send(FileChosen{m.choice, cleanText(name, 255), files::typeOfFile(name), std::move(fd),
                               int64_t{s.st_mtim.tv_sec} * 1000 + s.st_mtim.tv_nsec / 1'000'000});
    }
    channel_.send(ChoiceEnded{m.choice, ChoiceResult::Done});
  }
  void on(ListDirectory m) {
    const char* const home = std::getenv("HOME");
    std::filesystem::path path = m.path.empty() ? home ? home : "/" : m.path;
    path = ("/" / path).lexically_normal();
    DirectoryListed out{.choice = m.choice, .path = path.string(), .error = {}, .entries = {}};
    while (out.path.size() > 1 && out.path.ends_with('/')) out.path.pop_back();
    const std::unique_ptr<DIR, int (*)(DIR*)> dir(::opendir(out.path.c_str()), &::closedir);
    if (!dir) out.error = std::strerror(errno);
    while (const dirent* e = dir ? ::readdir(dir.get()) : nullptr) {
      const std::string name = e->d_name;
      // Those that cannot be shown cannot be chosen here either.
      if (name.starts_with('.') || cleanText(name, 255) != name) continue;
      struct stat s {};
      if (::fstatat(::dirfd(dir.get()), e->d_name, &s, 0) != 0 || (!S_ISDIR(s.st_mode) && !S_ISREG(s.st_mode))) continue;
      out.entries.push_back({name, S_ISDIR(s.st_mode)});
    }
    std::sort(out.entries.begin(), out.entries.end(), [](const DirectoryEntry& a, const DirectoryEntry& b) {
      const std::string x = toAsciiLower(a.name), y = toAsciiLower(b.name);
      return std::tie(b.isDirectory, x, a.name) < std::tie(a.isDirectory, y, b.name);
    });
    size_t bytes = 0, count = 0;
    while (count < out.entries.size() && (bytes += out.entries[count].name.size() + 5) <= kMaxListed) ++count;
    out.isCut = count < out.entries.size();
    out.entries.resize(count);
    channel_.send(std::move(out));
  }

  files::Folder folder_;
  const std::unique_ptr<files::Desktop> desktop_;
  Channel<BrowserToFiles, FilesToBrowser> channel_;
};

}  // namespace

int main(int argc, char** argv) {
  std::string downloads;
  bool isSandboxed = true, hasDesktop = true;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--no-sandbox") isSandboxed = false;
    if (arg == "--no-desktop") hasDesktop = false;
    if (arg == "--downloads" && i + 1 < argc) downloads = argv[++i];
  }
  // It ends by itself when the browser does, once it has cleaned up.
  ::prctl(PR_SET_PDEATHSIG, 0);
  if (isSandboxed) sandbox::enter(sandbox::Policy::Files, {}, downloads.empty() ? std::vector<std::string>() : std::vector{downloads});
  EventLoop loop;
  Service service(loop, downloads, hasDesktop);
  loop.run();
}
