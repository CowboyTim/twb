#include "files/desktop.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/epoll.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <utility>

#include "base/log.h"
#include "base/strings.h"
#include "base/unique_fd.h"

namespace twb::files {
namespace {

// ---- libdbus ----

// It is loaded only if it is there. These are the parts of its interface that are used here,
// which has not changed since version 1.0.
struct DBusConnection;
struct DBusMessage;
struct DBusError {
  const char* name;
  const char* message;
  unsigned int dummy : 5;
  void* padding;
};
struct DBusMessageIter {
  void* opaque[16];  // the real one is a little smaller
};
constexpr int kSessionBus = 0;
constexpr int kMethodReturn = 2, kErrorReply = 3, kSignal = 4;
constexpr int kString = 's', kUint32 = 'u', kBoolean = 'b', kUnixFd = 'h', kArray = 'a', kVariant = 'v', kStruct = 'r', kDictEntry = 'e';

struct Library {
  void (*error_init)(DBusError*);
  void (*error_free)(DBusError*);
  DBusConnection* (*bus_get_private)(int, DBusError*);
  void (*connection_set_exit_on_disconnect)(DBusConnection*, uint32_t);
  uint32_t (*connection_get_unix_fd)(DBusConnection*, int*);
  uint32_t (*connection_read_write)(DBusConnection*, int);
  uint32_t (*connection_get_is_connected)(DBusConnection*);
  DBusMessage* (*connection_pop_message)(DBusConnection*);
  uint32_t (*connection_send)(DBusConnection*, DBusMessage*, uint32_t*);
  void (*connection_flush)(DBusConnection*);
  void (*connection_close)(DBusConnection*);
  void (*connection_unref)(DBusConnection*);
  void (*bus_add_match)(DBusConnection*, const char*, DBusError*);
  DBusMessage* (*message_new_method_call)(const char*, const char*, const char*, const char*);
  void (*message_unref)(DBusMessage*);
  int (*message_get_type)(DBusMessage*);
  uint32_t (*message_get_reply_serial)(DBusMessage*);
  const char* (*message_get_path)(DBusMessage*);
  const char* (*message_get_error_name)(DBusMessage*);
  uint32_t (*message_is_signal)(DBusMessage*, const char*, const char*);
  uint32_t (*message_iter_init)(DBusMessage*, DBusMessageIter*);
  void (*message_iter_init_append)(DBusMessage*, DBusMessageIter*);
  int (*message_iter_get_arg_type)(DBusMessageIter*);
  void (*message_iter_get_basic)(DBusMessageIter*, void*);
  void (*message_iter_recurse)(DBusMessageIter*, DBusMessageIter*);
  uint32_t (*message_iter_next)(DBusMessageIter*);
  uint32_t (*message_iter_append_basic)(DBusMessageIter*, int, const void*);
  uint32_t (*message_iter_open_container)(DBusMessageIter*, int, const char*, DBusMessageIter*);
  uint32_t (*message_iter_close_container)(DBusMessageIter*, DBusMessageIter*);
};

const Library* library() {
  static const Library* const loaded = []() -> const Library* {
    void* const handle = ::dlopen("libdbus-1.so.3", RTLD_NOW | RTLD_LOCAL);
    if (!handle) return nullptr;
    static Library l;
    bool isComplete = true;
    const auto load = [&](auto& function, const char* name) {
      function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(::dlsym(handle, name));
      isComplete &= function != nullptr;
    };
#define TWB_LOAD(name) load(l.name, "dbus_" #name)
    TWB_LOAD(error_init);
    TWB_LOAD(error_free);
    TWB_LOAD(bus_get_private);
    TWB_LOAD(connection_set_exit_on_disconnect);
    TWB_LOAD(connection_get_unix_fd);
    TWB_LOAD(connection_read_write);
    TWB_LOAD(connection_get_is_connected);
    TWB_LOAD(connection_pop_message);
    TWB_LOAD(connection_send);
    TWB_LOAD(connection_flush);
    TWB_LOAD(connection_close);
    TWB_LOAD(connection_unref);
    TWB_LOAD(bus_add_match);
    TWB_LOAD(message_new_method_call);
    TWB_LOAD(message_unref);
    TWB_LOAD(message_get_type);
    TWB_LOAD(message_get_reply_serial);
    TWB_LOAD(message_get_path);
    TWB_LOAD(message_get_error_name);
    TWB_LOAD(message_is_signal);
    TWB_LOAD(message_iter_init);
    TWB_LOAD(message_iter_init_append);
    TWB_LOAD(message_iter_get_arg_type);
    TWB_LOAD(message_iter_get_basic);
    TWB_LOAD(message_iter_recurse);
    TWB_LOAD(message_iter_next);
    TWB_LOAD(message_iter_append_basic);
    TWB_LOAD(message_iter_open_container);
    TWB_LOAD(message_iter_close_container);
#undef TWB_LOAD
    return isComplete ? &l : nullptr;
  }();
  return loaded;
}

// Appends the arguments of a call.
class Arguments {
 public:
  Arguments(const Library& l, DBusMessage* m) : l_(l) { l_.message_iter_init_append(m, &at_); }

