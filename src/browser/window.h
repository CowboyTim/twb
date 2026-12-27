#pragma once

#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/event_loop.h"
#include "browser/icons.h"
#include "browser/session.h"
#include "browser/tab.h"
#include "browser/text_field.h"
#include "browser/ui_text.h"
#include "gfx/canvas.h"
#include "ipc/files_messages.h"
#include "ipc/messages.h"
#include "sandbox/process.h"

namespace twb::browser {

class Browser;

// A window with its tabs, and the GPU process that shows it.
class Window : public std::enable_shared_from_this<Window> {
 public:
  Window(Browser& browser, std::shared_ptr<Session> session, bool incognito);
  ~Window();

  // Opens the first tab; with an empty address, that is the new tab page.
  void open(const std::string& typedAddress);
  void close(int code = 0);
  // Takes the tabs out, so that they can be unloaded after the window has gone.
  std::vector<std::shared_ptr<Tab>> takeTabs();

  bool isIncognito() const { return isIncognito_; }
  Session& session() { return *session_; }
  const std::shared_ptr<Session>& sharedSession() const { return session_; }
  Tab* activeTab() const { return tabs_.empty() ? nullptr : tabs_[active_].get(); }
  const std::vector<std::shared_ptr<Tab>>& tabs() const { return tabs_; }

  // ---- For tabs ----

  // The part of the window that shows pages. Its width is 0 until the window is there.
  ipc::Viewport pageViewport() const;
  // Announces a page's surface. Returns the renderer's end of its channel.
  UniqueFd addSurface(uint32_t id);
  void openTab(Tab::Target target, bool inBackground);
  // Makes the tab the active one, if it is not, so that the user sees what it asks.
  void showTab(Tab& tab);
  void onTabChanged(Tab& tab);
  void onNothingToShow(Tab& tab);  // a new one, whose address led to a download
  void onCursorChanged(Tab& tab);
  void onTextFieldChanged(Tab& tab);
  void setClipboard(const Tab& tab, std::string text);  // if it is the active one
  // Reads the clipboard for `then`. Returns false if that is not possible; then nothing is read.
  bool readClipboardThen(std::function<void(std::string)> then);
  // Asks the user for a line of text. Nothing is called if they cancel, or if the
  // answer is empty.
  void prompt(std::string label, std::string initial, std::function<void(const std::string&)> onAnswer);

  // Our own chooser for files, in place of the desktop's. Uploads gets to know what the user does.
  void openChooser(ipc::ChoiceId id, uint32_t page, bool isMultiple, std::vector<std::string> accept);
  void onListed(ipc::DirectoryListed m);
  void onChooserProblem(ipc::ChoiceId id, std::string text);
  void closeChooser(ipc::ChoiceId id);

  void onBookmarksBarChanged();  // what is in it, or whether it is there
  void update();  // draws the browser's own part of the window soon
  bool onPageMisbehaved(uint32_t page, const std::string& reason);
  bool onDownloadFound(uint32_t page, const ipc::NavigationReady& ready);

  // ---- The user ----

  void onInput(const ipc::PointerEvent& m);
  void onInput(const ipc::WheelEvent& m);
  void onInput(const ipc::KeyPressed& m);
  void onInput(const ipc::TextInput& m);
  void openTyped(const std::string& text);

  // ---- For headless use ----

  void takeScreenshot(std::string path);  // PNG
  void resizeHeadless(uint32_t width, uint32_t height);
  std::string describe() const;  // as JSON

