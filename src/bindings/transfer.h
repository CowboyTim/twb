#pragma once

#include <string>
#include <utility>
#include <vector>

#include "bindings/objects.h"

namespace twb::bindings {

// What is copied, cut or pasted, as scripts see it.
class DataTransfer final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  void trace(js::Tracer& t) override;
  enum class Mode : uint8_t { Closed, Read, Write };
  Mode mode = Mode::Write;
  struct Item {
    std::string type, text;
    js::Value file;  // instead of the text
  };
  std::vector<Item> entries;
  Exotic *items = nullptr, *files = nullptr;  // the objects for these, once asked for
  std::string dropEffect = "none", effectAllowed = "none";
  // Null if there is none of that type.
  const std::string* text(std::string_view type) const;
  void put(const std::string& type, std::string text);
};

class DataTransferItemList final : public Exotic {
 public:
  DataTransferItemList(js::Shape* shape, Id i, DataTransfer* d) : Exotic(shape, i), data(d) {}
  void trace(js::Tracer& t) override {
    Exotic::trace(t);
    t.visit(data);
  }
  uint32_t size(Context&) override { return data->mode == DataTransfer::Mode::Closed ? 0 : static_cast<uint32_t>(data->entries.size()); }
  js::Value at(Context& c, uint32_t i) override;
  DataTransfer* const data;
};

class DataTransferItem final : public Wrapper {
 public:
  DataTransferItem(js::Shape* shape, Id i, DataTransfer::Item v) : Wrapper(shape, i), item(std::move(v)) {}
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    t.visit(item.file);
  }
  const DataTransfer::Item item;
};

class FileList final : public Exotic {
 public:
  using Exotic::Exotic;
  void trace(js::Tracer& t) override {
    Exotic::trace(t);
    for (const js::Value v : files) t.visit(v);
  }
  uint32_t size(Context&) override { return static_cast<uint32_t>(files.size()); }
  js::Value at(Context&, uint32_t i) override { return i < files.size() ? files[i] : js::Value(); }
  std::vector<js::Value> files;
  std::vector<std::shared_ptr<const dom::File>> from;  // those of an <input>
};

}  // namespace twb::bindings
