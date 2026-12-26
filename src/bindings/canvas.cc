// <canvas>, OffscreenCanvas, and their contexts.
// https://html.spec.whatwg.org/multipage/canvas.html

#include "bindings/canvas.h"

#include <algorithm>
#include <thread>
#include <cmath>

#include "base/strings.h"
#include "bindings/glue.h"
#include "css/serialize.h"
#include "gfx/png.h"

namespace twb::bindings {

using namespace js;
using dom::Element;
using gfx::Affine;
using gfx::Composite;
using gfx::FillRule;

namespace {

bool areFinite(std::initializer_list<double> values) {
  return std::all_of(values.begin(), values.end(), [](double v) { return std::isfinite(v); });
}

constexpr std::string_view kComposites[] = {
    "source-over", "source-in",  "source-out", "source-atop", "destination-over", "destination-in", "destination-out", "destination-atop", "xor",
    "copy",        "lighter",    "clear", "multiply",   "screen",      "overlay",          "darken",         "lighten",         "color-dodge",      "color-burn",
    "hard-light",  "soft-light", "difference", "exclusion",   "hue",              "saturation",     "color",           "luminosity"};

gfx::Path rectPath(double x, double y, double w, double h) {
  gfx::Path p;
  p.addRect(x, y, w, h);
  return p;
}

}  // namespace

// ---- The pixels ----

CanvasBuffer::CanvasBuffer(double w, double h) : width(w), height(h) {}
CanvasBuffer::~CanvasBuffer() { Heap::addExternal(-counted_); }

gfx::Bitmap* CanvasBuffer::writable() {
  if (!isUsable()) return nullptr;
  if (!bitmap) {
    bitmap = std::make_shared<gfx::Bitmap>(static_cast<int>(width), static_cast<int>(height));
    if (isOpaque) std::fill(bitmap->pixels().begin(), bitmap->pixels().end(), gfx::Pixel{0, 0, 0, 255});
    const auto size = static_cast<std::ptrdiff_t>(bitmap->bytes().size());
    Heap::addExternal(size - std::exchange(counted_, size));
  } else if (bitmap.use_count() > 1) {
    bitmap = std::make_shared<gfx::Bitmap>(*bitmap);
  }
  return bitmap.get();
}

void CanvasBuffer::replace(std::shared_ptr<const gfx::Bitmap> by) {
  ++version;
  bitmap = by ? std::make_shared<gfx::Bitmap>(*by) : nullptr;
  if (!bitmap) return;
  width = bitmap->width();
  height = bitmap->height();
  const auto size = static_cast<std::ptrdiff_t>(bitmap->bytes().size());
  Heap::addExternal(size - std::exchange(counted_, size));
}

CanvasPart* canvasPart(Context& c, Element& canvas) {
  return c.part(canvas, "canvas", [&] {
    const auto size = [&](const char* name, int32_t other) { return static_cast<double>(reflectNumber(canvas, name, other, false)); };
    return c.make<CanvasPart>(Id::None, std::make_shared<CanvasBuffer>(size("width", 300), size("height", 150)));
  });
}

// ---- Context, as far as others know about canvases ----

std::shared_ptr<CanvasBuffer> Context::canvasBuffer(const Element& canvas) {
  const auto* w = static_cast<const NodeWrapper*>(canvas.wrapper);
  if (!w) return nullptr;
  for (const auto& [name, o] : w->parts) {
    if (name == std::string_view("canvas")) return static_cast<const CanvasPart*>(o)->buffer;
  }
  return nullptr;
}

void Context::canvasResized(Element& canvas) {
  if (!canvasBuffer(canvas)) return;
  CanvasPart* const part = canvasPart(*this, canvas);
  if (part->isGivenAway) return;
  CanvasBuffer& b = *part->buffer;
  b.replace(nullptr);
  b.width = reflectNumber(canvas, "width", 300, false);
  b.height = reflectNumber(canvas, "height", 150, false);
  b.isClean = true;
  if (part->context && static_cast<Wrapper*>(part->context)->isA(Id::CanvasRenderingContext2D)) static_cast<CanvasContext*>(part->context)->reset();
  client_->canvasChanged();
}

void canvasChanged(Context& c, Object* owner) {
  if (static_cast<Wrapper*>(owner)->isA(Id::HTMLCanvasElement) || static_cast<CanvasObject*>(owner)->shownBy) return c.client().canvasChanged();
  auto* const canvas = static_cast<CanvasObject*>(owner);
  if (!canvas->link || std::exchange(canvas->isShowDue, true)) return;
  c.post([own = std::make_shared<Handle<CanvasObject>>(c.vm(), canvas)] {
    CanvasObject& self = *own->get();
    self.isShowDue = false;
    const auto pixels = self.buffer->pixels();
    // A copy, as the other one may be on another thread.
    self.link->show(pixels ? std::make_shared<const gfx::Bitmap>(*pixels) : nullptr, self.buffer->width, self.buffer->height, self.buffer->isClean);
  });
}

std::shared_ptr<const CanvasLink> linkTo(Context& c, NodeWrapper* canvas) {
  const auto link = std::make_shared<CanvasLink>();
  link->show = [&c, alive = c.alive(), thread = std::this_thread::get_id(), post = c.client().poster(), number = c.linkCanvas(canvas)](
                   std::shared_ptr<const gfx::Bitmap> pixels, double width, double height, bool isClean) {
    const auto show = [&c, alive, number, pixels = std::move(pixels), width, height, isClean] {
      if (!alive.expired()) c.showCanvas(number, pixels, width, height, isClean);
    };
    if (thread == std::this_thread::get_id()) {
      show();
    } else if (post) {
      post(show);
    }
  };
  return link;
}

uint32_t Context::linkCanvas(NodeWrapper* canvas) {
  const auto known = std::find(linkedCanvases_.begin(), linkedCanvases_.end(), canvas);
  const auto number = static_cast<uint32_t>(known - linkedCanvases_.begin());
  if (known == linkedCanvases_.end()) linkedCanvases_.push_back(canvas);
  return number;
}

void Context::showCanvas(uint32_t link, std::shared_ptr<const gfx::Bitmap> pixels, double width, double height, bool isClean) {
  CanvasBuffer& b = *canvasPart(*this, *static_cast<Element*>(linkedCanvases_.at(link)->node))->buffer;
  b.replace(std::move(pixels));
  b.width = width;
  b.height = height;
  b.isClean = isClean;
  client_->canvasChanged();
}

namespace {

// After pixels have changed.
void changed(Context& c, CanvasContext& self, bool mayBeTransparent = false) {
  CanvasBuffer& b = *self.buffer;
  if (b.isOpaque && mayBeTransparent) {
    if (gfx::Bitmap* const to = b.writable()) {
      for (gfx::Pixel& p : to->pixels()) p.a = 255;
    }
  }
  ++b.version;
  canvasChanged(c, self.owner);
}

bool readBool(VM& vm, Value options, const char* name, bool other) {
  const Value v = member(vm, options, name);
  return vm.hasException() || v.isUndefined() ? other : js::toBoolean(v);
}

// Reads what getContext() was given.
bool applyOptions(Context& c, CanvasContext& context, Value options) {
  VM& vm = c.vm();
  if (!options.isObject()) return true;
  context.hasAlpha = readBool(vm, options, "alpha", true);
  if (vm.hasException()) return false;
  const Value space = member(vm, options, "colorSpace");
  if (vm.hasException()) return false;
  if (!space.isUndefined()) {
    context.colorSpace = toText(vm, space);
    if (vm.hasException()) return false;
    if (context.colorSpace != "srgb" && context.colorSpace != "display-p3" && context.colorSpace != "srgb-linear" && context.colorSpace != "display-p3-linear") {
      return vm.throwTypeError("there is no such color space"), false;
    }
  }
  context.isDesynchronized = readBool(vm, options, "desynchronized", false);
  if (vm.hasException()) return false;
  context.isReadOften = readBool(vm, options, "willReadFrequently", false);
  context.buffer->isOpaque = !context.hasAlpha;
  return !vm.hasException();
}

// The context for a canvas that has none yet. Null if there is none of that kind.
Object* makeContext(Context& c, Object* owner, const std::shared_ptr<CanvasBuffer>& buffer, const std::string& kind, Value options, bool isElement) {
  if (kind == "2d") {
    auto* context = c.make<CanvasContext>(isElement ? Id::CanvasRenderingContext2D : Id::OffscreenCanvasRenderingContext2D, owner, buffer);
    return applyOptions(c, *context, options) ? context : nullptr;
  }
  if (kind == "bitmaprenderer") return c.make<BitmapContext>(Id::ImageBitmapRenderingContext, owner, buffer);
  return nullptr;
}
bool isOfKind(const Object* context, const std::string& kind) {
  const bool isBitmap = static_cast<const Wrapper*>(context)->isA(Id::ImageBitmapRenderingContext);
  return isBitmap ? kind == "bitmaprenderer" : kind == "2d";
}

std::string pngOf(const CanvasBuffer& b, const gfx::Bitmap& bitmap) {
  static_cast<void>(b);
  std::vector<uint8_t> rgba;
  rgba.reserve(bitmap.bytes().size());
  for (const gfx::Pixel& p : bitmap.pixels()) {
    const gfx::Color color = gfx::straight(p);
    rgba.insert(rgba.end(), {color.r, color.g, color.b, color.a});
  }
  const auto file = gfx::encodePng(static_cast<uint32_t>(bitmap.width()), static_cast<uint32_t>(bitmap.height()), rgba);
  return std::string(file.begin(), file.end());
}

}  // namespace

// ---- HTMLCanvasElement ----

Value HTMLCanvasElement_getContext(Context& c, Element& self, const std::string& id, Value options) {
  CanvasPart* const part = canvasPart(c, self);
  if (part->isGivenAway) return domError(c, "InvalidStateError", "the canvas has given its control away"), Value();
  if (part->context) return isOfKind(part->context, id) ? Value(part->context) : Value::null();
  Object* const context = makeContext(c, c.wrap(self), part->buffer, id, options, true);
  if (c.vm().hasException()) return {};
  part->context = context;
  return context ? Value(context) : Value::null();
}
uint32_t HTMLCanvasElement_width(Context&, Element& self) { return static_cast<uint32_t>(reflectNumber(self, "width", 300, false)); }
uint32_t HTMLCanvasElement_height(Context&, Element& self) { return static_cast<uint32_t>(reflectNumber(self, "height", 150, false)); }
namespace {
void setCanvasSize(Context& c, Element& e, const char* name, uint32_t value, uint32_t other) {
  if (canvasPart(c, e)->isGivenAway) return domError(c, "InvalidStateError", "the canvas has given its control away");
  e.setAttribute(Atom(name), std::to_string(value > 0x7fffffff ? other : value));
}
}  // namespace
void HTMLCanvasElement_set_width(Context& c, Element& self, uint32_t value) { setCanvasSize(c, self, "width", value, 300); }
void HTMLCanvasElement_set_height(Context& c, Element& self, uint32_t value) { setCanvasSize(c, self, "height", value, 150); }

std::string HTMLCanvasElement_toDataURL(Context& c, Element& self, Value, Value) {
  CanvasBuffer& b = *canvasPart(c, self)->buffer;
  if (!b.isClean) return domError(c, "SecurityError", "the canvas shows something of another origin"), "";
  const auto pixels = b.pixels();
  return pixels ? "data:image/png;base64," + encodeBase64(pngOf(b, *pixels)) : "data:,";
}
void HTMLCanvasElement_toBlob(Context& c, Element& self, Value callback, Value, Value) {
  CanvasBuffer& b = *canvasPart(c, self)->buffer;
  if (!b.isClean) return domError(c, "SecurityError", "the canvas shows something of another origin");
  // Encoded as it is now.
  const auto pixels = b.pixels();
  auto file = pixels ? std::make_shared<std::string>(pngOf(b, *pixels)) : nullptr;
  auto f = std::make_shared<Handle<Object>>(c.vm(), callback.asObject());
  c.post([&c, file, f] { c.callback(f->get(), {}, {file ? Value(c.make<Blob>(Id::Blob, *file, "image/png")) : Value::null()}); });
}
CanvasObject* HTMLCanvasElement_transferControlToOffscreen(Context& c, Element& self) {
  CanvasPart* const part = canvasPart(c, self);
  if (part->context || part->isGivenAway) return domError(c, "InvalidStateError", "the canvas is in use already"), nullptr;
  part->isGivenAway = true;
  auto* out = c.make<CanvasObject>(Id::OffscreenCanvas, part->buffer);
  out->shownBy = c.wrap(self);
  return out;
}

// ---- OffscreenCanvas ----

namespace {
// Of type unsigned long long, with [EnforceRange].
bool readSize(VM& vm, Value v, double& out) {
  const double d = toDouble(vm, v);
  if (vm.hasException()) return false;
  if (!std::isfinite(d) || std::trunc(d) < 0 || std::trunc(d) > 9007199254740991) return vm.throwTypeError("this is not a size"), false;
  out = std::trunc(d) + 0.0;
  return true;
}
void resize(Context& c, CanvasObject& self, Value value, bool isWidth) {
  double size = 0;
  if (!readSize(c.vm(), value, size)) return;
  CanvasBuffer& b = *self.buffer;
  b.replace(nullptr);
  (isWidth ? b.width : b.height) = size;
  b.isClean = true;
  if (self.context && !static_cast<Wrapper*>(self.context)->isA(Id::ImageBitmapRenderingContext)) static_cast<CanvasContext*>(self.context)->reset();
  canvasChanged(c, &self);
}
}  // namespace
CanvasObject* OffscreenCanvas_new(Context& c, Value width, Value height) {
  double w = 0, h = 0;
  if (!readSize(c.vm(), width, w) || !readSize(c.vm(), height, h)) return nullptr;
  return c.make<CanvasObject>(Id::OffscreenCanvas, std::make_shared<CanvasBuffer>(w, h));
}
Value OffscreenCanvas_width(Context&, CanvasObject& self) { return Value::number(self.buffer->width); }
Value OffscreenCanvas_height(Context&, CanvasObject& self) { return Value::number(self.buffer->height); }
void OffscreenCanvas_set_width(Context& c, CanvasObject& self, Value value) { resize(c, self, value, true); }
void OffscreenCanvas_set_height(Context& c, CanvasObject& self, Value value) { resize(c, self, value, false); }
Value OffscreenCanvas_getContext(Context& c, CanvasObject& self, const std::string& id, Value options) {
  if (id != "2d" && id != "bitmaprenderer" && id != "webgl" && id != "webgl2" && id != "webgpu") return c.vm().throwTypeError("there is no such context"), Value();
  if (self.isGone) return c.throwDom("InvalidStateError", "this canvas has been handed over");
  if (self.context) return isOfKind(self.context, id) ? Value(self.context) : Value::null();
  self.context = makeContext(c, &self, self.buffer, id, options, false);
  return self.context ? Value(self.context) : Value::null();
}
ImageBitmap* OffscreenCanvas_transferToImageBitmap(Context& c, CanvasObject& self) {
  if (!self.context) return domError(c, "InvalidStateError", "the canvas has no context"), nullptr;
  const auto pixels = self.buffer->pixels();
  if (!pixels) return domError(c, "InvalidStateError", "the canvas is empty"), nullptr;
  auto* out = c.make<ImageBitmap>(Id::ImageBitmap, pixels, self.buffer->isClean);
  self.buffer->replace(nullptr);
  canvasChanged(c, &self);
  return out;
}
Value OffscreenCanvas_convertToBlob(Context& c, CanvasObject& self, Value) {
  VM& vm = c.vm();
  CanvasBuffer& b = *self.buffer;
  PromiseObject* p = newPromise(vm);
  if (!b.isClean) {
    rejectPromise(vm, p, c.domException("SecurityError", "the canvas shows something of another origin"));
  } else if (const auto pixels = b.pixels()) {
    resolvePromise(vm, p, c.make<Blob>(Id::Blob, pngOf(b, *pixels), "image/png"));
  } else {
    rejectPromise(vm, p, c.domException("IndexSizeError", "the canvas is empty"));
  }
  return p;
}

// ---- ImageBitmapRenderingContext ----

Value ImageBitmapRenderingContext_canvas(Context&, BitmapContext& self) { return self.owner; }
void ImageBitmapRenderingContext_transferFromImageBitmap(Context& c, BitmapContext& self, ImageBitmap* bitmap) {
  if (bitmap && !bitmap->bitmap) return domError(c, "InvalidStateError", "the bitmap is closed");
  self.buffer->replace(bitmap ? std::exchange(bitmap->bitmap, nullptr) : nullptr);
  self.buffer->isClean = !bitmap || bitmap->isClean;
  canvasChanged(c, self.owner);
}

// ---- The 2D context ----

CanvasContext::CanvasContext(Shape* shape, Id i, Object* o, std::shared_ptr<CanvasBuffer> b) : PathHolder(shape, i), owner(o), buffer(std::move(b)) { reset(); }

void CanvasContext::reset() {
  path.clear();
  states.assign(1, {});
  states[0].line.miterLimit = 10;
  states[0].font.fontFamilies = {"sans-serif"};
  states[0].font.fontSize = 10;
}
void CanvasContext::trace(Tracer& t) {
  PathHolder::trace(t);
  t.visit(owner);
  for (const CanvasState& s : states) {
    for (const CanvasState::Style* style : {&s.fill, &s.stroke}) {
      t.visit(style->gradient);
      t.visit(style->pattern);
    }
  }
}
Element* CanvasContext::element() const {
  const auto* w = static_cast<const Wrapper*>(owner);
  if (!w->isA(Id::HTMLCanvasElement)) w = static_cast<const CanvasObject*>(owner)->shownBy;
  return w ? static_cast<Element*>(static_cast<const NodeWrapper*>(w)->node) : nullptr;
}

Element* CanvasRenderingContext2D_canvas(Context&, CanvasContext& self) { return self.element(); }
CanvasObject* OffscreenCanvasRenderingContext2D_canvas(Context&, CanvasContext& self) { return static_cast<CanvasObject*>(self.owner); }
Value CanvasRenderingContext2D_getContextAttributes(Context& c, CanvasContext& self) {
  Object* o = c.vm().object();
  put(c, o, "alpha", self.hasAlpha);
  put(c, o, "colorSpace", c.vm().string(self.colorSpace));
  put(c, o, "colorType", c.vm().string(std::string_view("unorm8")));
  put(c, o, "desynchronized", self.isDesynchronized);
  put(c, o, "willReadFrequently", self.isReadOften);
  return o;
}

void Canvas2D_save(Context&, CanvasContext& self) { self.states.push_back(CanvasState(self.states.back())); }
void Canvas2D_restore(Context&, CanvasContext& self) {
  if (self.states.size() > 1) self.states.pop_back();
}
void Canvas2D_reset(Context& c, CanvasContext& self) {
  self.reset();
  const double w = self.buffer->width, h = self.buffer->height;
  self.buffer->replace(nullptr);
  self.buffer->width = w;
  self.buffer->height = h;
  self.buffer->isClean = true;
  canvasChanged(c, self.owner);
}
bool Canvas2D_isContextLost(Context&, CanvasContext&) { return false; }

// ---- Transforms ----

void Canvas2D_scale(Context&, CanvasContext& self, double x, double y) {
  if (areFinite({x, y})) self.state().transform = self.state().transform * Affine::scaling(x, y);
}
void Canvas2D_rotate(Context&, CanvasContext& self, double angle) {
  if (areFinite({angle})) self.state().transform = self.state().transform * Affine::rotation(angle);
}
void Canvas2D_translate(Context&, CanvasContext& self, double x, double y) {
  if (areFinite({x, y})) self.state().transform = self.state().transform * Affine::translation(x, y);
}
void Canvas2D_transform(Context&, CanvasContext& self, double a, double b, double cc, double d, double e, double f) {
  if (areFinite({a, b, cc, d, e, f})) self.state().transform = self.state().transform * Affine{a, b, cc, d, e, f};
}
void Canvas2D_resetTransform(Context&, CanvasContext& self) { self.state().transform = {}; }
void Canvas2D_setTransform(Context& c, CanvasContext& self, std::span<const Value> values) {
  VM& vm = c.vm();
  if (values.size() >= 6) {
    double n[6];
    for (size_t i = 0; i < 6; ++i) {
      n[i] = toDouble(vm, values[i]);
      if (vm.hasException()) return;
    }
    if (areFinite({n[0], n[1], n[2], n[3], n[4], n[5]})) self.state().transform = {n[0], n[1], n[2], n[3], n[4], n[5]};
    return;
  }
  if (values.size() > 1) return typeError(c, "setTransform() takes a matrix or 6 numbers");
  const auto m = flatMatrixFrom(c, values.empty() ? Value() : values[0]);
  if (!m) return;
  const Affine t{m->m[0], m->m[1], m->m[4], m->m[5], m->m[12], m->m[13]};
  if (t.isFinite()) self.state().transform = t;
}
DOMMatrix* Canvas2D_getTransform(Context& c, CanvasContext& self) {
  const Affine& t = self.state().transform;
  return c.make<DOMMatrix>(Id::DOMMatrix, css::Matrix::flat(t.a, t.b, t.c, t.d, t.e, t.f), true);
}

// ---- Styles ----

std::string toCanvasText(gfx::Color color) {
  if (color.a != 255) return css::serialize(color);
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string out = "#";
  for (const uint8_t v : {color.r, color.g, color.b}) {
    out += kDigits[v >> 4];
    out += kDigits[v & 15];
  }
  return out;
}

std::optional<gfx::Color> canvasColor(Context& c, const Element* canvas, const std::string& text) {
  const css::TokenList tokens = css::tokenize(text);
  css::Reader r(tokens.tokens);
  css::ParseContext context;
  css::Value v;
  if (!css::parseColor(r, context, v) || !r.done()) return std::nullopt;
  if (v.kind == css::Value::Kind::Color) return v.color;
  // currentcolor
  std::optional<css::ComputedStyle> style;
  if (canvas && canvas->isConnected()) style = c.client().style(*canvas, std::nullopt);
  return style ? style->color : gfx::Color();
}

namespace {
Value styleValue(Context& c, const CanvasState::Style& s) {
  if (s.gradient) return s.gradient;
  if (s.pattern) return s.pattern;
  return c.vm().string(toCanvasText(s.color));
}
void setStyle(Context& c, CanvasContext& self, bool isStroke, Value v) {
  CanvasState::Style next;
  next.gradient = objectOf<GradientObject>(c, v, Id::CanvasGradient);
  next.pattern = objectOf<PatternObject>(c, v, Id::CanvasPattern);
  if (!next.gradient && !next.pattern) {
    const std::string text = toText(c.vm(), v);
    if (c.vm().hasException()) return;
    const auto color = canvasColor(c, self.element(), text);
    if (!color) return;
    next.color = *color;
  }
  CanvasState& s = self.state();
  (isStroke ? s.stroke : s.fill) = next;
}
}  // namespace
Value Canvas2D_fillStyle(Context& c, CanvasContext& self) { return styleValue(c, self.state().fill); }
Value Canvas2D_strokeStyle(Context& c, CanvasContext& self) { return styleValue(c, self.state().stroke); }
void Canvas2D_set_fillStyle(Context& c, CanvasContext& self, Value value) { setStyle(c, self, false, value); }
void Canvas2D_set_strokeStyle(Context& c, CanvasContext& self, Value value) { setStyle(c, self, true, value); }

double Canvas2D_globalAlpha(Context&, CanvasContext& self) { return self.state().alpha; }
void Canvas2D_set_globalAlpha(Context&, CanvasContext& self, double value) {
  if (value >= 0 && value <= 1) self.state().alpha = value;
}
std::string Canvas2D_globalCompositeOperation(Context&, CanvasContext& self) { return std::string(kComposites[static_cast<size_t>(self.state().composite)]); }
void Canvas2D_set_globalCompositeOperation(Context&, CanvasContext& self, const std::string& value) {
  const auto it = std::find(std::begin(kComposites), std::end(kComposites), value);
  if (it != std::end(kComposites)) self.state().composite = static_cast<Composite>(it - std::begin(kComposites));
}
bool Canvas2D_imageSmoothingEnabled(Context&, CanvasContext& self) { return self.state().isSmooth; }
void Canvas2D_set_imageSmoothingEnabled(Context&, CanvasContext& self, bool value) { self.state().isSmooth = value; }

double Canvas2D_shadowOffsetX(Context&, CanvasContext& self) { return self.state().shadow.dx; }
double Canvas2D_shadowOffsetY(Context&, CanvasContext& self) { return self.state().shadow.dy; }
double Canvas2D_shadowBlur(Context&, CanvasContext& self) { return self.state().shadowBlur; }
std::string Canvas2D_shadowColor(Context&, CanvasContext& self) { return toCanvasText(self.state().shadow.color); }
void Canvas2D_set_shadowOffsetX(Context&, CanvasContext& self, double value) {
  if (std::isfinite(value)) self.state().shadow.dx = value;
}
void Canvas2D_set_shadowOffsetY(Context&, CanvasContext& self, double value) {
  if (std::isfinite(value)) self.state().shadow.dy = value;
}
void Canvas2D_set_shadowBlur(Context&, CanvasContext& self, double value) {
  if (!std::isfinite(value) || value < 0) return;
  self.state().shadowBlur = value;
  self.state().shadow.sigma = value / 2;
}
void Canvas2D_set_shadowColor(Context& c, CanvasContext& self, const std::string& value) {
  if (const auto color = canvasColor(c, self.element(), value)) self.state().shadow.color = *color;
}
std::string Canvas2D_filter(Context&, CanvasContext& self) { return self.state().filter; }
void Canvas2D_set_filter(Context& c, CanvasContext& self, const std::string& value) {
  CanvasState& s = self.state();
  auto filters = c.client().filtersFrom(value, s.font);
  if (!filters) return;
  s.filters = std::move(*filters);
  s.filter = value;
}

double Canvas2D_lineWidth(Context&, CanvasContext& self) { return self.state().line.width; }
void Canvas2D_set_lineWidth(Context&, CanvasContext& self, double value) {
  if (std::isfinite(value) && value > 0) self.state().line.width = value;
}
double Canvas2D_miterLimit(Context&, CanvasContext& self) { return self.state().line.miterLimit; }
void Canvas2D_set_miterLimit(Context&, CanvasContext& self, double value) {
  if (std::isfinite(value) && value > 0) self.state().line.miterLimit = value;
}
double Canvas2D_lineDashOffset(Context&, CanvasContext& self) { return self.state().line.dashOffset; }
void Canvas2D_set_lineDashOffset(Context&, CanvasContext& self, double value) {
  if (std::isfinite(value)) self.state().line.dashOffset = value;
}
namespace {
constexpr std::string_view kCaps[] = {"butt", "round", "square"}, kJoins[] = {"miter", "round", "bevel"};
}  // namespace
std::string Canvas2D_lineCap(Context&, CanvasContext& self) { return std::string(kCaps[static_cast<size_t>(self.state().line.cap)]); }
void Canvas2D_set_lineCap(Context&, CanvasContext& self, const std::string& value) {
  const auto it = std::find(std::begin(kCaps), std::end(kCaps), value);
  if (it != std::end(kCaps)) self.state().line.cap = static_cast<gfx::StrokeStyle::Cap>(it - std::begin(kCaps));
}
std::string Canvas2D_lineJoin(Context&, CanvasContext& self) { return std::string(kJoins[static_cast<size_t>(self.state().line.join)]); }
void Canvas2D_set_lineJoin(Context&, CanvasContext& self, const std::string& value) {
  const auto it = std::find(std::begin(kJoins), std::end(kJoins), value);
  if (it != std::end(kJoins)) self.state().line.join = static_cast<gfx::StrokeStyle::Join>(it - std::begin(kJoins));
}
void Canvas2D_setLineDash(Context& c, CanvasContext& self, Value segments) {
  VM& vm = c.vm();
  if (!segments.isObject()) return typeError(c, "the dashes must be in a list");
  std::vector<double> dashes;
  bool isGood = true;
  iterate(vm, segments, [&](Value v) {
    dashes.push_back(toDouble(vm, v));
    isGood = isGood && std::isfinite(dashes.back()) && dashes.back() >= 0;
    return !vm.hasException();
  });
  if (vm.hasException() || !isGood) return;
  if (dashes.size() % 2 != 0) {
    const std::vector<double> once = dashes;
    dashes.insert(dashes.end(), once.begin(), once.end());
  }
  self.state().line.dashes = std::move(dashes);
}
Value Canvas2D_getLineDash(Context& c, CanvasContext& self) {
  Array* out = c.vm().array();
  for (const double d : self.state().line.dashes) out->push(Value::number(d));
  return out;
}

// ---- Gradients and patterns ----

namespace {
GradientObject* gradient(Context& c, gfx::Paint::Kind kind, double x0, double y0, double r0, double x1, double y1, double r1, double angle = 0) {
  gfx::Paint p;
  p.kind = kind;
  p.x0 = x0;
  p.y0 = y0;
  p.r0 = r0;
  p.x1 = x1;
  p.y1 = y1;
  p.r1 = r1;
  p.angle = angle;
  return c.make<GradientObject>(Id::CanvasGradient, std::move(p));
}
}  // namespace
GradientObject* Canvas2D_createLinearGradient(Context& c, CanvasContext&, double x0, double y0, double x1, double y1) {
  return gradient(c, gfx::Paint::Kind::Linear, x0, y0, 0, x1, y1, 0);
}
GradientObject* Canvas2D_createRadialGradient(Context& c, CanvasContext&, double x0, double y0, double r0, double x1, double y1, double r1) {
  if (r0 < 0 || r1 < 0) return domError(c, "IndexSizeError", "a radius is negative"), nullptr;
  return gradient(c, gfx::Paint::Kind::Radial, x0, y0, r0, x1, y1, r1);
}
GradientObject* Canvas2D_createConicGradient(Context& c, CanvasContext&, double startAngle, double x, double y) {
  return gradient(c, gfx::Paint::Kind::Conic, x, y, 0, x, y, 0, startAngle);
}
void CanvasGradient_addColorStop(Context& c, GradientObject& self, double offset, const std::string& color) {
  if (offset < 0 || offset > 1) return domError(c, "IndexSizeError", "the offset must be from 0 to 1");
  const auto parsed = canvasColor(c, nullptr, color);
  if (!parsed) return domError(c, "SyntaxError", "this is no color");
  auto& stops = self.paint.stops;
  const auto at = std::upper_bound(stops.begin(), stops.end(), offset, [](double v, const gfx::Paint::Stop& s) { return v < s.at; });
  stops.insert(at, {offset, *parsed});
}

PatternObject* Canvas2D_createPattern(Context& c, CanvasContext&, Value image, const std::string& repetition) {
  const Picture picture = pictureFrom(c, image);
  if (picture.state == Picture::State::Threw) return nullptr;
  static constexpr std::string_view kRepetitions[] = {"repeat", "repeat-x", "repeat-y", "no-repeat"};
  const std::string how = repetition.empty() ? "repeat" : repetition;
  if (std::find(std::begin(kRepetitions), std::end(kRepetitions), how) == std::end(kRepetitions)) {
    return domError(c, "SyntaxError", "there is no such repetition"), nullptr;
  }
  if (picture.state == Picture::State::NotYet) return nullptr;
  gfx::Paint p;
  p.kind = gfx::Paint::Kind::Image;
  p.image = picture.bitmap;
  p.repeatsX = how == "repeat" || how == "repeat-x";
  p.repeatsY = how == "repeat" || how == "repeat-y";
  return c.make<PatternObject>(Id::CanvasPattern, std::move(p), picture.isClean);
}
void CanvasPattern_setTransform(Context& c, PatternObject& self, Value matrix) {
  const auto m = flatMatrixFrom(c, matrix);
  if (m) self.paint.transform = {m->m[0], m->m[1], m->m[4], m->m[5], m->m[12], m->m[13]};
}

// ---- Drawing ----

namespace {

// Draws onto the canvas as the state says.
void draw(gfx::Bitmap& to, const CanvasState& s, const std::vector<gfx::Contour>& contours, FillRule rule, gfx::Paint paint) {
  const gfx::DrawOptions options{.how = s.composite, .clip = s.clip.get(), .shadow = s.shadow};
  if (s.filters.empty()) {
    paint.opacity = static_cast<float>(s.alpha);
    return gfx::fill(to, contours, rule, paint, options);
  }
  // First by itself, with room for what the filters spread.
  double reach = 2;
  for (const gfx::Filter& f : s.filters) reach += static_cast<double>(3 * f.sigma + std::abs(f.dx) + std::abs(f.dy));
  const int room = static_cast<int>(std::min(reach, 500.0));
  const auto grown = [&](const gfx::IntRect& r) { return gfx::IntRect{r.x - room, r.y - room, r.w + 2 * room, r.h + 2 * room}; };
  const auto bounds = gfx::boundsOf(contours);
  gfx::IntRect area = bounds ? grown(gfx::IntRect::around(*bounds)).intersected(grown(to.area())) : gfx::IntRect();
  if (area.empty()) area = {0, 0, 1, 1};
  const Affine move = Affine::translation(-area.x, -area.y);
  gfx::Bitmap layer(area.w, area.h);
  paint.transform = move * paint.transform;
  gfx::fill(layer, gfx::transformed(contours, move), rule, paint);
  gfx::apply(layer, s.filters);
  gfx::drawBitmap(to, layer, area.x, area.y, static_cast<float>(s.alpha), options);
}

}  // namespace

void paintShape(Context& c, CanvasContext& self, const std::vector<gfx::Contour>& contours, FillRule rule, const CanvasState::Style& style) {
  gfx::Bitmap* const to = self.buffer->writable();
  if (!to) return;
  const CanvasState& s = self.state();
  gfx::Paint paint = style.gradient ? style.gradient->paint : style.pattern ? style.pattern->paint : gfx::Paint::solid(style.color);
  paint.transform = s.transform * paint.transform;
  paint.isSmooth = s.isSmooth;
  if (style.pattern && !style.pattern->isClean) self.buffer->isClean = false;
  draw(*to, s, contours, rule, std::move(paint));
  changed(c, self, s.composite != Composite::SourceOver);
}

std::vector<gfx::Contour> strokeOf(const CanvasState& s, const gfx::Path& path) {
  if (!s.transform.inverse()) return {};
  const double scale = std::max(std::hypot(s.transform.a, s.transform.b), std::hypot(s.transform.c, s.transform.d));
  return gfx::transformed(gfx::stroke(path, s.line, kCanvasTolerance / std::max(scale, 1e-9)), s.transform);
}

namespace {

void fillPath(Context& c, CanvasContext& self, const gfx::Path& onCanvas, FillRule rule) {
  paintShape(c, self, onCanvas.flatten(kCanvasTolerance), rule, self.state().fill);
}
// The current path is on the canvas already, but the line along it is not.
std::vector<gfx::Contour> strokeOfCurrent(const CanvasContext& self) {
  const CanvasState& s = self.states.back();
  const auto back = s.transform.inverse();
  return back ? strokeOf(s, self.path.transformed(*back)) : std::vector<gfx::Contour>();
}

// What (path?, rule?) means. Returns false if it has thrown.
struct PathChoice {
  const Path2D* path = nullptr;
  FillRule rule = FillRule::NonZero;
};
bool choose(Context& c, Value first, Value second, PathChoice& out) {
  out.path = objectOf<Path2D>(c, first, Id::Path2D);
  const Value rule = out.path ? second : first;
  if (!out.path && !second.isUndefined()) return typeError(c, "this is no Path2D"), false;
  if (rule.isUndefined()) return true;
  const std::string text = toText(c.vm(), rule);
  if (c.vm().hasException()) return false;
  if (text == "evenodd") {
    out.rule = FillRule::EvenOdd;
  } else if (text != "nonzero") {
    return typeError(c, "there is no such fill rule"), false;
  }
  return true;
}

}  // namespace

void Canvas2D_beginPath(Context&, CanvasContext& self) { self.path.clear(); }
void Canvas2D_fill(Context& c, CanvasContext& self, Value path, Value fillRule) {
  PathChoice p;
  if (choose(c, path, fillRule, p)) fillPath(c, self, p.path ? p.path->path.transformed(self.state().transform) : self.path, p.rule);
}
void Canvas2D_stroke(Context& c, CanvasContext& self, Value path) {
  const auto* p = objectOf<Path2D>(c, path, Id::Path2D);
  if (!p && !path.isUndefined()) return typeError(c, "this is no Path2D");
  paintShape(c, self, p ? strokeOf(self.state(), p->path) : strokeOfCurrent(self), FillRule::NonZero, self.state().stroke);
}
void Canvas2D_clip(Context& c, CanvasContext& self, Value path, Value fillRule) {
  PathChoice p;
  if (!choose(c, path, fillRule, p) || !self.buffer->isUsable()) return;
  CanvasState& s = self.state();
  const gfx::Path shape = p.path ? p.path->path.transformed(s.transform) : self.path;
  const gfx::IntRect all{0, 0, static_cast<int>(self.buffer->width), static_cast<int>(self.buffer->height)};
  gfx::Mask mask = gfx::maskOf(shape.flatten(kCanvasTolerance), p.rule, s.clip ? s.clip->area : all);
  s.clip = std::make_shared<const gfx::Mask>(s.clip ? gfx::intersected(*s.clip, mask) : std::move(mask));
}

bool Canvas2D_isPointInPath(Context& c, CanvasContext& self, Value a, Value b, Value d, Value e) {
  VM& vm = c.vm();
  const auto* path = objectOf<Path2D>(c, a, Id::Path2D);
  if (!path && a.isObject() && !d.isUndefined() && !d.isString()) return typeError(c, "this is no Path2D"), false;
  const double x = toDouble(vm, path ? b : a);
  if (vm.hasException()) return false;
  const double y = toDouble(vm, path ? d : b);
  if (vm.hasException()) return false;
  PathChoice p;
  if (!choose(c, path ? e : d, {}, p) || !areFinite({x, y}) || self.state().transform.determinant() == 0) return false;
  const gfx::Path shape = path ? path->path.transformed(self.state().transform) : self.path;
  return gfx::contains(shape.flatten(kCanvasTolerance), p.rule, {x, y});
}
bool Canvas2D_isPointInStroke(Context& c, CanvasContext& self, Value a, Value b, Value d) {
  VM& vm = c.vm();
  const auto* path = objectOf<Path2D>(c, a, Id::Path2D);
  if (!path && a.isObject() && !d.isUndefined()) return typeError(c, "this is no Path2D"), false;
  const double x = toDouble(vm, path ? b : a);
  if (vm.hasException()) return false;
  const double y = toDouble(vm, path ? d : b);
  if (vm.hasException() || !areFinite({x, y})) return false;
  return gfx::contains(path ? strokeOf(self.state(), path->path) : strokeOfCurrent(self), FillRule::NonZero, {x, y});
}

void Canvas2D_clearRect(Context& c, CanvasContext& self, double x, double y, double w, double h) {
  gfx::Bitmap* const to = self.buffer->writable();
  if (!areFinite({x, y, w, h}) || !to) return;
  gfx::clear(*to, rectPath(x, y, w, h).transformed(self.state().transform).flatten(1), self.state().clip.get());
  changed(c, self, true);
}
void Canvas2D_fillRect(Context& c, CanvasContext& self, double x, double y, double w, double h) {
  if (areFinite({x, y, w, h})) fillPath(c, self, rectPath(x, y, w, h).transformed(self.state().transform), FillRule::NonZero);
}
void Canvas2D_strokeRect(Context& c, CanvasContext& self, double x, double y, double w, double h) {
  if (!areFinite({x, y, w, h}) || (w == 0 && h == 0)) return;
  paintShape(c, self, strokeOf(self.state(), rectPath(x, y, w, h)), FillRule::NonZero, self.state().stroke);
}

void CanvasRenderingContext2D_drawFocusIfNeeded(Context& c, CanvasContext& self, Value path, Value element) {
  const auto* p = objectOf<Path2D>(c, path, Id::Path2D);
  auto* const e = objectOf<Element>(c, p ? element : path, Id::Element);
  if (!e) return typeError(c, "this is no element");
  const Element* const canvas = self.element();
  if (c.client().focused() != e || !canvas || e == canvas || !canvas->contains(*e)) return;
  const gfx::Path shape = p ? p->path.transformed(self.state().transform) : self.path;
  gfx::Bitmap* const to = self.buffer->writable();
  if (!to) return;
  gfx::StrokeStyle line;
  line.width = 2;
  gfx::fill(*to, gfx::stroke(shape, line, kCanvasTolerance), FillRule::NonZero, gfx::Paint::solid({0x1a, 0x73, 0xe8, 255}), {.clip = self.state().clip.get()});
  changed(c, self);
}

// ---- Images ----

Picture pictureFrom(Context& c, Value image) {
  Picture out;
  const auto fail = [&](const char* what) {
    domError(c, "InvalidStateError", what);
    return Picture();
  };
  if (auto* const e = objectOf<Element>(c, image, Id::Element); e && e->isHtml("img")) {
    const ImageState state = c.client().imageState(*e);
    const bool hasSource = !e->attributeOrEmpty("src").empty() || !e->attributeOrEmpty("srcset").empty();
    if (!state.isComplete || !hasSource) {
      out.state = Picture::State::NotYet;
      return out;
    }
    if (state.hasFailed) return fail("the image is broken");
    const ImagePixels pixels = c.client().imagePixels(*e);
    out.state = pixels.bitmap ? Picture::State::Good : Picture::State::NotYet;
    out.bitmap = pixels.bitmap;
    out.isClean = pixels.isClean;
  } else if (e && e->isHtml("canvas")) {
    CanvasBuffer& b = *canvasPart(c, *e)->buffer;
    if (b.width == 0 || b.height == 0) return fail("the canvas is empty");
    out = {Picture::State::Good, b.pixels(), b.width, b.height, b.isClean};
    return out;
  } else if (e && e->isHtml("video")) {
    out.state = Picture::State::NotYet;
  } else if (auto* const o = objectOf<CanvasObject>(c, image, Id::OffscreenCanvas)) {
    CanvasBuffer& b = *o->buffer;
    if (b.width == 0 || b.height == 0) return fail("the canvas is empty");
    out = {Picture::State::Good, b.pixels(), b.width, b.height, b.isClean};
    return out;
  } else if (const auto* bitmap = objectOf<ImageBitmap>(c, image, Id::ImageBitmap)) {
    if (!bitmap->bitmap) return fail("the bitmap is closed");
    out.state = Picture::State::Good;
    out.bitmap = bitmap->bitmap;
    out.isClean = bitmap->isClean;
  } else {
    typeError(c, "this is nothing that can be drawn");
    return out;
  }
  if (out.bitmap) {
    out.width = out.bitmap->width();
    out.height = out.bitmap->height();
  }
  return out;
}

void Canvas2D_drawImage(Context& c, CanvasContext& self, Value image, std::span<const Value> numbers) {
  VM& vm = c.vm();
  const size_t n = numbers.size() >= 8 ? 8 : numbers.size() >= 4 && numbers.size() < 8 ? 4 : numbers.size() >= 2 ? 2 : 0;
  if (n == 0 || numbers.size() == 3 || (numbers.size() > 4 && numbers.size() < 8)) return typeError(c, "drawImage() takes 3, 5 or 9 arguments");
  double v[8];
  for (size_t i = 0; i < n; ++i) {
    v[i] = toDouble(vm, numbers[i]);
    if (vm.hasException()) return;
  }
  const Picture picture = pictureFrom(c, image);
  if (picture.state != Picture::State::Good || !std::all_of(v, v + n, [](double d) { return std::isfinite(d); })) return;
  double sx = 0, sy = 0, sw = picture.width, sh = picture.height, dx = v[0], dy = v[1], dw = sw, dh = sh;
  if (n == 4) {
    dw = v[2];
    dh = v[3];
  } else if (n == 8) {
    sx = v[0], sy = v[1], sw = v[2], sh = v[3], dx = v[4], dy = v[5], dw = v[6], dh = v[7];
  }
  const auto upright = [](double& at, double& size) {
    if (size >= 0) return;
    at += size;
    size = -size;
  };
  upright(sx, sw);
  upright(sy, sh);
  upright(dx, dw);
  upright(dy, dh);
  if (sw == 0 || sh == 0) return;
  // Only what there is of the source, in the same part of the destination.
  const double l = std::max(sx, 0.0), t = std::max(sy, 0.0), r = std::min(sx + sw, picture.width), b = std::min(sy + sh, picture.height);
  if (l >= r || t >= b || !picture.bitmap) return;
  const double byX = dw / sw, byY = dh / sh;
  gfx::Bitmap* const to = self.buffer->writable();
  if (!to) return;
  const CanvasState& s = self.state();
  gfx::Paint p;
  p.kind = gfx::Paint::Kind::Image;
  p.image = picture.bitmap;
  p.part = {static_cast<float>(l), static_cast<float>(t), static_cast<float>(r - l), static_cast<float>(b - t)};
  p.transform = s.transform * Affine::translation(dx - sx * byX, dy - sy * byY) * Affine::scaling(byX, byY);
  p.isSmooth = s.isSmooth;
  const gfx::Path shape = rectPath(dx + (l - sx) * byX, dy + (t - sy) * byY, (r - l) * byX, (b - t) * byY);
  if (!picture.isClean) self.buffer->isClean = false;
  draw(*to, s, shape.transformed(s.transform).flatten(1), FillRule::NonZero, std::move(p));
  changed(c, self, s.composite != Composite::SourceOver);
}

}  // namespace twb::bindings