 private:
  enum class Part {
    None, Tab, CloseTab, NewTab, Strip, Back, Forward, Reload, Address, Star, Downloads, Menu, Toolbar,
    BarItem, BarMore,
    MenuItem, Suggestion, FolderItem, DownloadItem, DownloadStop, DownloadFolder, FileRow, PromptField, PromptAccept, PromptCancel,
    QuestionPanel, QuestionField, QuestionAccept, QuestionCancel, QuestionBlock,  // before Overlay: they are overlays too
    Overlay, NoticeButton
  };
  // Something that reacts to the pointer. In CSS pixels.
  struct Spot {
    Part part = Part::None;
    size_t index = 0;  // of a tab or menu item, or the id of a bookmark or download
    gfx::Rect rect;
    bool operator==(const Spot& o) const { return part == o.part && index == o.index; }
  };
  struct Chooser {
    ipc::ChoiceId id = 0;
    uint32_t page = 0;
    bool isMultiple = false;
    std::vector<std::string> accept;
    ipc::DirectoryListed listed;
    std::string problem;
    std::vector<size_t> chosen;  // of the entries
    size_t first = 0;            // row that is shown
    size_t clicked = 0;          // row of the file that was clicked last, if any
    std::string pathOf(const std::string& name) const { return (listed.path == "/" ? "" : listed.path) + "/" + name; }
    size_t rows() const { return listed.entries.size() + 1; }  // the first leads up
  };
  struct Prompt {
    std::string label;
    TextField field;
    std::function<void(const std::string&)> onAnswer;
    std::optional<Chooser> chooser = {};
  };
  struct Suggestion {
    std::string title, url;
  };
  // In place of a bookmark's id, which is never one of these.
  static constexpr uint32_t kAllBookmarks = 0, kNotInBar = 0xFFFFFFFF;
  // How a text field is drawn, for finding positions in it.
  struct FieldView {
    float textX = 0;   // CSS pixels, of the start of the visible part
    float scroll = 0;  // device pixels
    UiFonts::Line line;
  };

  bool startGpu();
  void onGpuGone(const std::string& how);
  void on(ipc::WindowResized m);
  void on(ipc::WindowClosed);
  void on(ipc::KeyPressed m) { onInput(m); }
  void on(ipc::TextInput m) { onInput(m); }
  void on(ipc::PointerEvent m) { onInput(m); }
  void on(ipc::WheelEvent m) { onInput(m); }
  void on(ipc::ClipboardText m);
  void on(ipc::Screenshot m);
  void on(ipc::SurfaceMisbehaved m) { onPageMisbehaved(m.surface, "invalid frame"); }

  // ---- Tabs ----
  void newTab();
  void addTab(Tab::Target target, size_t at, bool inBackground);
  void activate(size_t index);
  void closeTab(size_t index);
  // Takes the tab out of the window, and unloads its page in the background.
  void removeTab(std::shared_ptr<Tab> tab);
  void reopenTab();

  // ---- What is where ----
  float cssWidth() const { return static_cast<float>(viewport_.width) / viewport_.scale; }
  float cssHeight() const { return static_cast<float>(viewport_.height) / viewport_.scale; }
  bool hasBookmarksBar() const;
  float chromeHeight() const;  // of all that is above the page
  void layOut();
  void layOutBookmarks();
  void layOutDownloads();
  std::vector<const Download*> downloads() const;  // that this window shows, the newest first
  gfx::Rect addressRect() const;
  Spot spotAt(float x, float y) const;
  const Spot* find(Part part, size_t index = 0) const;

  // ---- Drawing ----
  void draw();
  void paint(gfx::Canvas& canvas);
  void drawIcon(gfx::Canvas& canvas, Icon icon, const gfx::Rect& in, bool isEnabled);
  void drawLine(gfx::Canvas& canvas, const std::string& text, float size, const gfx::Rect& in, gfx::Color color,
                bool isCentered = false);
  void drawDownload(gfx::Canvas& canvas, const Download& d, const gfx::Rect& in);
  void drawField(gfx::Canvas& canvas, const TextField& field, bool hasFocus, const gfx::Rect& in, FieldView& view);
  void showAddress();
  void updateTitle();
  void updateCursor();
  void updateTextInput();
  // What a paste goes to: a tab, or a question of the browser's (which is only the one that is shown, if it is still).
  struct Paste {
    std::shared_ptr<Tab> tab;
    uint32_t question = 0;
    std::function<void(std::string)> then;  // what a page has asked to read the clipboard for, instead
  };
  void readClipboard(std::shared_ptr<Tab> tab, uint32_t question = 0);
  // Ctrl+A, C, X and V in a text field. Returns false if the key is not one of those.
  bool onClipboardKey(const ipc::KeyPressed& m, TextField& field, bool isAddress, uint32_t question);
  bool isTooSoonForQuestion() const;

