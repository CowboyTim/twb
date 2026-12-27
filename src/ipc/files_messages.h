#pragma once

#include <cstdint>
#include <string>
#include <variant>
#include <vector>

#include "base/unique_fd.h"
#include "ipc/shared_blob.h"

// The files process is the only one that gets at the user's files: it saves
// downloads, and opens what the user has chosen. It hears from the browser only, and
// gives out open files, never a way to others.

namespace twb::ipc {

using DownloadId = uint32_t;  // numbered by the browser
using ChoiceId = uint32_t;    // likewise

// ---- Browser to files ----

// Leads to a DownloadCreated or DownloadFailed. The name is only a suggestion.
struct CreateDownload {
  DownloadId download = 0;
  std::string name;
  template <typename V> void visit(V& v) { v(download, name); }
};
// Puts these at the end of the file. For what comes from a page and not from the network.
struct WriteDownload {
  DownloadId download = 0;
  SharedBlob bytes;
  template <typename V> void visit(V& v) { v(download, bytes); }
};
// It is complete, and gets its name. Leads to a DownloadFinished or DownloadFailed.
struct FinishDownload {
  DownloadId download = 0;
  template <typename V> void visit(V& v) { v(download); }
};
// Nobody wants it any more. Those that are finished stay.
struct DiscardDownload {
  DownloadId download = 0;
  template <typename V> void visit(V& v) { v(download); }
};
// With the program that the user has for it, or its folder in the file manager.
struct OpenDownload {
  DownloadId download = 0;
  bool isFolder = false;
  template <typename V> void visit(V& v) { v(download, isFolder); }
};

// Lets the user choose with the chooser of the desktop. Leads to any number of FileChosen, and
// to a ChoiceEnded.
struct ChooseFiles {
  ChoiceId choice = 0;
  bool isMultiple = false;
  std::vector<std::string> accept;  // types such as image/*, or endings such as .pdf
  template <typename V> void visit(V& v) { v(choice, isMultiple, accept); }
};
// For the browser's own chooser. The first leads to a DirectoryListed, with an empty path for the
// user's home; the second is answered as ChooseFiles is.
struct ListDirectory {
  ChoiceId choice = 0;
  std::string path;
  template <typename V> void visit(V& v) { v(choice, path); }
};
struct OpenFiles {
  ChoiceId choice = 0;
  std::vector<std::string> paths;
  template <typename V> void visit(V& v) { v(choice, paths); }
};

using BrowserToFiles =
    std::variant<CreateDownload, WriteDownload, FinishDownload, DiscardDownload, OpenDownload, ChooseFiles, ListDirectory, OpenFiles>;

// ---- Files to browser ----

struct DownloadCreated {
  DownloadId download = 0;
  UniqueFd file;  // for writing only
  std::string name;
  template <typename V> void visit(V& v) { v(download, file, name); }
};
struct DownloadFinished {
  DownloadId download = 0;
  std::string name;  // may be another than at first
  template <typename V> void visit(V& v) { v(download, name); }
};
struct DownloadFailed {
  DownloadId download = 0;
  std::string error;
  template <typename V> void visit(V& v) { v(download, error); }
};

struct FileChosen {
  ChoiceId choice = 0;
  std::string name;
  std::string type;  // going by the name; may be empty
  UniqueFd file;  // for reading only
  int64_t modified = 0;  // milliseconds since 1970
  template <typename V> void visit(V& v) { v(choice, name, type, file, modified); }
};
enum class ChoiceResult : uint8_t {
  Done,
  Cancelled,
  NoChooser,  // the desktop has none
  kLast = NoChooser
};
struct ChoiceEnded {
  ChoiceId choice = 0;
  ChoiceResult result = ChoiceResult::Done;
  template <typename V> void visit(V& v) { v(choice, result); }
};

struct DirectoryEntry {
  std::string name;
  bool isDirectory = false;
  template <typename V> void visit(V& v) { v(name, isDirectory); }
};
struct DirectoryListed {
  ChoiceId choice = 0;
  std::string path;  // without . and ..
  std::string error;
  std::vector<DirectoryEntry> entries;  // sorted
  bool isCut = false;                   // there are more
  template <typename V> void visit(V& v) { v(choice, path, error, entries, isCut); }
};

using FilesToBrowser = std::variant<DownloadCreated, DownloadFinished, DownloadFailed, FileChosen, ChoiceEnded, DirectoryListed>;

}  // namespace twb::ipc
