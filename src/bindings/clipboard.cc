// The Async Clipboard API (navigator.clipboard), for text only. Writing needs what the user has just done; reading
// needs the user to say so each time, and the browser asks for that.

#include <functional>
#include <memory>
#include <optional>

#include "bindings/glue.h"
#include "bindings/objects.h"
#include "bindings/streams.h"

namespace twb::bindings {

using namespace js;

namespace {

constexpr const char* kText = "text/plain";

// The text of what a clipboard item holds: a string, or the bytes of a Blob. Nothing for anything else.
std::optional<std::string> textOf(Context& c, Value v) {
  if (const auto* b = objectOf<Blob>(c, v, Id::Blob)) {
    const auto all = readAll(c, b->content);
    return all ? std::optional<std::string>(*all) : std::nullopt;
  }
  if (!v.isString()) return std::nullopt;
  return toText(c.vm(), v);
}

bool isPromise(Value v) { return v.isObject() && is<PromiseObject>(v.asObject()); }

// A Blob of the text for a type, which the promise of a clipboard item has given.
Value blobOf(VM& vm, Args& args) {
  Context& ctx = Context::of(vm);
  const auto text = textOf(ctx, args[0]);
  if (!text) {
    vm.throwTypeError("the clipboard item holds no text");
    return {};
  }
  return Value(ctx.make<Blob>(Id::Blob, Content(std::string(*text)), toText(vm, captured(args, 0))));
}

// The data that a clipboard item holds for text, if it has any.
std::optional<Value> textData(const ClipboardItem& item) {
  for (const ClipboardItem::Entry& e : item.entries) {
    if (e.type == kText) return e.data;
  }
  return std::nullopt;
}

// A clipboard item that holds this text, as read() gives it.
Value itemWith(Context& c, const std::string& text) {
  ClipboardItem* const item = c.make<ClipboardItem>(Id::ClipboardItem);
  item->entries.push_back({kText, Value(c.vm().string(text))});
  return Value(c.vm().arrayFrom({Value(item)}));
}

// Holds a promise until the answer comes, which is in the page's own time.
struct Reading {
  Reading(VM& vm, PromiseObject* p) : promise(vm, p) {}
  Handle<PromiseObject> promise;
};

// Asks the user to let the page read the clipboard. The promise is resolved with what `make` gives of the text,
// or rejected if the user does not allow it, or it is not asked. Nothing is done after the page has gone.
Value readFor(Context& c, std::function<Value(Context&, const std::string&)> make) {
  VM& vm = c.vm();
  PromiseObject* const p = newPromise(vm);
  const auto held = std::make_shared<Reading>(vm, p);
  const uint32_t request = c.client().askClipboard([&c, held, make = std::move(make)](bool isAllowed, const std::string& text) {
    VM& realm = c.vm();
    if (!isAllowed) {
      rejectPromise(realm, held->promise.get(), c.domException("NotAllowedError", "the user does not let the page read the clipboard"));
      return;
    }
    const Value v = make(c, text);
    if (realm.hasException()) {
      if (!realm.isTerminating()) rejectPromise(realm, held->promise.get(), realm.takeException());
      return;
    }
    resolvePromise(realm, held->promise.get(), v);
  });
  if (!request) rejectPromise(vm, p, c.domException("NotAllowedError", "the page may not read the clipboard now"));
  return p;
}

}  // namespace

// Only where the page is a secure context: elsewhere it does not exist.
Value Navigator_clipboard(Context& c, Plain&) {
  if (!isSecureContext(c)) return Value();
  return c.single("clipboard", [&] { return c.make<Clipboard>(Id::Clipboard); });
}

Value Clipboard_writeText(Context& c, Clipboard&, const std::string& data) {
  if (!c.client().mayScriptClipboard()) return rejectedWith(c, c.domException("NotAllowedError", "the page may not write the clipboard now"));
  c.client().setClipboard(data);
  return resolvedWith(c, Value());
}

Value Clipboard_readText(Context& c, Clipboard&) {
  return readFor(c, [](Context& ctx, const std::string& text) { return Value(ctx.vm().string(text)); });
}

Value Clipboard_write(Context& c, Clipboard&, Value data) {
  VM& vm = c.vm();
  if (!c.client().mayScriptClipboard()) return rejectedWith(c, c.domException("NotAllowedError", "the page may not write the clipboard now"));
  // The text is that of the first item that has any; other types are not written.
  std::optional<Value> first;
  bool isBad = false;
  const bool isList = iterate(vm, data, [&](Value v) {
    const auto* item = objectOf<ClipboardItem>(c, v, Id::ClipboardItem);
    if (!item) {
      isBad = true;
      return false;
    }
    if (!first) first = textData(*item);
    return true;
  });
  if (vm.hasException()) return rejectedWith(c, vm.takeException());
  if (!isList || isBad) return rejectedWith(c, c.vm().makeError(ErrorType::TypeError, "the data must be clipboard items"));
  if (!first) return rejectedWith(c, c.domException("NotAllowedError", "there is no text to write"));
  if (isPromise(*first)) {
    // Written once the promise has the text, unless it fails.
    return after(c, static_cast<PromiseObject*>(first->asObject()), [](VM& v, Args& args) -> Value {
      Context& ctx = Context::of(v);
      const auto text = textOf(ctx, args[0]);
      if (!text) {
        v.throwTypeError("the clipboard item holds no text");
        return {};
      }
      ctx.client().setClipboard(*text);
      return {};
    }, nullptr, {});
  }
  const auto text = textOf(c, *first);
  if (!text) return rejectedWith(c, c.vm().makeError(ErrorType::TypeError, "the clipboard item holds no text"));
  c.client().setClipboard(*text);
  return resolvedWith(c, Value());
}

Value Clipboard_read(Context& c, Clipboard&) {
  return readFor(c, [](Context& ctx, const std::string& text) { return itemWith(ctx, text); });
}

ClipboardItem* ClipboardItem_new(Context& c, Value items, Value) {
  VM& vm = c.vm();
  if (!items.isObject()) return typeError(c, "the clipboard item must be a record"), nullptr;
  ClipboardItem* const item = c.make<ClipboardItem>(Id::ClipboardItem);
  ValueList keys(vm);
  TRY_VOID(items.asObject()->ownKeys(vm, keys));
  for (const Value key : keys) {
    if (!key.isString()) continue;
    PropertyDescriptor d;
    TRY(const PropertyKey k, toPropertyKey(vm, key));
    TRY(const bool isThere, items.asObject()->getOwnProperty(vm, k, d));
    if (!isThere || !d.enumerable) continue;
    TRY(const Value v, items.asObject()->get(vm, k));
    if (!v.isString() && !isPromise(v) && !objectOf<Blob>(c, v, Id::Blob)) {
      return typeError(c, "a clipboard item holds text, a Blob or a promise"), nullptr;
    }
    TRY(const std::string type, toText(vm, key));
    item->entries.push_back({type, v});
  }
  return item;
}

Value ClipboardItem_types(Context& c, ClipboardItem& self) {
  ValueList list(c.vm());
  for (const ClipboardItem::Entry& e : self.entries) list.push(Value(c.vm().string(e.type)));
  return Value(c.vm().arrayFrom(list));
}

Value ClipboardItem_getType(Context& c, ClipboardItem& self, const std::string& type) {
  for (const ClipboardItem::Entry& e : self.entries) {
    if (e.type != type) continue;
    if (isPromise(e.data)) return after(c, static_cast<PromiseObject*>(e.data.asObject()), blobOf, nullptr, {Value(c.vm().string(type))});
    if (objectOf<Blob>(c, e.data, Id::Blob)) return resolvedWith(c, e.data);
    const auto text = textOf(c, e.data);
    return resolvedWith(c, text ? Value(c.make<Blob>(Id::Blob, Content(std::string(*text)), type)) : Value());
  }
  return rejectedWith(c, c.domException("NotFoundError", "the item has no " + type));
}

bool ClipboardItem_supports(Context&, const std::string& type) { return type == kText; }

}  // namespace twb::bindings
