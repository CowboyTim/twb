#pragma once

#include <deque>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "bindings/wrapper.h"
#include "js/builtins/builtins.h"

namespace twb::bindings {

// What a script has given to customElements.define().
class CustomDefinition final : public Wrapper {
 public:
  CustomDefinition(js::Shape* shape, Id i, Context& c) : Wrapper(shape, i), context(c) {}
  void trace(js::Tracer& t) override;

  Context& context;
  std::string name, localName;  // the same, unless it extends another element
  js::Value constructor;
  js::Value connected, disconnected, adopted, attributeChanged;
  js::Value formAssociated, formReset, formDisabled;  // called if it is a control of a form
  std::unordered_set<std::string> observed;
  bool isFormAssociated = false, disablesInternals = false, disablesShadow = false;
  // The elements that are being made, the innermost last; null once the constructor of
  // HTMLElement has given it out.
  std::vector<NodeWrapper*> constructing;
};

class CustomRegistry final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  void trace(js::Tracer& t) override;

  std::unordered_map<std::string, CustomDefinition*> byName;
  std::unordered_map<const js::Object*, CustomDefinition*> byConstructor;
  std::map<std::string, js::PromiseObject*> waiting;
  bool isDefining = false;
};

// What is to be told to custom elements, once the function that a script has called is
// done. Those of one element are told in order.
class CustomReactions {
 public:
  explicit CustomReactions(Context& c) : c_(c) {}

  // The definition for an element that is not custom yet, or null.
  CustomDefinition* definitionFor(const dom::Element& e) const;
  CustomDefinition* definitionFor(const Atom& name) const;  // that extends none
  bool isEmpty() const { return pending_.empty(); }
  void run();
  // Makes it a custom element now. After an exception, which was reported, it stays
  // what it is.
  void upgrade(dom::Element& e, CustomDefinition& d);
  void upgradeNow(dom::Element& e, CustomDefinition& d);  // from anywhere but the above
  // If there is a definition for it.
  void upgradeSoon(dom::Element& e);
  void upgradeWithin(dom::Node& root);

  void childrenChanged(const dom::Observer::Children& change);
  void attributeChanged(dom::Element& e, const dom::Attribute& a, const std::string* oldValue);
  void adopted(dom::Element& e, dom::Document& from);
  void formReset(dom::Element& e);
  void madeControl(dom::Element& e);  // of a form
  // Controls whose form or state may have changed.
  void checkControls();
  void forget(const dom::Node& n);  // it is freed
  void forgetAll(const dom::Document& d);
  void trace(js::Tracer& t);

 private:
  struct Reaction {
    enum Kind : uint8_t { Upgrade, Connected, Disconnected, Adopted, Attribute, FormAssociated, FormReset, FormDisabled } kind;
    CustomDefinition* definition;  // which its context keeps
    std::string name = {}, ns = {};
    std::optional<std::string> before = {}, after = {};
    dom::Node *from = nullptr, *to = nullptr;
    bool isDisabled = false;
  };
  void add(dom::Element& e, Reaction r);
  void runFor(dom::Element& e);

  Context& c_;
  std::vector<dom::Element*> pending_;
  std::unordered_map<const dom::Element*, std::deque<Reaction>> reactions_;
  std::vector<dom::Element*> controls_;
};

// That of a custom element, or null.
CustomDefinition* definitionOf(const dom::Element& e);
// document.createElement(). `is` is what it extends another element as.
dom::Element* createElement(Context& c, dom::Document& d, std::string_view uri, const Atom& prefix, const Atom& name, const std::optional<std::string>& is);
// The constructors of HTMLElement and all that are derived from it.
js::Value constructElement(js::VM& vm, js::Args& args, Id id);
template <Id kId>
js::Value elementConstructor(js::VM& vm, js::Args& args) { return constructElement(vm, args, kId); }

class ElementInternals final : public Wrapper {
 public:
  ElementInternals(js::Shape* shape, Id i, NodeWrapper* o) : Wrapper(shape, i), owner(o) {}
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    t.visit(owner);
    t.visit(states);
  }
  dom::Element& element() const { return static_cast<dom::Element&>(*owner->node); }
  NodeWrapper* const owner;
  ElementInternals* states = nullptr;  // the CustomStateSet, which is like this
};

}  // namespace twb::bindings