  void string(const std::string& s) {
    const char* const text = s.c_str();
    l_.message_iter_append_basic(&at_, kString, &text);
  }
  void number(uint32_t n) { l_.message_iter_append_basic(&at_, kUint32, &n); }
  void boolean(bool b) {
    const uint32_t n = b;
    l_.message_iter_append_basic(&at_, kBoolean, &n);
  }
  void file(int fd) { l_.message_iter_append_basic(&at_, kUnixFd, &fd); }
  void within(int type, const char* signature, const std::function<void()>& fill) {
    DBusMessageIter outer = at_, inner{};
    l_.message_iter_open_container(&outer, type, signature, &inner);
    at_ = inner;
    fill();
    inner = at_;
    l_.message_iter_close_container(&outer, &inner);
    at_ = outer;
  }
  // One of the options that portals take.
  void option(const std::string& name, const char* signature, const std::function<void()>& value) {
    within(kDictEntry, nullptr, [&] {
      string(name);
      within(kVariant, signature, value);
    });
  }

 private:
  const Library& l_;
  DBusMessageIter at_{};
};

constexpr char kPortal[] = "org.freedesktop.portal.Desktop", kPortalPath[] = "/org/freedesktop/portal/desktop";
constexpr size_t kMaxFiles = 1000;

class Bus final : public Desktop {
 public:
  explicit Bus(EventLoop& loop) : loop_(loop) {}
  ~Bus() override { disconnect(); }

  void chooseFiles(bool isMultiple, const std::vector<std::string>& accept, ChoiceHandler handler) override {
    const std::string token = "twb" + std::to_string(++lastToken_);
    if (!connect()) return loop_.post([handler = std::move(handler)] { handler(Outcome::Unavailable, {}); });
    choices_.emplace(token, std::move(handler));
    const uint32_t serial = call(kPortal, kPortalPath, "org.freedesktop.portal.FileChooser", "OpenFile", [&](Arguments& a) {
      a.string("");  // the window that this belongs to, which only the GPU process knows
      a.string(isMultiple ? "Choose files" : "Choose a file");
      a.within(kArray, "{sv}", [&] {
        a.option("handle_token", "s", [&] { a.string(token); });
        a.option("multiple", "b", [&] { a.boolean(isMultiple); });
        const auto filters = filtersFor(accept);
        if (filters.empty()) return;
        a.option("filters", "a(sa(us))", [&] {
          a.within(kArray, "(sa(us))", [&] {
            const auto add = [&](const char* name, const std::vector<Filter>& list) {
              a.within(kStruct, nullptr, [&] {
                a.string(name);
                a.within(kArray, "(us)", [&] {
                  for (const Filter& f : list) {
                    a.within(kStruct, nullptr, [&] {
                      a.number(f.isType);
                      a.string(f.text);
                    });
                  }
                });
              });
            };
            add("What the page asks for", filters);
            // Pages are often wrong about what they can use.
            add("All files", {{false, "*"}});
          });
        });
      });
    });
    if (serial) {
      calls_.emplace(serial, token);
    } else {
      end(token, Outcome::Unavailable, {});
    }
  }

