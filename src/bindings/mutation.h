#pragma once

#include <vector>

#include "bindings/objects.h"

namespace twb::bindings {

// Who observes what, for MutationObserver.
struct Observers {
  struct Registration {
    MutationObserver* observer;
    NodeWrapper* node;
    bool childList = false, attributes = false, characterData = false, subtree = false;
    bool attributeOldValue = false, characterDataOldValue = false, hasFilter = false;
    // In a part that has been removed from what is observed, until the observer is told.
    bool isTransient = false;
    std::vector<std::string> filter;
  };
  std::vector<Registration> registrations;
  std::vector<MutationObserver*> pending;  // have records
  bool isScheduled = false;
  std::vector<NodeWrapper*> slots;  // that show something else now

  void trace(js::Tracer& t) {
    for (const Registration& r : registrations) {
      t.visit(r.observer);
      t.visit(r.node);
    }
    t.visitAll(pending);
    t.visitAll(slots);
  }
  void childrenChanged(Context& c, const dom::Observer::Children& change);
  void attributeChanged(Context& c, dom::Element& e, const dom::Attribute& a, const std::string* oldValue);
  void characterDataChanged(Context& c, dom::Node& n, const std::string& oldValue);
  void slotChanged(Context& c, dom::Element& slot);

 private:
  void schedule(Context& c);
  // Calls `make` for each observer that wants to know.
  template <typename Wants, typename Make>
  void notify(Context& c, dom::Node& target, Wants wants, Make make);
};

}  // namespace twb::bindings
