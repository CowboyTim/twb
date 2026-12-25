#pragma once

#include <array>
#include <vector>

#include "bindings/context.h"
#include "bindings/objects.h"

// IntersectionObserver and ResizeObserver, which look at the layout after each change.

namespace twb::bindings {

class IntersectionObserver final : public Wrapper {
 public:
  IntersectionObserver(js::Shape* shape, Id i, js::Value f) : Wrapper(shape, i), callback(f) {}
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    t.visit(callback);
    t.visit(root);
    for (const Target& one : targets) t.visit(one.node);
    for (const MutationRecord* r : records) t.visit(r);
  }
  struct Target {
    NodeWrapper* node;
    int threshold = -1;  // the index of the one that was reached the last time
    bool isIntersecting = false;
  };
  const js::Value callback;
  NodeWrapper* root = nullptr;  // null: what the user can see
  Margins margin = {}, scrollMargin = {};
  std::vector<double> thresholds;
  std::vector<Target> targets;
  std::vector<MutationRecord*> records;
};

class ResizeObserver final : public Wrapper {
 public:
  ResizeObserver(js::Shape* shape, Id i, js::Value f) : Wrapper(shape, i), callback(f) {}
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    t.visit(callback);
    for (const Target& one : targets) t.visit(one.node);
  }
  enum class Which : uint8_t { Content, Border, Device };
  struct Target {
    NodeWrapper* node;
    Which which = Which::Content;
    float width = -1, height = -1;  // the last time
  };
  const js::Value callback;
  std::vector<Target> targets;
};

// Those of one document that have something to look at.
struct Watchers {
  std::vector<IntersectionObserver*> intersections;
  std::vector<ResizeObserver*> sizes;
  bool isTelling = false;

  void trace(js::Tracer& t) {
    t.visitAll(intersections);
    t.visitAll(sizes);
  }
};

}  // namespace twb::bindings
