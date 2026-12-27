#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "browser/files.h"
#include "ipc/network_messages.h"

namespace twb::browser {

class Browser;
struct Session;

struct Download {
  enum class State { Running, Done, Failed, Cancelled };
  ipc::DownloadId id = 0;
  std::string name;  // of the file
  std::string from;  // the host, or empty if it comes from the page itself
  State state = State::Running;
  uint64_t received = 0;
  int64_t length = -1;  // if known
  std::string error;
  bool isIncognito = false;

  ipc::NavigationId navigation = 0;    // while it is loading, unless there are bytes
  std::shared_ptr<Session> session;    // likewise
  std::weak_ptr<Session> owner;        // the session it was started in, which an incognito window must match
  std::vector<ipc::SharedBlob> bytes;  // of the page
};

// What has been saved since the browser was started. Nothing of this list is kept.
class Downloads {
 public:
  Downloads(Browser& browser, Files& files) : browser_(browser), files_(files) {}

  // Takes over a navigation that is ready. The name is what the page wants; the server's comes first.
  void save(std::shared_ptr<Session> session, bool isIncognito, ipc::NavigationReady ready, const std::string& name = "");
  // Loads this first.
  void load(std::shared_ptr<Session> session, bool isIncognito, ipc::Navigate request, const std::string& name);
  void saveBytes(std::shared_ptr<Session> session, bool isIncognito, const std::string& name, const std::string& type,
                 std::vector<ipc::SharedBlob> bytes);

  const std::vector<Download>& items() const { return items_; }  // the newest last
  void cancel(ipc::DownloadId id);
  void remove(ipc::DownloadId id);  // from the list, not the file; cancels it if it is still running
  void open(ipc::DownloadId id, bool isFolder);
  void onIncognitoEnded();

  void on(ipc::DownloadCreated m);
  void on(const ipc::DownloadFinished& m);
  void on(const ipc::DownloadFailed& m);
  void onFilesGone();

 private:
  Download* find(ipc::DownloadId id);
  Download& add(const std::shared_ptr<Session>& session, bool isIncognito, const std::string& name, const std::string& url);
  void create(Download& d);
  void end(Download& d, Download::State state, const std::string& error = "");
  void changed();

  Browser& browser_;
  Files& files_;
  std::vector<Download> items_;
};

// "1.5 MB"
std::string sizeText(uint64_t bytes);

}  // namespace twb::browser
