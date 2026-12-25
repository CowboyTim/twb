#include "bindings/mutation.h"

#include <algorithm>

#include "bindings/glue.h"

namespace twb::bindings {

using namespace js;

template <typename Wants, typename Make>
void Observers::notify(Context& c, dom::Node& target, Wants wants, Make make) {
  if (registrations.empty()) return;
  // Each gets one record, with the old value if any of its registrations asks.
  std::vector<std::pair<MutationObserver*, bool>> interested;
  for (const dom::Node* n = &target; n; n = n->parent()) {
    if (!n->wrapper) continue;
    for (const Registration& r : registrations) {
      if (r.node != n->wrapper || (n != &target && !r.subtree)) continue;
      bool wantsOld = false;
      if (!wants(r, wantsOld)) continue;
      const auto it = std::find_if(interested.begin(), interested.end(), [&](const auto& i) { return i.first == r.observer; });
      if (it == interested.end()) {
        interested.emplace_back(r.observer, wantsOld);
      } else {
        it->second |= wantsOld;
      }
    }
  }
  for (const auto& [observer, wantsOld] : interested) {
    observer->records.push_back(make(wantsOld));
    if (std::find(pending.begin(), pending.end(), observer) == pending.end()) pending.push_back(observer);
  }
  if (!interested.empty()) schedule(c);
}

void Observers::schedule(Context& c) {
  if (std::exchange(isScheduled, true)) return;
  c.vm().enqueue({VM::JobKind::Native, c.realm(), {}, {}, {}, {}, [](VM& vm, Args&) -> Value {
    Context& context = Context::of(vm);
    Observers& self = context.observers();
    self.isScheduled = false;
    std::erase_if(self.registrations, [](const Registration& r) { return r.isTransient; });
    ValueList list(vm);
    for (MutationObserver* o : std::exchange(self.pending, {})) list.push(o);
    ValueList shown(vm);
    for (NodeWrapper* s : std::exchange(self.slots, {})) shown.push(s);
    for (const Value v : list) {
      auto* o = static_cast<MutationObserver*>(v.asObject());
      if (o->records.empty()) continue;
      Array* records = vm.array();
      for (MutationRecord* r : std::exchange(o->records, {})) records->push(r);
      context.callback(o->callback, o, {records, o});
    }
    for (const Value v : shown) {
      dom::Node& slot = *static_cast<NodeWrapper*>(v.asObject())->node;
      Context::of(slot).fire(slot, "slotchange", true);
    }
    return {};
  }});
}

void Observers::slotChanged(Context& c, dom::Element& slot) {
  NodeWrapper* const w = c.wrap(slot);
  if (std::find(slots.begin(), slots.end(), w) == slots.end()) slots.push_back(w);
  schedule(c);
}

void Observers::childrenChanged(Context& c, const dom::Observer::Children& change) {
  notify(c, change.parent, [](const Registration& r, bool&) { return r.childList; }, [&](bool) {
    auto* r = c.make<MutationRecord>(Id::MutationRecord, "childList");
    r->fields = {{"target", toJs(c, &change.parent)},
                 {"addedNodes", makeStaticList(c, change.added)},
                 {"removedNodes", makeStaticList(c, change.removed)},
                 {"previousSibling", toJs(c, change.previous)},
                 {"nextSibling", toJs(c, change.next)}};
    return r;
  });
  if (registrations.empty() || change.removed.empty()) return;
  std::vector<Registration> more;
  for (const dom::Node* n = &change.parent; n; n = n->parent()) {
    if (!n->wrapper) continue;
    for (const Registration& r : registrations) {
      if (r.node != n->wrapper || !r.subtree) continue;
      for (dom::Node* removed : change.removed) {
        more.push_back(r);
        more.back().node = c.wrap(*removed);
        more.back().isTransient = true;
      }
    }
  }
  if (more.empty()) return;
  registrations.insert(registrations.end(), more.begin(), more.end());
  schedule(c);
}

void Observers::attributeChanged(Context& c, dom::Element& e, const dom::Attribute& a, const std::string* oldValue) {
  const std::string name = a.localName().str();
  notify(c, e, [&](const Registration& r, bool& wantsOld) {
    if (!r.attributes || (r.hasFilter && (std::find(r.filter.begin(), r.filter.end(), name) == r.filter.end() || !a.ns().empty()))) return false;
    wantsOld = r.attributeOldValue;
    return true;
  }, [&](bool wantsOld) {
    auto* r = c.make<MutationRecord>(Id::MutationRecord, "attributes");
    r->fields = {{"target", toJs(c, &e)}, {"attributeName", toJs(c, name)}};
    if (!a.ns().empty()) r->fields.emplace_back("attributeNamespace", toJs(c, std::string(a.ns())));
    if (wantsOld && oldValue) r->fields.emplace_back("oldValue", toJs(c, *oldValue));
    return r;
  });
}

void Observers::characterDataChanged(Context& c, dom::Node& n, const std::string& oldValue) {
  notify(c, n, [](const Registration& r, bool& wantsOld) {
    wantsOld = r.characterDataOldValue;
    return r.characterData;
  }, [&](bool wantsOld) {
    auto* r = c.make<MutationRecord>(Id::MutationRecord, "characterData");
    r->fields = {{"target", toJs(c, &n)}};
    if (wantsOld) r->fields.emplace_back("oldValue", toJs(c, oldValue));
    return r;
  });
}

Value field(Context& c, MutationRecord& r, std::string_view name) {
  for (const auto& [n, v] : r.fields) {
    if (n == name) return v;
  }
  if (name != "addedNodes" && name != "removedNodes") return Value::null();
  const Value none = makeStaticList(c, {});
  r.fields.emplace_back(name == "addedNodes" ? "addedNodes" : "removedNodes", none);
  return none;
}
std::string MutationRecord_type(Context&, MutationRecord& self) { return self.type; }

MutationObserver* MutationObserver_new(Context& c, Value callback) { return c.make<MutationObserver>(Id::MutationObserver, callback); }

void MutationObserver_observe(Context& c, MutationObserver& self, dom::Node* target, Value options) {
  VM& vm = c.vm();
  Observers::Registration r{.observer = &self, .node = c.wrap(*target)};
  bool hasAttributes = false, hasCharacterData = false;
  const auto flag = [&](const char* name, bool* isGiven = nullptr) {
    const Value v = member(vm, options, name);
    if (isGiven) *isGiven = !v.isUndefined();
    return toBoolean(v);
  };
  r.childList = flag("childList");
  r.attributes = flag("attributes", &hasAttributes);
  r.characterData = flag("characterData", &hasCharacterData);
  r.subtree = flag("subtree");
  bool hasOld = false, hasDataOld = false;
  r.attributeOldValue = flag("attributeOldValue", &hasOld);
  r.characterDataOldValue = flag("characterDataOldValue", &hasDataOld);
  const Value filter = member(vm, options, "attributeFilter");
  if (vm.hasException()) return;
  if (!filter.isUndefined()) {
    r.hasFilter = true;
    if (!iterate(vm, filter, [&](Value v) {
          r.filter.push_back(toText(vm, v));
          return !vm.hasException();
        })) {
      return;
    }
  }
  if ((hasOld || r.hasFilter) && !hasAttributes) r.attributes = true;
  if (hasDataOld && !hasCharacterData) r.characterData = true;
  if (!r.childList && !r.attributes && !r.characterData) return typeError(c, "nothing to observe");
  if ((r.attributeOldValue || r.hasFilter) && !r.attributes) return typeError(c, "'attributes' is false");
  if (r.characterDataOldValue && !r.characterData) return typeError(c, "'characterData' is false");
  auto& all = c.observers().registrations;
  std::erase_if(all, [&](const auto& o) { return o.observer == r.observer && o.node == r.node; });
  all.push_back(std::move(r));
}

void MutationObserver_disconnect(Context& c, MutationObserver& self) {
  std::erase_if(c.observers().registrations, [&](const auto& r) { return r.observer == &self; });
  self.records.clear();
}

Value MutationObserver_takeRecords(Context& c, MutationObserver& self) {
  Array* out = c.vm().array();
  for (MutationRecord* r : std::exchange(self.records, {})) out->push(r);
  return out;
}

}  // namespace twb::bindings