  void open(const std::string& path) override {
    const UniqueFd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
    if (!fd || !connect()) return;
    call(kPortal, kPortalPath, "org.freedesktop.portal.OpenURI", "OpenFile", [&](Arguments& a) {
      a.string("");
      a.file(fd.get());
      a.within(kArray, "{sv}", [] {});
    });
  }

  void showInFolder(const std::string& path) override {
    if (!connect()) return;
    call("org.freedesktop.FileManager1", "/org/freedesktop/FileManager1", "org.freedesktop.FileManager1", "ShowItems", [&](Arguments& a) {
      a.within(kArray, "s", [&] { a.string(fileUrlOf(path)); });
      a.string("");
    });
  }

 private:
  bool connect() {
    if (connection_) return true;
    const Library* const l = library();
    // Without an address libdbus would try to start a bus of its own.
    if (!l || !std::getenv("DBUS_SESSION_BUS_ADDRESS")) return false;
    DBusError error{};
    l->error_init(&error);
    connection_ = l->bus_get_private(kSessionBus, &error);
    if (!connection_) {
      TWB_LOG(Info) << "no D-Bus: " << (error.message ? error.message : "");
    }
    l->error_free(&error);
    if (!connection_) return false;
    l->connection_set_exit_on_disconnect(connection_, 0);
    l->bus_add_match(connection_, "type='signal',interface='org.freedesktop.portal.Request',member='Response'", nullptr);
    l->connection_flush(connection_);
    if (!l->connection_get_unix_fd(connection_, &fd_)) return disconnect(), false;
    loop_.watch(fd_, EPOLLIN, [this](uint32_t) { read(); });
    return true;
  }

  void disconnect() {
    if (!connection_) return;
    if (fd_ >= 0) loop_.unwatch(std::exchange(fd_, -1));
    library()->connection_close(connection_);
    library()->connection_unref(std::exchange(connection_, nullptr));
  }

  // Returns the number that the answer will have, or 0.
  uint32_t call(const char* name, const char* path, const char* interface, const char* method, const std::function<void(Arguments&)>& fill) {
    const Library& l = *library();
    DBusMessage* const m = l.message_new_method_call(name, path, interface, method);
    if (!m) return 0;
    Arguments a(l, m);
    fill(a);
    uint32_t serial = 0;
    if (!l.connection_send(connection_, m, &serial)) serial = 0;
    l.connection_flush(connection_);
    l.message_unref(m);
    return serial;
  }

  void read() {
    const Library& l = *library();
    l.connection_read_write(connection_, 0);
    while (connection_) {
      DBusMessage* const m = l.connection_pop_message(connection_);
      if (!m) break;
      on(m);
      l.message_unref(m);
    }
    if (l.connection_get_is_connected(connection_)) return;
    disconnect();
    calls_.clear();
    while (!choices_.empty()) end(choices_.begin()->first, Outcome::Unavailable, {});
  }

  void on(DBusMessage* m) {
    const Library& l = *library();
    const int type = l.message_get_type(m);
    if (type == kMethodReturn || type == kErrorReply) {
      const auto c = calls_.extract(l.message_get_reply_serial(m));
      if (type == kMethodReturn) return;
      const char* const name = l.message_get_error_name(m);
      TWB_LOG(Info) << "the desktop answers " << (name ? name : "with an error");
      if (c) end(c.mapped(), Outcome::Unavailable, {});
      return;
    }
    if (type != kSignal || !l.message_is_signal(m, "org.freedesktop.portal.Request", "Response")) return;
    const char* const path = l.message_get_path(m);
    const std::string handle = path ? path : "";
    const std::string token = handle.substr(handle.rfind('/') + 1);
    if (!choices_.contains(token)) return;

    DBusMessageIter i{};
    uint32_t response = 2;  // ended in some other way
    std::vector<std::string> paths;
    if (l.message_iter_init(m, &i) && l.message_iter_get_arg_type(&i) == kUint32) {
      l.message_iter_get_basic(&i, &response);
      if (l.message_iter_next(&i) && l.message_iter_get_arg_type(&i) == kArray) readResults(i, paths);
    }
    end(token, response == 0 ? Outcome::Chosen : Outcome::Cancelled, paths);
  }

