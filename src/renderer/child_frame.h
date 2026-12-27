#pragma once

#include <memory>
#include <optional>
#include <string>

#include "bindings/frames.h"
#include "renderer/page.h"

namespace twb::renderer {

// An <iframe> and what it shows. Only documents of the site of the page can be
// there, since the others belong into another process.
class ChildFrame final : public bindings::Frame::Owner {
 public:
  ChildFrame(Page& parent, dom::Element& element);
  ~ChildFrame() override;

  // Loads what the attributes say. Once, after it was made.
  void begin();
  void attributeChanged(const std::string& name);
  // Someone who may do so sends it elsewhere.
  void navigate(ipc::FollowLink link, Page& from, bool isReload = false);
  void reload();
  // Its element has gone.
  void close();
  // Its element has gone, and so has its document: that is left first, without asking.
  void removed();
  // The document that is shown is left before another one takes its place. Scripts may change the frame meanwhile,
  // so the caller looks again afterwards.
  void leaveDocument();

  bindings::Frame& frame() { return *frame_; }
  Page* page() { return page_.get(); }  // null if there is none yet
  Page& parent() { return parent_; }
  dom::Element& element() { return element_; }
  // Its `load` event is still to come.
  bool isLoading() const;
  void pageLoaded(const Page& page);
  // By document.open(), which also ends a navigation. In a handler of that event it causes no further one,
  // as it would never end.
  void documentOpened();

  // Whether it was about the document of this frame, or one within.
  bool onResponseStart(const ipc::ResponseStart& m);
  bool onResponseData(const ipc::ResponseData& m);
  bool onResponseEnd(const ipc::ResponseEnd& m);

  // Where it is, in device pixels from the top left of the parent's viewport.
  gfx::Rect area() const;
  // Gives the document the size that the frame has.
  void updateSize();
  // The same, for a script that asks: the parent is laid out first.
  void measure();

  // bindings::Frame::Owner
  void navigateFrame(const std::string& url, bool replace, bindings::Context& initiator) override;
  void needDocument() override;
  void focusFrame() override;

 private:
  // What is to be shown next.
  struct Next {
    ipc::DocumentId document = 0;
    ipc::FetchId fetch = 0;  // 0: it is not loaded
    PageOptions options;
  };

  uint32_t sandbox() const;
  // Of a document that has no address of its own.
  PageOptions optionsFrom(const Page& creator, bool isOpaque) const;
  // Shows such a document, later.
  void showLater(const std::string& url, std::string type, std::string body, PageOptions options, const Page& creator);
  // The address and content of a document that came from no server, to show it again.
  struct Shown {
    std::string url, type, body;
  };
  void showNote(const std::string& text, const std::string& link = "");
  Page& replacePage(PageOptions options);
  void fill(Page& page, const std::string& url, const std::string& type, std::string_view body);
  void stop();  // what is under way
  void settle();
  bool isRecursion(const url::Url& url) const;

  Page& parent_;
  dom::Element& element_;
  const std::shared_ptr<Tab> tab_;
  const std::shared_ptr<bindings::Frame> frame_;
  std::unique_ptr<Page> page_;
  ipc::FetchId fetch_ = 0;  // of that, while it is still loading
  std::optional<Next> next_;
  Shown shown_;
  bool isBusy_ = false;
  bool isFiring_ = false;               // `load`
  ipc::DocumentId mutedDocument_ = 0;  // has no more of those
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

}  // namespace twb::renderer
