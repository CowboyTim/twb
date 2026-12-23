#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "css/style_engine.h"
#include "gfx/canvas.h"
#include "html/encoding.h"
#include "html/parser.h"
#include "layout/layout.h"
#include "renderer/font_set.h"
#include "renderer/image_store.h"
#include "renderer/page_host.h"

namespace twb::renderer {

// One document: loads it, lays it out, draws it and reacts to the user.
class Page {
 public:
  Page(PageHost& host, const ipc::Viewport& viewport);
  ~Page();

  // Returns nullopt if there is nothing to show yet, or nothing new.
  std::optional<gfx::Frame> paint();
  // Everything has been loaded, and painted by the last paint().
  bool isComplete() const;

  void resize(const ipc::Viewport& viewport);

  // The response to fetch 0 is the document itself.
  void onResponseStart(const ipc::ResponseStart& m);
  void onResponseData(const ipc::ResponseData& m);
  void onResponseEnd(const ipc::ResponseEnd& m);
  void onImageDecoded(ipc::ImageDecoded m);
  void onDecoderGone();
  void onFont(uint32_t request, const UniqueFd& file, const gfx::FontOptions& options);

  void onPointer(const ipc::PointerEvent& m);
  void onWheel(const ipc::WheelEvent& m);
  void onKey(const ipc::KeyPressed& m);

  // Scrolls there once the page is large enough, unless the user scrolls first.
  void scrollLater(float x, float y);
  // Shows a part of the page that was shown before.
  void returnTo(const std::string& url, float x, float y);
  // What was drawn before is gone, and has to be sent again.
  void surfaceLost();

  const dom::Document& document() const { return document_; }
  float scrollX() const { return scrollX_; }
  float scrollY() const { return scrollY_; }

 private:
  using Clock = std::chrono::steady_clock;
  enum class Kind { None, Html, Text, Image, Unsupported };

  // A stylesheet from a URL.
  struct LinkedSheet {
    std::shared_ptr<const css::Stylesheet> sheet;  // null while loading or if it failed
    bool isLoading = false;
    std::string bytes, charset, url;  // as they arrive
    bool isCss = false;
  };
  struct InlineSheet {
    std::string text;
    std::shared_ptr<const css::Stylesheet> sheet;
  };

  void parse(std::string_view html);
  void finishDocument();
  void changed();  // the document, a stylesheet, an image or a font
  bool isDocumentDone() const { return kind_ != Kind::None && documentDone_; }

  // ---- Stylesheets ----
  void updateSheets();
  void addSheet(const std::string& url, const std::string& media, int depth,
                std::vector<css::AuthorSheet>& out);
  void addImports(const css::Stylesheet& sheet, int depth, std::vector<css::AuthorSheet>& out);
  std::shared_ptr<const css::Stylesheet> parseSheet(std::string_view text, const std::string& base);
  void finishSheet(LinkedSheet& sheet);

  // ---- Layout ----
  bool mayLayOut();
  void layOut();
  css::Viewport cssViewport() const;
  void scrollTo(float x, float y);
  void scrollBy(float dx, float dy) { scrollTo(scrollX_ + dx, scrollY_ + dy); }
  bool scrollToFragment(const std::string& fragment);

  // ---- Input ----
  void updateHover();
  void setInteraction(const css::Interaction& next);
  static const dom::Element* linkAround(const dom::Node* node);
  void follow(const dom::Element& link, bool inNewTab);

  PageHost& host_;
  ipc::Viewport viewport_;
  dom::Document document_;
  std::optional<url::Url> url_;
  std::optional<url::Url> baseUrl_;
  Kind kind_ = Kind::None;
  bool documentDone_ = false;
  std::unique_ptr<html::DocumentDecoder> decoder_;
  std::unique_ptr<html::Parser> parser_;
  std::vector<uint8_t> imageFile_;
  std::string title_;

  FontSet fonts_;
  ImageStore images_;
  css::StyleEngine styles_;
  std::map<std::string, LinkedSheet> linkedSheets_;  // by URL
  std::unordered_map<ipc::FetchId, LinkedSheet*> sheetFetches_;
  std::unordered_map<const dom::Element*, InlineSheet> inlineSheets_;

  std::unique_ptr<layout::Layout> layout_;
  bool needsLayout_ = true;
  bool needsPaint_ = false;
  std::optional<Clock::time_point> layoutTimer_;  // the earliest one that is running
  std::optional<Clock::time_point> sheetDeadline_;  // when to stop waiting for them
  Clock::time_point nextLayout_{};
  gfx::GlyphCache glyphs_;

  float scrollX_ = 0, scrollY_ = 0;
  std::optional<std::pair<float, float>> scrollGoal_;
  bool hasScrolled_ = false;  // so do not jump to the fragment any more
  std::optional<std::pair<float, float>> pointer_;  // device pixels
  css::Interaction interaction_;
  const dom::Element* pressedLink_ = nullptr;
  ipc::Cursor cursor_ = ipc::Cursor::Default;
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

}  // namespace twb::renderer
