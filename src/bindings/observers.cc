#include "bindings/observers.h"

#include <algorithm>
#include <charconv>
#include <climits>
#include <cmath>

#include "base/strings.h"
#include "bindings/context.h"
#include "bindings/glue.h"
#include "bindings/node_util.h"

namespace twb::bindings {

using namespace js;

namespace {

template <typename T>
void add(std::vector<T*>& all, T* one) {
  if (std::find(all.begin(), all.end(), one) == all.end()) all.push_back(one);
}

Value frozen(VM& vm, std::span<const Value> values) {
  Array* out = vm.array();
  for (const Value v : values) out->push(v);
  setIntegrity(vm, out, true);
  return out;
}

Value readOnly(Context& c, const gfx::Rect& r) {
  return c.make<DOMRect>(Id::DOMRectReadOnly, static_cast<double>(r.x), static_cast<double>(r.y), static_cast<double>(r.w), static_cast<double>(r.h));
}

// ---- Margins ----

// Like the property `margin`, but only percentages and what has a fixed number of pixels.
constexpr std::pair<std::string_view, double> kUnits[] = {{"px", 1}, {"cm", 96 / 2.54}, {"mm", 96 / 25.4}, {"in", 96}, {"pt", 96. / 72}, {"pc", 16}, {"q", 96 / 101.6}};
std::optional<Margins> parseMargins(std::string_view s) {
  std::vector<css::Length> all;
  while (true) {
    while (!s.empty() && dom::isHtmlSpace(s[0])) s.remove_prefix(1);
    if (s.empty()) break;
    size_t end = 0;
    while (end < s.size() && !dom::isHtmlSpace(s[end])) ++end;
    std::string_view word = s.substr(0, end);
    s.remove_prefix(end);
    const bool isPercent = word.ends_with('%');
    std::string_view digits = word.substr(0, word.size() - (isPercent ? 1 : 0));
    double unit = 0;
    for (const auto& [name, pixels] : kUnits) {
      if (word.size() <= name.size() || !equalsIgnoreAsciiCase(word.substr(word.size() - name.size()), name)) continue;
      digits = word.substr(0, word.size() - name.size());
      unit = pixels;
      break;
    }
    if (digits.starts_with('+')) digits.remove_prefix(1);
    double v = 0;
    const auto got = std::from_chars(digits.data(), digits.data() + digits.size(), v, std::chars_format::general);
    if (digits.empty() || got.ec != std::errc() || got.ptr != digits.data() + digits.size() || !std::isfinite(v)) return std::nullopt;
    if ((!isPercent && unit == 0 && v != 0) || all.size() == 4) return std::nullopt;
    css::Length l;
    (isPercent ? l.percent : l.px) = static_cast<float>(std::clamp(isPercent ? v : v * unit, -1e7, 1e7));
    all.push_back(l);
  }
  if (all.empty()) all.resize(1);
  const size_t n = all.size();
  return Margins{all[0], all[n > 1 ? 1 : 0], all[n > 2 ? 2 : 0], all[n > 3 ? 3 : n > 1 ? 1 : 0]};
}

std::string textOf(const Margins& m) {
  std::string out;
  for (const css::Length& l : m) {
    char number[40];
    std::snprintf(number, sizeof number, "%.6g", static_cast<double>(l.percent != 0 ? l.percent : l.px));
    out += (out.empty() ? "" : " ") + std::string(number) + (l.percent != 0 ? "%" : "px");
  }
  return out;
}

// ---- Sizes ----

struct Sizes {
  float width = 0, height = 0;              // of the content
  float borderWidth = 0, borderHeight = 0;  // of the border box
  float left = 0, top = 0;                  // from the padding edge to the content
};

Sizes sizesOf(Context& c, const dom::Element& e) {
  Sizes out;
  if (!e.isConnected()) return out;
  const Metrics m = c.client().metrics(e);
  if (!m.hasBox) return out;
  if (e.ns() == dom::Namespace::Svg && e.parentElement() && e.parentElement()->ns() == dom::Namespace::Svg) {
    const auto g = c.client().svgGeometry(e);
    if (g) out.width = out.borderWidth = g->box.w, out.height = out.borderHeight = g->box.h;
    return out;
  }
  if (!m.isBlock) return out;
  out.borderWidth = m.area.w;
  out.borderHeight = m.area.h;
  // What is known of the root is the size of the viewport.
  const bool isRoot = &e == e.document().documentElement();
  out.width = std::max(0.f, (isRoot ? m.area.w : m.clientWidth) - m.padding.left - m.padding.right);
  out.height = std::max(0.f, (isRoot ? m.area.h : m.clientHeight) - m.padding.top - m.padding.bottom);
  out.left = m.padding.left;
  out.top = m.padding.top;
  return out;
}

std::pair<float, float> chosen(const Sizes& s, ResizeObserver::Which which, float scale) {
  if (which == ResizeObserver::Which::Border) return {s.borderWidth, s.borderHeight};
  if (which == ResizeObserver::Which::Device) return {std::round(s.width * scale), std::round(s.height * scale)};
  return {s.width, s.height};
}

// Counted through shadow roots, so that what is in a shadow tree is deeper than its host.
int depthOf(const dom::Node& n) {
  int out = 0;
  for (const dom::Node* p = &n; p; ++out) {
    const dom::DocumentFragment* const shadow = dom::asShadowRoot(p);
    p = shadow ? shadow->host() : p->parent();
  }
  return out;
}

Value sizeList(Context& c, std::pair<float, float> size) {
  auto* one = c.make<MutationRecord>(Id::ResizeObserverSize, "");
  one->fields = {{"inlineSize", Value::number(static_cast<double>(size.first))}, {"blockSize", Value::number(static_cast<double>(size.second))}};
  const Value v = one;
  return frozen(c.vm(), {&v, 1});
}

}  // namespace

// ---- IntersectionObserver ----

IntersectionObserver* IntersectionObserver_new(Context& c, Value callback, Value options) {
  VM& vm = c.vm();
  Handle<IntersectionObserver> out(vm, c.make<IntersectionObserver>(Id::IntersectionObserver, callback));
  if (!options.isNullish() && !options.isObject()) return typeError(c, "the options are not an object"), nullptr;
  const Value root = member(vm, options, "root");
  if (vm.hasException()) return nullptr;
  if (!root.isNullish()) {
    dom::Node* const n = objectOf<dom::Node>(c, root, Id::Node);
    if (!n || (!dom::asElement(n) && n->type() != dom::NodeType::Document)) return typeError(c, "'root' is neither an element nor a document"), nullptr;
    out->root = c.wrap(*n);
  }
  for (const auto& [name, to] : {std::pair("rootMargin", &out->margin), std::pair("scrollMargin", &out->scrollMargin)}) {
    const Value v = member(vm, options, name);
    if (vm.hasException()) return nullptr;
    if (v.isUndefined()) continue;
    const std::string text = toText(vm, v);
    if (vm.hasException()) return nullptr;
    const auto margins = parseMargins(text);
    if (!margins) return domError(c, "SyntaxError", std::string("'") + name + "' is not made of fixed lengths and percentages"), nullptr;
    *to = *margins;
  }
  const Value threshold = member(vm, options, "threshold");
  if (vm.hasException()) return nullptr;
  const auto take = [&](Value v) {
    const double number = toNumber(vm, v);
    if (vm.hasException()) return false;
    if (!std::isfinite(number)) return typeError(c, "a threshold is not a number"), false;
    out->thresholds.push_back(number);
    return true;
  };
  if (threshold.isObject()) {
    if (!iterate(vm, threshold, take)) return nullptr;
  } else if (!threshold.isUndefined() && !take(threshold)) {
    return nullptr;
  }
  if (vm.hasException()) return nullptr;
  for (const double t : out->thresholds) {
    if (t < 0 || t > 1) return vm.throwRangeError("a threshold is not between 0 and 1"), nullptr;
  }
  std::sort(out->thresholds.begin(), out->thresholds.end());
  if (out->thresholds.empty()) out->thresholds.push_back(0);
  return out.get();
}

dom::Node* IntersectionObserver_root(Context&, IntersectionObserver& self) { return self.root ? self.root->node : nullptr; }
std::string IntersectionObserver_rootMargin(Context&, IntersectionObserver& self) { return textOf(self.margin); }
std::string IntersectionObserver_scrollMargin(Context&, IntersectionObserver& self) { return textOf(self.scrollMargin); }
Value IntersectionObserver_thresholds(Context& c, IntersectionObserver& self) {
  std::vector<Value> values;
  for (const double t : self.thresholds) values.push_back(Value::number(t));
  return frozen(c.vm(), values);
}

void IntersectionObserver_observe(Context& c, IntersectionObserver& self, dom::Element* target) {
  NodeWrapper* const node = c.wrap(*target);
  if (std::any_of(self.targets.begin(), self.targets.end(), [&](const auto& t) { return t.node == node; })) return;
  self.targets.push_back({node});
  add(c.watchers().intersections, &self);
  c.client().scheduleFrame();
}
void IntersectionObserver_unobserve(Context& c, IntersectionObserver& self, dom::Element* target) {
  std::erase_if(self.targets, [&](const auto& t) { return t.node == target->wrapper; });
  if (self.targets.empty()) std::erase(c.watchers().intersections, &self);
}
void IntersectionObserver_disconnect(Context& c, IntersectionObserver& self) {
  self.targets.clear();
  std::erase(c.watchers().intersections, &self);
}
Value IntersectionObserver_takeRecords(Context& c, IntersectionObserver& self) {
  Array* out = c.vm().array();
  for (MutationRecord* r : std::exchange(self.records, {})) out->push(r);
  return out;
}

void Context::watchIntersections() {
  Watchers& w = watchers();
  if (w.intersections.empty()) return;
  const Entry entry(*this);
  bool isAny = false;
  const double time = now();
  for (IntersectionObserver* o : w.intersections) {
    for (IntersectionObserver::Target& t : o->targets) {
      const dom::Element& e = *dom::asElement(t.node->node);
      // It may be in another frame.
      const auto at = std::find_if(world_.live_.begin(), world_.live_.end(), [&](const Context* x) { return &x->document_ == &e.document(); });
      const bool isShown = at != world_.live_.end();
      const auto isMadeBy = [&](const Context* x) {
        return std::any_of(x->documents_.begin(), x->documents_.end(), [&](const auto& d) { return d.get() == &e.document(); });
      };
      // Nothing is said about frames that have gone, but it is about documents that never had one.
      if (isShown ? (*at)->frame_->isClosed() : std::none_of(world_.live_.begin(), world_.live_.end(), isMadeBy)) continue;
      const Overlap seen = isShown && e.isConnected() ? (*at)->client_->overlap(e, o->root ? o->root->node : nullptr, o->margin, o->scrollMargin) : Overlap{.root = gfx::Rect{}};
      const double area = static_cast<double>(seen.target.w) * static_cast<double>(seen.target.h);
      const double part = static_cast<double>(seen.seen.w) * static_cast<double>(seen.seen.h);
      const double ratio = !seen.isIntersecting ? 0 : area > 0 ? std::min(1.0, part / area) : 1;
      const auto above = std::find_if(o->thresholds.begin(), o->thresholds.end(), [&](double v) { return v > ratio; });
      const int reached = seen.isIntersecting ? static_cast<int>(above - o->thresholds.begin()) : 0;
      // Without having reached the first one, it does not count.
      const bool isIntersecting = seen.isIntersecting && reached > 0;
      if (reached == t.threshold && isIntersecting == t.isIntersecting) continue;
      t.threshold = reached;
      t.isIntersecting = isIntersecting;
      auto* r = make<MutationRecord>(Id::IntersectionObserverEntry, "");
      o->records.push_back(r);
      r->fields = {{"time", Value::number(time)}, {"target", Value(t.node)}, {"isIntersecting", Value(isIntersecting)}, {"intersectionRatio", Value::number(ratio)}};
      r->fields.emplace_back("rootBounds", seen.root ? readOnly(*this, *seen.root) : Value::null());
      r->fields.emplace_back("boundingClientRect", readOnly(*this, seen.target));
      r->fields.emplace_back("intersectionRect", readOnly(*this, seen.isIntersecting ? seen.seen : gfx::Rect{}));
      isAny = true;
    }
  }
  if (!isAny || std::exchange(w.isTelling, true)) return;
  post([this] {
    Watchers& all = watchers();
    all.isTelling = false;
    const Entry inside(*this);
    ValueList list(vm_);
    for (IntersectionObserver* o : all.intersections) list.push(o);
    for (const Value v : list) {
      auto* o = static_cast<IntersectionObserver*>(v.asObject());
      if (!o->records.empty()) callback(o->callback, o, {IntersectionObserver_takeRecords(*this, *o), o});
    }
  });
}

// ---- ResizeObserver ----

ResizeObserver* ResizeObserver_new(Context& c, Value callback) { return c.make<ResizeObserver>(Id::ResizeObserver, callback); }

void ResizeObserver_observe(Context& c, ResizeObserver& self, dom::Element* target, Value options) {
  VM& vm = c.vm();
  const Value box = member(vm, options, "box");
  if (vm.hasException()) return;
  const std::string name = box.isUndefined() ? "content-box" : toText(vm, box);
  if (vm.hasException()) return;
  ResizeObserver::Target t{c.wrap(*target)};
  if (name == "border-box") {
    t.which = ResizeObserver::Which::Border;
  } else if (name == "device-pixel-content-box") {
    t.which = ResizeObserver::Which::Device;
  } else if (name != "content-box") {
    return typeError(c, "'box' is not known");
  }
  const auto known = std::find_if(self.targets.begin(), self.targets.end(), [&](const auto& o) { return o.node == t.node; });
  if (known != self.targets.end()) {
    if (known->which == t.which) return;
    self.targets.erase(known);
  }
  self.targets.push_back(t);
  add(c.watchers().sizes, &self);
  c.client().scheduleFrame();
}
void ResizeObserver_unobserve(Context& c, ResizeObserver& self, dom::Element* target) {
  std::erase_if(self.targets, [&](const auto& t) { return t.node == target->wrapper; });
  if (self.targets.empty()) std::erase(c.watchers().sizes, &self);
}
void ResizeObserver_disconnect(Context& c, ResizeObserver& self) {
  self.targets.clear();
  std::erase(c.watchers().sizes, &self);
}

void Context::watchSizes() {
  Watchers& w = watchers();
  if (w.sizes.empty()) return;
  const Entry entry(*this);
  VM& vm = vm_;
  // Handlers may change sizes. Each round only looks at what is deeper in the tree, so this ends.
  int depth = -1;
  while (true) {
    const float scale = client_->viewport().scale;
    int next = INT_MAX;
    bool isLeft = false;
    ValueList observers(vm), lists(vm);
    for (ResizeObserver* o : w.sizes) {
      Array* list = nullptr;
      for (ResizeObserver::Target& t : o->targets) {
        const dom::Element& e = *dom::asElement(t.node->node);
        const Sizes sizes = sizesOf(*this, e);
        const auto [width, height] = chosen(sizes, t.which, scale);
        if (width == t.width && height == t.height) continue;
        const int here = depthOf(e);
        if (here <= depth) {
          isLeft = true;
          continue;
        }
        next = std::min(next, here);
        t.width = width;
        t.height = height;
        auto* r = make<MutationRecord>(Id::ResizeObserverEntry, "");
        if (!list) {
          list = vm.array();
          observers.push(o);
          lists.push(list);
        }
        list->push(r);
        r->fields = {{"target", Value(t.node)}};
        r->fields.emplace_back("contentRect", readOnly(*this, {sizes.left, sizes.top, sizes.width, sizes.height}));
        r->fields.emplace_back("contentBoxSize", sizeList(*this, {sizes.width, sizes.height}));
        r->fields.emplace_back("borderBoxSize", sizeList(*this, {sizes.borderWidth, sizes.borderHeight}));
        r->fields.emplace_back("devicePixelContentBoxSize", sizeList(*this, chosen(sizes, ResizeObserver::Which::Device, scale)));
      }
    }
    if (observers.size() == 0) {
      if (!isLeft) return;
      // The rest comes with the next frame.
      client_->scheduleFrame();
      Event* e = event(Id::ErrorEvent, "error", false, true,
                       {{"message", vm.string(std::string_view("ResizeObserver loop completed with undelivered notifications."))}, {"filename", vm.string(url_.href())}, {"lineno", 0}, {"colno", 0}});
      dispatch(*e, *window_);
      return;
    }
    depth = next;
    for (size_t i = 0; i < observers.size(); ++i) {
      auto* o = static_cast<ResizeObserver*>(observers[i].asObject());
      callback(o->callback, o, {lists[i], o});
    }
  }
}

}  // namespace twb::bindings
