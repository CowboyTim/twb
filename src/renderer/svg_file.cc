#include "renderer/svg_file.h"

#include <algorithm>

#include "base/strings.h"
#include "html/encoding.h"
#include "html/xml_parser.h"

namespace twb::renderer {
namespace {

constexpr size_t kMaxFileSize = 32u << 20;
constexpr size_t kKeptSizes = 6;
constexpr int kMaxDepth = 8;  // of files within files

bool isData(std::string_view url) { return url.size() > 5 && equalsIgnoreAsciiCase(url.substr(0, 5), "data:"); }

void collectSheets(const dom::Node& parent, std::vector<css::AuthorSheet>& out) {
  for (const dom::Node* n = parent.firstChild(); n;) {
    const dom::Element* const e = dom::asElement(n);
    if (e && e->isStyle()) {
      const std::string& type = e->attributeOrEmpty("type");
      if (type.empty() || equalsIgnoreAsciiCase(type, "text/css")) {
        out.push_back({css::Stylesheet::parse(e->textContent(), [](std::string_view u) { return std::string(u); }), e->attributeOrEmpty("media")});
      }
    }
    // Without recursion, as it may be deep.
    if (n->firstChild()) {
      n = n->firstChild();
      continue;
    }
    while (n && n != &parent && !n->nextSibling()) n = n->parent();
    n = n && n != &parent ? n->nextSibling() : nullptr;
  }
}

}  // namespace

// Lets through what is in the file.
class SvgFile::OwnImages final : public layout::ImageProvider {
 public:
  explicit OwnImages(layout::ImageProvider& all) : all_(all) {}
  layout::ImageInfo imageFor(const dom::Element&) override { return {0, 0, 0, true}; }
  layout::ImageInfo backgroundFor(const std::string&) override { return {0, 0, 0, true}; }
  Pixels pixelsAt(const std::string& url, const dom::Element& from) override {
    if (!isData(url)) return {};
    wasAsked = true;
    return all_.pixelsAt(url, from);
  }
  bool wasAsked = false;

 private:
  layout::ImageProvider& all_;
};

SvgFile::SvgFile(FontSet& fonts, layout::ImageProvider& images)
    : styles_(document_, [](std::string_view u) { return std::string(u); }), fonts_(fonts), images_(std::make_unique<OwnImages>(images)) {}
SvgFile::~SvgFile() = default;

std::shared_ptr<SvgFile> SvgFile::read(std::span<const uint8_t> file, std::string_view charset, FontSet& fonts, layout::ImageProvider& images) {
  if (file.size() > kMaxFileSize) return nullptr;
  html::DocumentDecoder decoder(charset, true);
  std::string text = decoder.write(file);
  text += decoder.finish();
  std::shared_ptr<SvgFile> out(new SvgFile(fonts, images));
  if (html::parseXml(out->document_, text)) return nullptr;
  dom::Element* const root = out->document_.documentElement();
  if (!root || root->ns() != dom::Namespace::Svg || root->name() != "svg") return nullptr;
  // One with a size of its own is made larger and smaller as a whole.
  if (const layout::SvgSize size = layout::sizeOfSvg(*root); size.width && size.height && !root->hasAttribute("viewBox")) {
    root->setAttribute(Atom("viewBox"), "0 0 " + std::to_string(*size.width) + " " + std::to_string(*size.height));
    root->setAttribute(Atom("preserveAspectRatio"), "none");
  }
  std::vector<css::AuthorSheet> sheets;
  collectSheets(out->document_, sheets);
  out->styles_.setAuthorSheets(std::move(sheets));
  return out;
}

layout::ImageInfo SvgFile::info() const {
  layout::ImageInfo out;
  const layout::SvgSize size = layout::sizeOfSvg(*document_.documentElement());
  out.ratio = size.ratio;
  out.hasWidth = size.width.has_value();
  out.hasHeight = size.height.has_value();
  // What is missing comes from the proportions, or fits into the usual size.
  const float ratio = size.ratio;
  if (size.width || size.height) {
    out.width = size.width ? *size.width : ratio > 0 ? *size.height * ratio : layout::kUsualWidth;
    out.height = size.height ? *size.height : ratio > 0 ? *size.width / ratio : layout::kUsualHeight;
  } else {
    out.width = ratio > 0 ? std::min(layout::kUsualWidth, layout::kUsualHeight * ratio) : layout::kUsualWidth;
    out.height = ratio > 0 ? out.width / ratio : layout::kUsualHeight;
  }
  return out;
}

std::shared_ptr<const layout::SvgPicture> SvgFile::at(float width, float height) {
  const auto known = std::find_if(known_.begin(), known_.end(), [&](const auto& p) { return p->width == width && p->height == height; });
  if (known != known_.end()) {
    std::rotate(known_.begin(), known, known + 1);
    return known_.front();
  }
  static int depth = 0;
  if (depth >= kMaxDepth) return nullptr;
  ++depth;
  const css::Viewport viewport{width, height, 1};
  styles_.setViewport(viewport);
  const dom::Element& root = *document_.documentElement();
  auto picture = layout::buildSvg(root, styles_.styleFor(root, nullptr), width, height, {styles_, fonts_, *images_, viewport, true});
  --depth;
  // While fonts are under way, it will have to be done again.
  if (fonts_.isWaiting()) return picture;
  if (known_.size() >= kKeptSizes) known_.pop_back();
  known_.insert(known_.begin(), picture);
  return picture;
}

layout::ImageProvider::Shapes SvgFile::shapes() { return {&document_, &styles_, images_.get()}; }

void SvgFile::imagesChanged() {
  if (images_->wasAsked) known_.clear();
}

}  // namespace twb::renderer
