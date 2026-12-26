#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "css/font_face.h"
#include "css/registry.h"
#include "css/serialize.h"
#include "css/style_engine.h"

// Stylesheets the way scripts see and change them. Only those that a script asks
// about have such a tree; what applies to the page is a Stylesheet, which is made
// anew from the text of the tree once it is needed after a change.

namespace twb::css {

class RuleNode {
 public:
  enum class Kind : uint8_t {
    Sheet, Style, Declarations, Import, Namespace, Media, Supports, LayerBlock, Layers, FontFace, Keyframes, Keyframe, Property,
  };
  using List = std::vector<std::shared_ptr<RuleNode>>;

  explicit RuleNode(Kind k) : kind(k) {}

  // Never fails; leaves out what is not valid.
  static std::shared_ptr<RuleNode> parseSheet(const std::string& source);
  // Null if this is not one valid rule and nothing else. `parent` is where it is to go.
  static std::shared_ptr<RuleNode> parseRule(std::string_view source, const RuleNode& parent);
  // Declarations as they may stand among the rules of a style rule. Null if there are none.
  static std::shared_ptr<RuleNode> parseDeclarations(std::string_view source);

  // As CSSOM writes it.
  std::string text() const { return write(false); }
  // For the parser, which gets as much as possible the way it was.
  std::string source() const { return isChanged_ ? write(true) : source_; }

  const List& rules() const { return rules_; }
  void insert(size_t at, std::shared_ptr<RuleNode> rule);
  void remove(size_t at);
  void clear();
  bool isWithin(Kind k) const;  // itself or something around it

  // Of Style, Declarations and Keyframe.
  const InlineStyle& style() const;
  void setStyle(InlineStyle style);
  const FontFaceRule& fontFace() const { return fontFace_; }
  void clearDescriptors();
  const PropertyRule* property() const { return property_.get(); }
  bool setDescriptor(std::string_view name, std::string_view value);

  void setMedia(std::string text);  // of @import

  // The selectors, names, conditions or keys before the block, as CSSOM writes them.
  const std::string& prelude() const { return prelude_; }
  // Returns false, and changes nothing, if it is not valid.
  bool setPrelude(std::string_view text);

  // How often it or something in it has changed.
  uint64_t changes() const { return changes_; }

  const Kind kind;
  // Of @import and @namespace.
  std::string url, prefix, media;
  std::optional<std::string> layer, supports;

 private:
  friend class TreeParser;
  std::string write(bool isSource) const;
  void changed();

  std::string prelude_, source_;
  mutable std::string declarations_;  // not parsed yet
  mutable std::optional<InlineStyle> style_;
  FontFaceRule fontFace_;
  std::shared_ptr<const PropertyRule> property_;
  List rules_;
  RuleNode* parent_ = nullptr;
  bool isChanged_ = false;
  uint64_t changes_ = 0;
};

class SheetModel {
 public:
  // `original` may be null for an empty one.
  SheetModel(std::shared_ptr<const Stylesheet> original, UrlResolver resolve) : sheet_(std::move(original)), resolve_(std::move(resolve)) {}

  RuleNode& root() { return *tree(); }
  const std::shared_ptr<RuleNode>& tree();
  // An address in it as a whole one; empty if it is not valid.
  std::string resolve(std::string_view url) const { return resolve_ ? resolve_(url) : std::string(url); }
  void replace(const std::string& source);
  // What applies to the page.
  std::shared_ptr<const Stylesheet> sheet();

  std::string href;            // empty: none
  bool isReadable = true;      // not one of another origin
  bool isDisabled = false;
  std::optional<std::string> media;  // if a script has set it
  // Those that scripts have asked about, by address.
  std::map<std::string, std::shared_ptr<SheetModel>> imports;

 private:
  std::shared_ptr<const Stylesheet> sheet_;
  const UrlResolver resolve_;
  std::shared_ptr<RuleNode> root_;
  uint64_t changes_ = 0;  // up to where sheet_ is
};

}  // namespace twb::css