  // ---- Address bar, menu and prompt ----
  void focusAddress();
  void leaveAddress();  // and forget what was typed
  void acceptAddress(bool inNewTab);
  void setSuggestions();
  void chooseSuggestion(int step);
  // The question of the active tab is shown, and it takes the keys unless the user is in the address bar.
  bool isQuestionShown() const { return activeTab() && activeTab()->question(); }
  bool questionFocus() const { return isQuestionShown() && !addressHasFocus_; }
  bool isEditing() const { return prompt_ || addressHasFocus_ || questionFocus(); }
  TextField& focusedField() {
    if (addressHasFocus_) return address_;
    if (questionFocus()) return questionField_;
    return prompt_ ? prompt_->field : address_;
  }
  FieldView& focusedView() {
    if (addressHasFocus_) return addressView_;
    if (questionFocus()) return questionView_;
    return prompt_ ? promptView_ : addressView_;
  }
  size_t offsetIn(const FieldView& view, const TextField& field) const;
  void syncQuestion();  // shows the question that the active tab has now, if it is a new one
  void answerQuestion(bool accept, bool blockMore);
  void keepQuestionText();  // what was typed into the shown prompt is kept by its tab
  void onQuestionKey(const ipc::KeyPressed& m);
  std::vector<std::string> wrapText(const std::string& text, float width);
  void answerPrompt(bool accept);
  void dropPrompt();
  Chooser* chooser() { return prompt_ && prompt_->chooser ? &*prompt_->chooser : nullptr; }
  void acceptFiles();
  void clickFile(size_t row);
  bool isWanted(const Chooser& chooser, const std::string& name) const;
  void dismissOverlays();  // the menu, a folder, the downloads and the prompt
  void showDownloads();  // or closes them
  void showFolder(uint32_t id, float x);  // or closes it if it is open
  void clickBookmark(const Spot& spot, bool inNewTab, bool isMainButton);
  void toggleBookmark();
  void openInternalPage(const std::string& url);

  bool onShortcut(const ipc::KeyPressed& m);
  void onFieldKey(const ipc::KeyPressed& m);
  void press(const Spot& spot, const ipc::PointerEvent& m);
  void click(const Spot& spot, const ipc::PointerEvent& m);
  void runMenuItem(size_t index);

  Browser& browser_;
  const std::shared_ptr<Session> session_;
  const bool isIncognito_;
  bool isClosed_ = false;

  std::unique_ptr<sandbox::Process> gpu_;
  std::unique_ptr<ipc::Channel<ipc::GpuToBrowser, ipc::BrowserToGpu>> gpuChannel_;
  std::deque<EventLoop::Clock::time_point> gpuCrashes_;
  ipc::Viewport viewport_;
  std::vector<std::string> screenshotPaths_;

  std::vector<std::shared_ptr<Tab>> tabs_;
  size_t active_ = 0;
  size_t children_ = 0;  // opened next to the active tab since it became active
  std::vector<std::string> closedTabs_;  // URLs; not in incognito windows

  TextField address_;
  bool addressHasFocus_ = false;
  bool addressIsEdited_ = false;
  std::string typed_;  // while a suggestion is in the field
  std::vector<Suggestion> suggestions_;
  std::optional<size_t> chosenSuggestion_;
  bool menuIsOpen_ = false, downloadsAreOpen_ = false;
  std::optional<uint32_t> openFolder_;  // its id, or kNotInBar
  float folderX_ = 0;
  bool hadBookmarksBar_ = false;  // when pages were last told their size
  std::optional<Prompt> prompt_;
  // The question of the active tab that is shown, with its field and the lines of its text.
  TextField questionField_;
  FieldView questionView_;
  uint32_t shownQuestion_ = 0;  // its id; 0 if none is shown
  EventLoop::Clock::time_point questionShownAt_{};
  std::vector<std::string> questionLines_;
  // Where the answers of the clipboard go: a tab, or null for the browser's own field.
  std::deque<Paste> pastes_;
  // Pressed in the page, which therefore also gets to know when they are released.
  std::vector<std::pair<ipc::Key, uint32_t>> keysInPage_;

  std::vector<Spot> spots_;  // later ones are on top
  Spot hovered_, pressed_;
  bool isSelecting_ = false;     // with the pointer, in a text field
  bool pageHasPointer_ = false;  // a button was pressed there
  bool pointerIsInPage_ = false;
  float pointerX_ = -1, pointerY_ = -1;  // CSS pixels

  bool drawScheduled_ = false;
  gfx::GlyphCache glyphs_;
  uint32_t iconSize_ = 0;  // of those that the GPU process has; 0 if none
  FieldView addressView_, promptView_;
  std::string shownTitle_;
  ipc::Cursor shownCursor_ = ipc::Cursor::Default;
  std::optional<gfx::Rect> shownTextField_;  // where the user is typing, in device pixels
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

}  // namespace twb::browser
