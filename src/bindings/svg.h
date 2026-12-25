#pragma once

#include <string>
#include <vector>

#include "bindings/objects.h"
#include "gfx/path.h"

// What scripts see of the attributes of SVG elements. The attributes are what counts:
// the objects here read them again when they are different, and write them.
// https://w3c.github.io/svgwg/svg2-draft/types.html
namespace twb::bindings {

// An attribute, as an IDL file describes it.
struct SvgSpec {
  enum class Kind : uint8_t {
    Boolean, Enumeration, Integer, Number, String,                   // read when asked for
    Length, Angle, Rect, PreserveAspectRatio,                        // one object
    NumberList, LengthList, PointList, TransformList,                // a list of them
  } kind;
  Id id;             // of the object for the attribute
  const char* name;  // among the parts of a node
  const char* attribute;
  const char* initial;
  const char* values;  // of an enumeration, with | between them
  char axis;           // that percentages are along: x, y, or 0 for both
  uint8_t part;        // of an attribute with two numbers: 1 or 2. 0: there is one
};

// SVGNumber, SVGLength, SVGAngle, SVGTransform and SVGPreserveAspectRatio.
class SvgItem final : public Part {
 public:
  using Part::Part;
  void trace(js::Tracer& t) override {
    Part::trace(t);
    t.visit(matrix);
  }
  double number = 0;      // of a transform: its angle
  double x = 0, y = 0;    // that a transform turns around
  uint32_t type = 0;      // of an angle or transform; how to align
  uint32_t fit = 0;       // meetOrSlice
  std::string unit;       // of a length
  std::string text;       // of a length that is calculated
  DOMMatrix* matrix = nullptr;  // of a transform
};

class SvgList final : public Exotic {
 public:
  using Exotic::Exotic;
  void trace(js::Tracer& t) override;
  uint32_t size(Context& c) override;
  js::Value at(Context& c, uint32_t i) override;
  bool setAt(Context& c, uint32_t i, js::Value v) override;
  Wrapper* around() const override { return holder; }

  std::vector<Part*> items;
  Wrapper* holder = nullptr;
  bool isReadOnly = false;
};

// All the SVGAnimated interfaces.
class SvgAnimated final : public Wrapper {
 public:
  SvgAnimated(js::Shape* shape, Id i, NodeWrapper* o, const SvgSpec& s) : Wrapper(shape, i), owner(o), spec(s) {}
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    t.visit(owner);
    t.visit(base.value);
    t.visit(anim.value);
  }
  SvgAnimated* attribute() override { return this; }
  dom::Element& element() const { return static_cast<dom::Element&>(*owner->node); }

  NodeWrapper* const owner;
  const SvgSpec& spec;
  struct Side {
    Wrapper* value = nullptr;  // an SvgList or a Part
    std::string text;          // that it was read from
    bool isThere = false;      // whether there was any
  } base, anim;
};
SvgAnimated* svgAnimated(Context& c, dom::Element& e, const SvgSpec& spec);

class SvgStrings final : public Exotic {
 public:
  SvgStrings(js::Shape* shape, Id i, NodeWrapper* o, const char* a, bool commas) : Exotic(shape, i), owner(o), attribute(a), hasCommas(commas) {}
  void trace(js::Tracer& t) override {
    Exotic::trace(t);
    t.visit(owner);
  }
  std::vector<std::string> read() const;
  void write(const std::vector<std::string>& v) const;
  uint32_t size(Context&) override { return static_cast<uint32_t>(read().size()); }
  js::Value at(Context& c, uint32_t i) override;
  dom::Element& element() const { return static_cast<dom::Element&>(*owner->node); }
  NodeWrapper* const owner;
  const char* const attribute;
  const bool hasCommas;
};

Id svgInterfaceOf(const dom::Element& e);

}  // namespace twb::bindings
