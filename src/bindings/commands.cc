// document.execCommand() and what users do in editable parts of a page, with the events for
// both; undoing it; and the data of events about the clipboard.

#include <algorithm>

#include "base/strings.h"
#include "bindings/editor.h"
#include "bindings/form_util.h"
#include "bindings/glue.h"
#include "bindings/objects.h"
#include "bindings/range.h"
#include "bindings/transfer.h"
#include "bindings/trusted.h"
#include "dom/forms.h"
#include "js/operations.h"

namespace twb::bindings {

using namespace js;
using dom::Element;
using dom::Node;
using dom::Position;

namespace {

constexpr size_t kMaxSteps = 200, kMaxMerged = 100;

// As the `inputType` of events has it.
const char* inputTypeOf(std::string_view command) {
  static constexpr std::pair<std::string_view, const char*> kTypes[] = {
      {"backcolor", "formatBackColor"}, {"bold", "formatBold"}, {"createlink", "insertLink"}, {"cut", "deleteByCut"},
      {"delete", "deleteContentBackward"}, {"fontname", "formatFontName"}, {"forecolor", "formatFontColor"},
      {"formatblock", "formatBlock"}, {"forwarddelete", "deleteContentForward"}, {"hilitecolor", "formatBackColor"},
      {"indent", "formatIndent"}, {"inserthorizontalrule", "insertHorizontalRule"}, {"insertlinebreak", "insertLineBreak"},
      {"insertorderedlist", "insertOrderedList"}, {"insertparagraph", "insertParagraph"}, {"inserttext", "insertText"},
      {"insertunorderedlist", "insertUnorderedList"}, {"italic", "formatItalic"}, {"justifycenter", "formatJustifyCenter"},
      {"justifyfull", "formatJustifyFull"}, {"justifyleft", "formatJustifyLeft"}, {"justifyright", "formatJustifyRight"},
      {"outdent", "formatOutdent"}, {"redo", "historyRedo"}, {"removeformat", "formatRemove"}, {"strikethrough", "formatStrikeThrough"},
      {"subscript", "formatSubscript"}, {"superscript", "formatSuperscript"}, {"underline", "formatUnderline"}, {"undo", "historyUndo"}};
  for (const auto& [name, type] : kTypes) {
    if (name == command) return type;
  }
  return "";
}

void selectIn(dom::Document& d, const Position& a, const Position& b) {
  dom::Selection& s = d.selection();
  if (!a.node || !b.node || !a.node->isConnected() || !b.node->isConnected()) return;
  if (a.offset > dom::lengthOf(*a.node) || b.offset > dom::lengthOf(*b.node)) return;
  if (s.range() && s.shownStart() == a && s.shownEnd() == b) return;
  s.set(a, b);
}

bool isSetting(std::string_view command) { return isOneOf(command, {"defaultparagraphseparator", "stylewithcss", "usecss"}); }

bool isDesigned(const dom::Document& d) { return d.isInDesignMode; }

// The control with text that the commands are for, if it has the focus.
Element* controlIn(Context& c) {
  Element* const e = c.client().focused();
  return e && dom::isTextControl(*e) ? e : nullptr;
}

}  // namespace

EditMemory& Context::editMemory() {
  if (!editMemory_) editMemory_ = std::make_unique<EditMemory>();
  return *editMemory_;
}

bool Context::sendInput(const char* type, Element& target, const std::string& inputType, const std::string& data, DataTransfer* transfer,
                        const Position& from, const Position& to) {
  const bool isBefore = std::string_view(type) == "beforeinput";
  Value ranges = vm_.array();
  if (isBefore && from.node && to.node) ranges = vm_.arrayFrom({staticRange(*this, from, to)});
  return dispatch(*event(Id::InputEvent, type, true, isBefore,
                         {{"inputType", vm_.string(inputType)},
                          {"data", data.empty() ? Value::null() : Value(vm_.string(data))},
                          {"dataTransfer", transfer ? Value(transfer) : Value::null()},
                          {"targetRanges", ranges}}),
                  target);
}

// ---- Undoing ----

bool Context::goInHistory(bool isBack) {
  EditMemory& m = editMemory();
  auto &from = isBack ? m.done : m.undone, &to = isBack ? m.undone : m.done;
  if (from.empty()) return false;
  EditMemory::Step step = std::move(from.back());
  from.pop_back();
  if (!(isBack ? step.changes.undo() : step.changes.redo())) {
    // The page has changed it in the meantime. There is no way from here to any of them.
    m.done.clear();
    m.undone.clear();
    return true;
  }
  const Position* const p = isBack ? step.before : step.after;
  selectIn(document_, p[0], p[1]);
  to.push_back(std::move(step));
  return true;
}

// Runs a command that is enabled. Returns false if its value is no good.
bool Context::change(Editor& editor, const std::string& command, const std::string& value) {
  EditMemory& m = editMemory();
  EditMemory::Step step;
  step.kind = command;
  step.before[0] = editor.range().start();
  step.before[1] = editor.range().end();
  m.recording = &step.changes;
  const bool isDone = editor.run(command, value);
  m.recording = nullptr;
  if (editor.hasRange()) selectIn(document_, editor.range().start(), editor.range().end());
  step.after[0] = editor.range().start();
  step.after[1] = editor.range().end();
  if (!step.changes.isEmpty()) {
    m.undone.clear();
    // What is typed in one go is taken back in one go.
    const bool isTyping = command == "inserttext" && value.size() <= 4 && value != "\n";
    if (isTyping && !m.done.empty() && m.done.back().kind == command && m.done.back().after[0] == step.before[0] &&
        m.done.back().after[1] == step.before[1] && m.done.back().changes.size() < kMaxMerged) {
      m.done.back().changes.append(std::move(step.changes));
      m.done.back().after[0] = step.after[0];
      m.done.back().after[1] = step.after[1];
    } else {
      if (!isTyping) step.kind.clear();
      m.done.push_back(std::move(step));
      if (m.done.size() > kMaxSteps) m.done.erase(m.done.begin());
    }
  }
  client_->documentChanged();
  return isDone;
}

bool Context::edit(const std::string& command, const std::string& value, const std::string& inputType, DataTransfer* transfer,
                   const std::optional<std::pair<Position, Position>>& over) {
  const Entry entry(*this);
  Element* host = Editor(*this, document_).host();
  if (!host) return false;
  const bool isHistory = command == "undo" || command == "redo";
  {
    const Editor before(*this, document_);
    if (!before.isEnabled(command)) return true;
    const std::string data = transfer && !dom::isPlainTextHost(*host) ? "" : command == "inserttext" ? value : "";
    const auto [a, b] = over ? *over : std::pair(before.range().start(), before.range().end());
    if (!sendInput("beforeinput", *host, inputType, data, data.empty() ? transfer : nullptr, a, b)) return true;
  }
  // That may have changed anything.
  if (over) selectIn(document_, over->first, over->second);
  bool isDone = true;
  if (isHistory) {
    goInHistory(command == "undo");
    client_->documentChanged();
  } else {
    Editor editor(*this, document_);
    host = editor.host();
    if (!host || !editor.isEnabled(command)) return true;
    isDone = change(editor, command, value);
  }
  if (Element* now = Editor(*this, document_).host()) host = now;
  if (isDone && host->isConnected()) sendInput("input", *host, inputType, command == "inserttext" && !transfer ? value : "", transfer, {}, {});
  client_->showCaret();
  return true;
}

// ---- document ----

std::string Document_designMode(Context&, dom::Document& self) { return isDesigned(self) ? "on" : "off"; }
void Document_set_designMode(Context& c, dom::Document& self, const std::string& value) {
  const bool isOn = equalsIgnoreAsciiCase(value, "on");
  if (!isOn && !equalsIgnoreAsciiCase(value, "off")) return;
  if (self.isInDesignMode == isOn) return;
  self.isInDesignMode = isOn;
  self.touch();
  c.client().documentChanged();
}

namespace {

// Commands are for the page itself, not for other documents.
bool canRun(Context& c, dom::Document& d, const std::string& command) {
  if (!d.isHtml) {
    domError(c, "InvalidStateError", "only HTML documents have commands");
    return false;
  }
  return &d == &c.document() && Editor::knows(command);
}

}  // namespace

bool Document_execCommand(Context& c, dom::Document& self, const std::string& name, bool, Value given) {
  const std::string command = toAsciiLower(name);
  VM& vm = c.vm();
  std::string value;
  if (!given.isUndefined()) {
    if (command == "inserthtml") {
      value = trusted(c, given, TrustedKind::Html, "Document execCommand");
      if (vm.hasException()) return {};
    } else {
      TRY(const std::string text, toText(vm, given));
      value = text;
    }
  }
  if (!canRun(c, self, command)) return false;
  if (Element* control = controlIn(c); control && !isSetting(command)) return c.client().editControl(*control, command, value);
  if (command == "copy" || command == "cut") {
    if (!c.client().mayUseClipboard()) return false;
    return c.copy(command == "cut");
  }
  if (command == "selectall") {
    Editor editor(c, self);
    Element* const host = editor.host();
    Element* const all = host ? host : self.body() ? self.body() : self.documentElement();
    if (all) self.selection().set({all, 0}, endOf(*all));
    return all;
  }
  if (command == "undo" || command == "redo") {
    Editor editor(c, self);
    Element* const host = editor.host();
    if (!c.goInHistory(command == "undo")) return false;
    c.client().documentChanged();
    if (host && host->isConnected()) c.sendInput("input", *host, inputTypeOf(command), "", nullptr, {}, {});
    return true;
  }
  Editor editor(c, self);
  if (!editor.isEnabled(command)) return false;
  Element* host = editor.host();
  if (isSetting(command)) return editor.run(command, value);
  if (!c.change(editor, command, value)) return false;
  if (Element* now = editor.host()) host = now;
  if (host && host->isConnected()) c.sendInput("input", *host, inputTypeOf(command), command == "inserttext" ? value : "", nullptr, {}, {});
  return true;
}

bool Document_queryCommandEnabled(Context& c, dom::Document& self, const std::string& name) {
  const std::string command = toAsciiLower(name);
  if (!canRun(c, self, command)) return false;
  if (Element* control = controlIn(c)) {
    return dom::isEditable(*control) ? isOneOf(command, {"copy", "cut", "delete", "forwarddelete", "inserttext", "selectall"}) : isOneOf(command, {"copy", "selectall"});
  }
  return Editor(c, self).isEnabled(command);
}
bool Document_queryCommandIndeterm(Context& c, dom::Document& self, const std::string& name) {
  const std::string command = toAsciiLower(name);
  return canRun(c, self, command) && Editor(c, self).isIndeterminate(command);
}
bool Document_queryCommandState(Context& c, dom::Document& self, const std::string& name) {
  const std::string command = toAsciiLower(name);
  return canRun(c, self, command) && Editor(c, self).state(command);
}
bool Document_queryCommandSupported(Context& c, dom::Document& self, const std::string& name) { return canRun(c, self, toAsciiLower(name)); }
std::string Document_queryCommandValue(Context& c, dom::Document& self, const std::string& name) {
  const std::string command = toAsciiLower(name);
  return canRun(c, self, command) ? Editor(c, self).value(command) : "";
}

// ---- The clipboard ----

DataTransfer* Context::sendClipboard(const char* type, const std::string& text, bool& isAllowed) {
  const Entry entry(*this);
  auto* const data = make<DataTransfer>(Id::DataTransfer);
  const bool isPaste = std::string_view(type) == "paste";
  if (isPaste) {
    data->mode = DataTransfer::Mode::Read;
    data->put("text/plain", text);
  }
  Node* target = client_->focused();
  if (!target || !dom::isTextControl(static_cast<Element&>(*target))) {
    const dom::Selection& s = document_.selection();
    if (s.range()) target = s.shownFocus().node;
    if (target && !dom::asElement(target)) target = target->parentElement();
  }
  if (!target || !target->isConnected()) target = document_.body() ? document_.body() : document_.documentElement();
  if (!target) return data;
  Event* const e = event(Id::ClipboardEvent, type, true, true, {{"clipboardData", data}});
  e->composed = true;
  isAllowed = dispatch(*e, *target);
  data->mode = DataTransfer::Mode::Closed;
  return data;
}

std::optional<std::string> Context::askToCopy(bool isCut, bool& isAllowed) {
  const DataTransfer* const data = sendClipboard(isCut ? "cut" : "copy", "", isAllowed);
  const std::string* const own = data->text("text/plain");
  return own ? std::optional(*own) : std::nullopt;
}

bool Context::copy(bool isCut) {
  bool isAllowed = true;
  const std::optional<std::string> own = askToCopy(isCut, isAllowed);
  if (!isAllowed) {
    // The page says itself what is copied.
    if (own) client_->setClipboard(*own);
    return true;
  }
  const dom::Selection& s = document_.selection();
  const std::string text = s.range() ? client_->textBetween(s.shownStart(), s.shownEnd()) : "";
  if (text.empty()) return false;
  client_->setClipboard(text);
  if (isCut) edit("cut", "", "deleteByCut");
  return true;
}

bool Context::paste(const std::string& text, bool isIntoControl) {
  bool isAllowed = true;
  DataTransfer* const data = sendClipboard("paste", text, isAllowed);
  if (!isAllowed || isIntoControl) return isAllowed;
  const Entry entry(*this);
  data->mode = DataTransfer::Mode::Read;
  const bool isDone = edit("inserttext", text, "insertFromPaste", data);
  data->mode = DataTransfer::Mode::Closed;
  return isDone;
}

void DataTransfer::trace(Tracer& t) {
  Wrapper::trace(t);
  for (const Item& i : entries) t.visit(i.file);
  t.visit(items);
  t.visit(files);
}
const std::string* DataTransfer::text(std::string_view type) const {
  for (const Item& i : entries) {
    if (i.type == type && !i.file.isObject()) return &i.text;
  }
  return nullptr;
}
void DataTransfer::put(const std::string& type, std::string text) {
  std::erase_if(entries, [&](const Item& i) { return i.type == type && !i.file.isObject(); });
  entries.push_back({type, std::move(text), {}});
}

namespace {

std::string typeNamed(const std::string& format) {
  const std::string s = toAsciiLower(format);
  return s == "text" ? "text/plain" : s == "url" ? "text/uri-list" : s;
}

}  // namespace

DataTransfer* DataTransfer_new(Context& c) { return c.make<DataTransfer>(Id::DataTransfer); }
std::string DataTransfer_dropEffect(Context&, DataTransfer& self) { return self.dropEffect; }
void DataTransfer_set_dropEffect(Context&, DataTransfer& self, const std::string& value) {
  if (isOneOf(value, {"none", "copy", "link", "move"})) self.dropEffect = value;
}
std::string DataTransfer_effectAllowed(Context&, DataTransfer& self) { return self.effectAllowed; }
void DataTransfer_set_effectAllowed(Context&, DataTransfer& self, const std::string& value) {
  if (self.mode != DataTransfer::Mode::Write) return;
  if (isOneOf(value, {"none", "copy", "copyLink", "copyMove", "link", "linkMove", "move", "all", "uninitialized"})) self.effectAllowed = value;
}
DataTransferItemList* DataTransfer_items(Context& c, DataTransfer& self) {
  if (!self.items) self.items = c.make<DataTransferItemList>(Id::DataTransferItemList, &self);
  return static_cast<DataTransferItemList*>(self.items);
}
FileList* DataTransfer_files(Context& c, DataTransfer& self) {
  if (!self.files) self.files = c.make<FileList>(Id::FileList);
  auto* const list = static_cast<FileList*>(self.files);
  list->files.clear();
  if (self.mode == DataTransfer::Mode::Closed) return list;
  for (const auto& i : self.entries) {
    if (i.file.isObject()) list->files.push_back(i.file);
  }
  return list;
}
Value DataTransfer_types(Context& c, DataTransfer& self) {
  Array* const out = c.vm().array();
  bool hasFile = false;
  if (self.mode != DataTransfer::Mode::Closed) {
    for (const auto& i : self.entries) {
      if (i.file.isObject()) {
        hasFile = true;
      } else {
        out->push(c.vm().string(i.type));
      }
    }
  }
  if (hasFile) out->push(c.vm().string(std::string("Files")));
  setIntegrity(c.vm(), out, true);
  return out;
}
std::string DataTransfer_getData(Context&, DataTransfer& self, const std::string& format) {
  if (self.mode == DataTransfer::Mode::Closed) return "";
  const std::string* const s = self.text(typeNamed(format));
  if (!s) return "";
  if (toAsciiLower(format) != "url") return *s;
  // The first of the addresses.
  for (size_t at = 0; at < s->size();) {
    const size_t end = std::min(s->find('\n', at), s->size());
    std::string line = s->substr(at, end - at);
    if (line.ends_with('\r')) line.pop_back();
    if (!line.empty() && line[0] != '#') return line;
    at = end + 1;
  }
  return "";
}
void DataTransfer_setData(Context&, DataTransfer& self, const std::string& format, const std::string& data) {
  if (self.mode == DataTransfer::Mode::Write) self.put(typeNamed(format), data);
}
void DataTransfer_clearData(Context&, DataTransfer& self, const std::optional<std::string>& format) {
  if (self.mode != DataTransfer::Mode::Write) return;
  std::erase_if(self.entries, [&](const DataTransfer::Item& i) { return !i.file.isObject() && (!format || i.type == typeNamed(*format)); });
}
void DataTransfer_setDragImage(Context&, DataTransfer&, Element*, int32_t, int32_t) {}

Value DataTransferItemList::at(Context& c, uint32_t i) {
  if (i >= size(c)) return {};
  return c.make<DataTransferItem>(Id::DataTransferItem, data->entries[i]);
}
uint32_t DataTransferItemList_length(Context& c, DataTransferItemList& self) { return self.size(c); }
DataTransferItem* DataTransferItemList_add(Context& c, DataTransferItemList& self, Value data, const std::optional<std::string>& type) {
  VM& vm = c.vm();
  DataTransfer& d = *self.data;
  if (Blob* const file = objectOf<Blob>(c, data, Id::File)) {
    if (d.mode != DataTransfer::Mode::Write) return nullptr;
    d.entries.push_back({toAsciiLower(file->type), "", file});
  } else {
    if (!type) return vm.throwTypeError("a type is missing");
    TRY(const std::string text, toText(vm, data));
    if (d.mode != DataTransfer::Mode::Write) return nullptr;
    if (d.text(toAsciiLower(*type))) return c.throwDom("NotSupportedError", "there is already something of this type");
    d.entries.push_back({toAsciiLower(*type), text, {}});
  }
  return c.make<DataTransferItem>(Id::DataTransferItem, d.entries.back());
}
void DataTransferItemList_remove(Context& c, DataTransferItemList& self, uint32_t index) {
  DataTransfer& d = *self.data;
  if (d.mode != DataTransfer::Mode::Write) return domError(c, "InvalidStateError", "this cannot be changed now");
  if (index < d.entries.size()) d.entries.erase(d.entries.begin() + index);
}
void DataTransferItemList_clear(Context&, DataTransferItemList& self) {
  if (self.data->mode == DataTransfer::Mode::Write) self.data->entries.clear();
}

std::string DataTransferItem_kind(Context&, DataTransferItem& self) { return self.item.file.isObject() ? "file" : "string"; }
std::string DataTransferItem_type(Context&, DataTransferItem& self) { return self.item.type; }
void DataTransferItem_getAsString(Context& c, DataTransferItem& self, Value callback) {
  if (callback.isNull() || callback.isUndefined() || self.item.file.isObject()) return;
  if (!callback.isObject()) return typeError(c, "that is no function");
  auto f = std::make_shared<Handle<Object>>(c.vm(), callback.asObject());
  c.post([&c, f, content = self.item.text] { c.callback(Value(f->get()), Value(), {c.vm().string(content)}); });
}
Value DataTransferItem_getAsFile(Context&, DataTransferItem& self) { return self.item.file.isObject() ? self.item.file : Value::null(); }

uint32_t FileList_length(Context& c, FileList& self) { return self.size(c); }
Value FileList_item(Context&, FileList& self, uint32_t index) { return index < self.files.size() ? self.files[index] : Value::null(); }

Value InputEvent_getTargetRanges(Context& c, Event& self) {
  Array* const out = c.vm().array();
  iterate(c.vm(), field(c, self, "targetRanges"), [&](Value v) {
    out->push(v);
    return true;
  });
  return out;
}

}  // namespace twb::bindings