  // Of a{sv}, only "uris" matters, which is an array of strings.
  static void readResults(DBusMessageIter& results, std::vector<std::string>& paths) {
    const Library& l = *library();
    DBusMessageIter entry{};
    for (l.message_iter_recurse(&results, &entry); l.message_iter_get_arg_type(&entry) == kDictEntry; l.message_iter_next(&entry)) {
      DBusMessageIter pair{}, value{}, url{};
      l.message_iter_recurse(&entry, &pair);
      if (l.message_iter_get_arg_type(&pair) != kString) return;
      const char* name = nullptr;
      l.message_iter_get_basic(&pair, &name);
      if (std::string_view(name) != "uris" || !l.message_iter_next(&pair) || l.message_iter_get_arg_type(&pair) != kVariant) continue;
      l.message_iter_recurse(&pair, &value);
      if (l.message_iter_get_arg_type(&value) != kArray) continue;
      for (l.message_iter_recurse(&value, &url); l.message_iter_get_arg_type(&url) == kString && paths.size() < kMaxFiles; l.message_iter_next(&url)) {
        const char* text = nullptr;
        l.message_iter_get_basic(&url, &text);
        if (auto path = pathOfFileUrl(text)) paths.push_back(std::move(*path));
      }
    }
  }

  void end(const std::string& token, Outcome outcome, const std::vector<std::string>& paths) {
    auto c = choices_.extract(token);
    if (!c) return;
    loop_.post([handler = std::move(c.mapped()), outcome, paths] { handler(outcome, paths); });
  }

  EventLoop& loop_;
  DBusConnection* connection_ = nullptr;
  int fd_ = -1;
  uint32_t lastToken_ = 0;
  std::map<std::string, ChoiceHandler> choices_;  // by the token of the request
  std::map<uint32_t, std::string> calls_;         // the token by the serial of the call
};

}  // namespace

std::unique_ptr<Desktop> createDesktop(EventLoop& loop) { return std::make_unique<Bus>(loop); }

std::optional<std::string> pathOfFileUrl(const std::string& url) {
  std::string_view rest = url;
  if (!rest.starts_with("file://")) return std::nullopt;
  rest.remove_prefix(7);
  if (rest.starts_with("localhost/")) rest.remove_prefix(9);
  if (!rest.starts_with('/')) return std::nullopt;
  const auto digit = [](char c) { return isAsciiDigit(c) ? c - '0' : asciiLower(c) >= 'a' && asciiLower(c) <= 'f' ? asciiLower(c) - 'a' + 10 : -1; };
  std::string out;
  for (size_t i = 0; i < rest.size(); ++i) {
    if (rest[i] != '%') {
      out += rest[i];
      continue;
    }
    if (i + 2 >= rest.size() || digit(rest[i + 1]) < 0 || digit(rest[i + 2]) < 0) return std::nullopt;
    out += static_cast<char>(digit(rest[i + 1]) * 16 + digit(rest[i + 2]));
    if (out.back() == '\0') return std::nullopt;
    i += 2;
  }
  return out;
}

std::string fileUrlOf(const std::string& path) {
  constexpr char kHex[] = "0123456789ABCDEF";
  std::string out = "file://";
  for (const char c : path) {
    if (isAsciiAlnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~') {
      out += c;
    } else {
      const auto b = static_cast<uint8_t>(c);
      out += {'%', kHex[b >> 4], kHex[b & 15]};
    }
  }
  return out;
}

std::vector<Filter> filtersFor(const std::vector<std::string>& accept) {
  std::vector<Filter> out;
  for (const std::string& a : accept) {
    if (a.starts_with('.') && a.size() > 1) {
      std::string pattern = "*.";
      for (const char c : a.substr(1)) {
        const char l = asciiLower(c);
        if (l >= 'a' && l <= 'z') {
          pattern += {'[', l, static_cast<char>(l - 32), ']'};
        } else if (c == '*' || c == '?' || c == '[' || c == ']' || c == '\\') {
          pattern += '?';
        } else {
          pattern += c;
        }
      }
      out.push_back({false, std::move(pattern)});
    } else if (a.find('/') != std::string::npos) {
      out.push_back({true, toAsciiLower(a)});
    }
  }
  return out;
}

}  // namespace twb::files
