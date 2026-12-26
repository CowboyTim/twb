#pragma once

#include <memory>

#include "bindings/objects.h"
#include "dom/range.h"

namespace twb::bindings {

class AbstractRange : public Wrapper {
 public:
  using Wrapper::Wrapper;
  virtual dom::Position start() const = 0;
  virtual dom::Position end() const = 0;
};

class Range final : public AbstractRange {
 public:
  Range(js::Shape* shape, Id i, std::shared_ptr<dom::LiveRange> r) : AbstractRange(shape, i), range(std::move(r)) { range->wrapper = this; }
  ~Range() override { range->wrapper = nullptr; }
  void trace(js::Tracer& t) override;
  dom::Position start() const override { return range->start(); }
  dom::Position end() const override { return range->end(); }
  const std::shared_ptr<dom::LiveRange> range;
};

class StaticRange final : public AbstractRange {
 public:
  StaticRange(js::Shape* shape, Id i, NodeWrapper* s, uint32_t so, NodeWrapper* e, uint32_t eo)
      : AbstractRange(shape, i), startNode(s), endNode(e), startOffset(so), endOffset(eo) {}
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    t.visit(startNode);
    t.visit(endNode);
  }
  dom::Position start() const override { return {startNode->node, startOffset}; }
  dom::Position end() const override { return {endNode->node, endOffset}; }
  NodeWrapper *const startNode, *const endNode;
  const uint32_t startOffset, endOffset;
};

class SelectionObject final : public Wrapper {
 public:
  SelectionObject(js::Shape* shape, Id i, dom::Document& d) : Wrapper(shape, i), document(d) {}
  void trace(js::Tracer& t) override;
  dom::Selection& selection() const { return document.selection(); }
  dom::Document& document;  // whose wrapper keeps this
};

class CaretPosition final : public Wrapper {
 public:
  CaretPosition(js::Shape* shape, Id i, NodeWrapper* n, uint32_t o) : Wrapper(shape, i), node(n), offset(o) {}
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    t.visit(node);
  }
  NodeWrapper* const node;
  const uint32_t offset;
};

// The one object for this range.
Range* wrap(Context& c, const std::shared_ptr<dom::LiveRange>& range);
StaticRange* staticRange(Context& c, const dom::Position& start, const dom::Position& end);

}  // namespace twb::bindings
