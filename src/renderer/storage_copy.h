#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>

#include "bindings/context.h"
#include "ipc/messages.h"

namespace twb::renderer {

std::string bytesOf(const std::u16string& s);
std::optional<std::u16string> textOf(const std::string& bytes);  // nothing for half a character

// This page's copy of a storage area that the browser process keeps. Scripts
// see their own changes at once; everybody agrees on the result in the end, as
// the browser tells all pages the changes in the same order.
class StorageCopy final : public bindings::StorageArea {
 public:
  using Load = std::function<std::optional<ipc::StorageContents>()>;
  using Send = std::function<void(ipc::ChangeStorage)>;
  StorageCopy(bool isSession, Load load, Send send)
      : isSession_(isSession), load_(std::move(load)), send_(std::move(send)) {}

  const std::map<std::u16string, std::u16string>& items() override;
  bool set(const std::u16string& key, const std::u16string& value) override;
  void remove(const std::u16string& key) override;
  void clear() override;

  // Some changes have not been told.
  void reload();

  struct Change {
    std::optional<std::u16string> key, oldValue, value;
  };
  // Nothing if the message makes no sense.
  std::optional<Change> onChanged(const ipc::StorageChanged& m);

 private:
  void ensureLoaded();
  void send(const std::u16string* key, const std::u16string* value);

  const bool isSession_;
  const Load load_;
  const Send send_;
  bool isLoaded_ = false;
  uint64_t version_ = 0;
  size_t size_ = 0;  // bytes
  std::map<std::u16string, std::u16string> items_;
  // Own changes that have not come back yet. What others did before them does
  // not matter any more.
  std::map<std::u16string, size_t> pending_;
  size_t pendingClears_ = 0;
};

}  // namespace twb::renderer
