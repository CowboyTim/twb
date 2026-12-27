#include "css/style_engine.h"

#include <algorithm>
#include <bit>
#include <limits>
#include <tuple>
#include <unordered_map>

#include "css/animator.h"
#include "css/parser.h"
#include "css/presentation.h"
#include "css/selector.h"
#include "css/serialize.h"
#include "css/ua_stylesheet.h"
#include "css/variables.h"

namespace twb::css {
namespace {

using dom::Element;

// Cascade levels of normal declarations, from weak to strong. After these two come
// the trees that have rules for an element, the outer ones being stronger, and
// within each its layers and the style attribute.
constexpr uint32_t kUaLevel = 0;
constexpr uint32_t kHintLevel = 1;
constexpr uint32_t kTreeShift = 20;
constexpr uint32_t kMaxLayer = (1u << kTreeShift) - 2;
constexpr uint32_t kHostTree = 1;  // the shadow tree of the element itself
constexpr uint32_t kOwnTree = 1024;  // slots are below, parts above
constexpr uint32_t kMaxTrees = 256;
constexpr uint32_t kAnimationLevel = std::numeric_limits<uint32_t>::max();
constexpr uint32_t kInlineLevel = (kOwnTree << kTreeShift) + kMaxLayer + 1;
constexpr uint32_t levelOf(uint32_t tree, uint32_t layer) { return (tree << kTreeShift) + std::min(layer, kMaxLayer); }

constexpr size_t kMaxInlineCacheBytes = size_t{4} << 20;
constexpr size_t kMaxResolvedCache = 4096;
constexpr size_t kMaxCustomCache = 16;

// ComputedStyle::internal. Elements share it with their parent if equal.
struct Internal {
  std::shared_ptr<const CustomProperties> custom;
  float rootFontSize = 16;
  BlockAlign blockAlign = BlockAlign::None;  // how to align block-level children
};

const Internal& internalOf(const ComputedStyle* style) {
  static const Internal kDefault;
  return style && style->internal ? *static_cast<const Internal*>(style->internal.get()) : kDefault;
}

struct Entry {
  const Selector* selector;
  const DeclarationBlock* block;
  uint32_t level;
  uint32_t order;
  std::array<uint32_t, 4> ancestors;
};

// Rules by a feature that the matched element must have.
struct RuleIndex {
  std::unordered_map<Atom, std::vector<Entry>> ids, classes, types;
  std::vector<Entry> others;

  // Chooses the most specific feature of the compound. For :is() and nested
  // rules that may be one for each alternative.
  bool addByFeature(const Compound& compound, const Entry& entry, bool quirks, int depth) {
    const SimpleSelector* best = nullptr;
    const auto rank = [](const SimpleSelector& s) {
      return s.kind == SimpleKind::Id ? 4 : s.kind == SimpleKind::Class ? 3
             : s.kind == SimpleKind::Type ? 2 : s.kind == SimpleKind::Is ? 1 : 0;
    };
    for (const SimpleSelector& s : compound.simples) {
      if (rank(s) > (best ? rank(*best) : 0)) best = &s;
    }
    if (!best) return false;
    const auto name = [&] { return quirks ? foldCase(best->name) : best->name; };
    switch (best->kind) {
      case SimpleKind::Id: ids[name()].push_back(entry); return true;
      case SimpleKind::Class: classes[name()].push_back(entry); return true;
      case SimpleKind::Type: types[best->lowerName].push_back(entry); return true;
      default: break;
    }
    constexpr size_t kMaxAlternatives = 16;
    if (depth > 2 || best->list->size() > kMaxAlternatives) return false;
    for (const Selector& s : *best->list) {
      if (!hasFeature(s.compounds[0], depth + 1)) return false;
    }
    for (const Selector& s : *best->list) addByFeature(s.compounds[0], entry, quirks, depth + 1);
    return true;
  }
  static bool hasFeature(const Compound& compound, int depth) {
    return std::any_of(compound.simples.begin(), compound.simples.end(), [&](const auto& s) {
      if (s.kind == SimpleKind::Is) {
        return depth <= 2 && s.list->size() <= 16 &&
               std::all_of(s.list->begin(), s.list->end(), [&](const Selector& inner) {
                 return hasFeature(inner.compounds[0], depth + 1);
               });
      }
      return s.kind == SimpleKind::Id || s.kind == SimpleKind::Class || s.kind == SimpleKind::Type;
    });
  }

  void add(const Entry& entry, bool quirks) {
    const Compound& subject = entry.selector->compounds[0];
    if (!hasFeature(subject, 0) || !addByFeature(subject, entry, quirks, 0)) {
      others.push_back(entry);
    }
  }
};

enum class Target { Element, Before, After, FileButton };

struct Index {
  bool quirks = false;
  bool usesHover = false;
  std::array<std::array<RuleIndex, 4>, 4> rules;  // by SubjectKind and Target

  const RuleIndex& of(SubjectKind kind, Target target) const { return rules[static_cast<size_t>(kind)][static_cast<size_t>(target)]; }
  void add(const Selector& s, const DeclarationBlock& block, uint32_t level, uint32_t order) {
    if (s.pseudo == PseudoTarget::Unknown) return;
    const size_t target = s.pseudo == PseudoTarget::Before ? 1 : s.pseudo == PseudoTarget::After ? 2 : s.pseudo == PseudoTarget::FileButton ? 3 : 0;
    const Entry entry{&s, &block, level, order, requiredAncestors(s, quirks)};
    usesHover = usesHover || s.usesHover;
    if (s.subject == SubjectKind::Host) {
      // A host has no features to find it by.
      rules[static_cast<size_t>(SubjectKind::Host)][target].others.push_back(entry);
      const auto& simples = s.compounds[0].simples;
      if (std::any_of(simples.begin(), simples.end(), [](const SimpleSelector& x) { return x.kind == SimpleKind::Host || x.kind == SimpleKind::HostContext; })) return;
      rules[static_cast<size_t>(SubjectKind::Normal)][target].add(entry, quirks);
    } else {
      rules[static_cast<size_t>(s.subject)][target].add(entry, quirks);
    }
  }
  struct Keyframes {
    std::shared_ptr<const KeyframesRule> rule;
    uint32_t level = 0;
  };
  std::unordered_map<std::string, Keyframes> keyframes;
  std::vector<std::shared_ptr<const FontFaceRule>> fontFaces;  // the strongest last
  struct Property {
    std::shared_ptr<const PropertyRule> rule;
    uint32_t level = 0;
  };
  std::unordered_map<Atom, Property> properties;
};

// The rules of the document or of a shadow tree.
struct Scope {
  struct Sheet {
    std::shared_ptr<const Stylesheet> sheet;
    std::string media;
    ImportConditions conditions;
  };
  std::vector<Sheet> sheets;

  // These are caches, which make no difference to the results. The index depends on
  // the document's mode, which may change after our creation.
  mutable std::unique_ptr<const Index> index;
  mutable std::vector<bool> mediaResults;  // that the index was built with

  explicit Scope(std::vector<AuthorSheet> list) {
    for (AuthorSheet& s : list) {
      Sheet sheet;
      sheet.sheet = std::move(s.sheet);
      sheet.conditions = ImportConditions::parse(tokenize(s.media).tokens);
      sheet.media = std::move(s.media);
      sheets.push_back(std::move(sheet));
    }
  }
  bool isFrom(const std::vector<AuthorSheet>& list) const {
    return std::equal(list.begin(), list.end(), sheets.begin(), sheets.end(),
                      [](const AuthorSheet& a, const Sheet& b) { return a.sheet == b.sheet && a.media == b.media; });
  }

  std::vector<bool> evaluateMedia(const Viewport& viewport) const {
    std::vector<bool> results;
    for (const Sheet& s : sheets) {
      results.push_back(s.conditions.supported && s.conditions.media.matches(viewport));
      for (const auto& c : s.sheet->rules().conditions)
        results.push_back(c.media.matches(viewport));
    }
    return results;
  }

  void mediaMayHaveChanged(const Viewport& viewport) {
    if (index && evaluateMedia(viewport) != mediaResults) index.reset();
  }

  const Index& currentIndex(bool quirks, const Viewport& viewport) const {
    if (!index || index->quirks != quirks) buildIndex(quirks, viewport);
    return *index;
  }
  void buildIndex(bool quirks, const Viewport& viewport) const;
};

struct Matched {
  const DeclarationBlock* block;
  uint32_t level, specificity, order;

  auto key() const { return std::tie(level, specificity, order); }
};

// A block in the order of the cascade.
struct Step {
  const DeclarationBlock* block;
  uint32_t level;
  bool important;
};

struct LayerTree {
  struct Node {
    Atom name;
    std::vector<size_t> children;
    uint32_t level = 0;
  };
  std::vector<Node> nodes{1};

  size_t child(size_t parent, const Atom& name) {
    for (const size_t c : nodes[parent].children) {
      if (nodes[c].name == name) return c;
    }
    return anonymous(parent, name);
  }
  size_t anonymous(size_t parent, const Atom& name = Atom()) {
    nodes.push_back({name, {}, 0});
    nodes[parent].children.push_back(nodes.size() - 1);
    return nodes.size() - 1;
  }
  size_t find(size_t parent, const LayerName& name) {
    if (name.empty()) return anonymous(parent);
    for (const Atom& part : name) parent = child(parent, part);
    return parent;
  }
  // A layer is stronger than the layers inside it. The nesting is bounded by
  // the parser.
  void assignLevels(size_t node, uint32_t& next) {
    for (const size_t c : nodes[node].children) assignLevels(c, next);
    nodes[node].level = next++;
  }
};

void Scope::buildIndex(bool quirks, const Viewport& viewport) const {
  auto out = std::make_unique<Index>();
  out->quirks = quirks;
  mediaResults = evaluateMedia(viewport);
  uint32_t order = 0;

  // The order of layers is only known once all sheets were seen.
  LayerTree tree;
  std::vector<std::vector<bool>> active(sheets.size());        // by condition
  std::vector<std::vector<size_t>> layerNodes(sheets.size());  // by layer
  std::vector<size_t> sheetNodes(sheets.size());
  size_t result = 0;
  for (size_t i = 0; i < sheets.size(); ++i) {
    const Stylesheet::Rules& rules = sheets[i].sheet->rules();
    const bool sheetActive = mediaResults[result++];
    for (const auto& c : rules.conditions) {
      const bool parent = c.parent == kNoIndex ? sheetActive : active[i][static_cast<size_t>(c.parent)];
      active[i].push_back(mediaResults[result++] && parent);
    }
    if (!sheetActive) continue;
    const auto& layer = sheets[i].conditions.layer;
    sheetNodes[i] = layer ? tree.find(0, *layer) : 0;
    for (const auto& l : rules.layers) {
      const bool visible = l.condition == kNoIndex || active[i][static_cast<size_t>(l.condition)];
      const size_t parent = l.parent == kNoIndex ? sheetNodes[i] : layerNodes[i][static_cast<size_t>(l.parent)];
      layerNodes[i].push_back(visible ? tree.find(parent, l.name) : 0);
    }
  }
  uint32_t level = 0;
  tree.assignLevels(0, level);

  std::vector<std::pair<uint32_t, std::shared_ptr<const FontFaceRule>>> fontFaces;
  result = 0;
  for (size_t i = 0; i < sheets.size(); ++i) {
    const Stylesheet::Rules& rules = sheets[i].sheet->rules();
    const bool sheetActive = mediaResults[result];
    result += 1 + rules.conditions.size();
    if (!sheetActive) continue;
    for (const StyleRule& r : rules.styles) {
      if (r.condition != kNoIndex && !active[i][static_cast<size_t>(r.condition)]) continue;
      const size_t node = r.layer == kNoIndex ? sheetNodes[i] : layerNodes[i][static_cast<size_t>(r.layer)];
      ++order;
      for (const Selector& s : *r.selectors) out->add(s, r.block, tree.nodes[node].level, order);
    }
    for (const auto& k : rules.keyframes) {
      if (k.condition != kNoIndex && !active[i][static_cast<size_t>(k.condition)]) continue;
      const size_t node = k.layer == kNoIndex ? sheetNodes[i] : layerNodes[i][static_cast<size_t>(k.layer)];
      Index::Keyframes& known = out->keyframes[k.rule->name];
      if (!known.rule || tree.nodes[node].level >= known.level) known = {k.rule, tree.nodes[node].level};
    }
    for (const auto& f : rules.fontFaces) {
      if (f.condition != kNoIndex && !active[i][static_cast<size_t>(f.condition)]) continue;
      const size_t node = f.layer == kNoIndex ? sheetNodes[i] : layerNodes[i][static_cast<size_t>(f.layer)];
      fontFaces.emplace_back(tree.nodes[node].level, f.rule);
    }
    for (const auto& p : rules.properties) {
      if (p.condition != kNoIndex && !active[i][static_cast<size_t>(p.condition)]) continue;
      const size_t node = p.layer == kNoIndex ? sheetNodes[i] : layerNodes[i][static_cast<size_t>(p.layer)];
      Index::Property& known = out->properties[p.rule->name];
      if (!known.rule || tree.nodes[node].level >= known.level) known = {p.rule, tree.nodes[node].level};
    }
  }
  std::stable_sort(fontFaces.begin(), fontFaces.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  for (auto& f : fontFaces) out->fontFaces.push_back(std::move(f.second));
  index = std::move(out);
}

struct PairHash {
  size_t operator()(const std::pair<const void*, const void*>& p) const {
    return std::hash<const void*>()(p.first) * 31 + std::hash<const void*>()(p.second);
  }
};

void blockify(Display& d) {
  switch (d) {
    case Display::None:
    case Display::Contents:
    case Display::Block:
    case Display::ListItem:
    case Display::FlowRoot:
    case Display::Flex:
    case Display::Grid:
    case Display::Table: return;
    case Display::InlineFlex: d = Display::Flex; return;
    case Display::InlineGrid: d = Display::Grid; return;
    case Display::InlineTable: d = Display::Table; return;
    default: d = Display::Block;
  }
}

bool isBlockLevel(Display d) {
  return d == Display::Block || d == Display::ListItem || d == Display::FlowRoot ||
         d == Display::Flex || d == Display::Grid || d == Display::Table;
}

bool isReplaced(const Element& e) {
  if (e.ns() != dom::Namespace::Html) return false;
  for (const std::string_view n :
       {"img", "br", "wbr", "canvas", "embed", "object", "audio", "iframe", "video", "input",
        "textarea", "select", "meter", "progress"}) {
    if (e.name() == n) return true;
  }
  return false;
}

}  // namespace

ComputedStyle ComputedStyle::inheritedFrom(const ComputedStyle& parent) {
  ComputedStyle s;
#define X(name, css, inherited) \
  if (inherited) copyProperty(Prop::name, parent, s);
  TWB_CSS_LONGHANDS(X)
#undef X
  // "currentcolor" is the initial value of these.
  s.border.top.color = s.border.right.color = s.border.bottom.color = s.border.left.color = s.color;
  s.textDecoration.color = s.color;
  s.internal = parent.internal;
  return s;
}

struct StyleEngine::Impl {
  Impl(const dom::Document& d, UrlResolver r) : document(d), resolve(std::move(r)) {}

  std::function<bool(const Element&)> mayUseStyle;
  Animator* animator = nullptr;

  const dom::Document& document;
  const UrlResolver resolve;
  Viewport viewport;
  Interaction interaction;
  std::shared_ptr<Scope> author = std::make_shared<Scope>(std::vector<AuthorSheet>());
  // Trees with the same sheets share them.
  std::unordered_map<const dom::DocumentFragment*, std::shared_ptr<Scope>> shadows;

  Registry::Map registered;  // by scripts

  // The rest are caches, which make no difference to the results.
  mutable Registry registry;
  mutable bool isRegistryOld = false;
  mutable std::unique_ptr<const Index> builtIn;
  mutable bool builtInHasScripts = false;
  mutable std::unordered_map<std::string, std::shared_ptr<const DeclarationBlock>> inlineStyles;
  mutable size_t inlineBytes = 0;

  // Declarations with var(), by the raw value and the custom properties.
  struct Resolved {
    std::shared_ptr<const RawValue> raw;  // these keep the key unique
    std::shared_ptr<const CustomProperties> custom;
    Wide wide = Wide::None;
    std::vector<Declaration> list;  // empty if invalid
  };
  mutable std::unordered_map<std::pair<const void*, const void*>, Resolved, PairHash> resolved;

  // The custom properties that recent elements declared, so that similar
  // elements share theirs.
  struct RecentCustom {
    std::shared_ptr<const CustomProperties> parent, result;
    std::vector<CustomDeclaration> declared;
    bool usesFont = false;
    float em = 0, rem = 0;
  };
  mutable std::vector<RecentCustom> recentCustom;
  mutable size_t nextRecent = 0;

  // Scratch space.
  mutable std::vector<Matched> matched;
  mutable std::vector<Step> steps;
  mutable std::vector<std::pair<const Declaration*, size_t>> customDeclarations;

  // ---- Index ----

  bool isQuirky() const { return document.quirksMode == dom::QuirksMode::Full; }

  const Index& builtInIndex() const {
    if (builtIn && builtIn->quirks == isQuirky() && builtInHasScripts == viewport.hasScripts) return *builtIn;
    auto out = std::make_unique<Index>();
    out->quirks = isQuirky();
    uint32_t order = 0;
    const auto add = [&](const Stylesheet::Rules& rules) {
      for (const StyleRule& r : rules.styles) {
        ++order;
        if (r.condition != kNoIndex && !rules.conditions[static_cast<size_t>(r.condition)].media.matches(viewport)) continue;
        for (const Selector& s : *r.selectors) out->add(s, r.block, kUaLevel, order);
      }
    };
    add(builtInRules());
    if (out->quirks) add(builtInQuirksRules());
    builtInHasScripts = viewport.hasScripts;
    builtIn = std::move(out);
    return *builtIn;
  }

  const Registry& currentRegistry() const {
    if (!isRegistryOld) return registry;
    isRegistryOld = false;
    // Those of shadow trees are for the whole document as well.
    Registry::Map all = registered;
    const auto add = [&](const dom::DocumentFragment* shadow) {
      const Index* const index = indexOf(shadow);
      if (!index) return;
      for (const auto& [name, p] : index->properties) all.emplace(name, p.rule);
    };
    add(nullptr);
    for (const auto& [shadow, scope] : shadows) add(shadow);
    if (all.empty() && registry.isEmpty()) return registry;
    LengthContext context;
    context.viewport = viewport;
    registry = Registry(std::move(all), context);
    recentCustom.clear();
    return registry;
  }

  // Null if the tree has no rules.
  const Index* indexOf(const dom::DocumentFragment* shadow) const {
    const Scope* scope = author.get();
    if (shadow) {
      const auto it = shadows.find(shadow);
      if (it == shadows.end()) return nullptr;
      scope = it->second.get();
    }
    return scope->sheets.empty() ? nullptr : &scope->currentIndex(isQuirky(), viewport);
  }

  // ---- Matching ----

  // Finds the rules for one element, in all trees that can have any.
  class Collector {
   public:
    Collector(const Impl& impl, const Element& e, Target target) : impl_(impl), e_(e), target_(target), quirks_(impl.isQuirky()) {
      context_.root = impl.document.documentElement();
      context_.quirks = quirks_;
      context_.interaction = impl.interaction;
      type_ = e.ns() == dom::Namespace::Html ? e.name() : foldCase(e.name());
      if (!e.id().empty()) id_ = quirks_ ? foldCase(e.id()) : e.id();
    }

    void run() {
      tryAll(impl_.builtInIndex(), SubjectKind::Normal, 0);
      const dom::DocumentFragment* const own = e_.shadowTree();
      context_.shadow = own;
      tryAll(own, SubjectKind::Normal, kOwnTree);
      if (!impl_.document.hasShadows()) return;
      if (const dom::DocumentFragment* shadow = e_.shadowRoot()) {
        context_.shadow = shadow;
        tryAll(shadow, SubjectKind::Host, kHostTree);
      }
      if (!own || !e_.isHtml("slot")) {
        uint32_t tree = kOwnTree - 1;
        for (const Element* slot = e_.assignedSlot(); slot && tree > kOwnTree - kMaxTrees; slot = slot->assignedSlot(), --tree) {
          context_.slot = slot;
          context_.shadow = slot->shadowTree();
          tryAll(context_.shadow, SubjectKind::Slotted, tree);
        }
      }
      if (own) parts(*own);
    }

   private:
    void parts(const dom::DocumentFragment& own) {
      const std::string* const attribute = e_.attribute("part");
      if (!attribute) return;
      std::vector<std::string> names;
      for (const std::string_view name : words(*attribute)) names.emplace_back(name);
      context_.partNames = &names;
      // ":host::part(x)" in the tree itself.
      context_.partHost = own.host();
      context_.shadow = &own;
      tryAll(&own, SubjectKind::Part, kOwnTree);
      uint32_t tree = kOwnTree + 1;
      for (const Element* host = own.host(); host && !names.empty() && tree < kOwnTree + kMaxTrees; ++tree) {
        context_.partHost = host;
        context_.shadow = host->shadowTree();
        tryAll(context_.shadow, SubjectKind::Part, tree);
        // Further out it goes by the names that the host has for it.
        const std::string* const exported = context_.shadow ? host->attribute("exportparts") : nullptr;
        if (!exported) return;
        std::vector<std::string> outer;
        for (size_t at = 0; at <= exported->size();) {
          const size_t end = std::min(exported->find(',', at), exported->size());
          const std::string_view pair = std::string_view(*exported).substr(at, end - at);
          const size_t colon = pair.find(':');
          const auto from = words(pair.substr(0, colon));
          const auto to = colon == std::string_view::npos ? from : words(pair.substr(colon + 1));
          if (from.size() == 1 && to.size() == 1 && std::find(names.begin(), names.end(), from[0]) != names.end()) outer.emplace_back(to[0]);
          at = end + 1;
        }
        names = std::move(outer);
        host = context_.shadow->host();
      }
    }
    static std::vector<std::string_view> words(std::string_view s) {
      std::vector<std::string_view> out;
      for (size_t at = 0; at < s.size();) {
        while (at < s.size() && dom::isHtmlSpace(s[at])) ++at;
        size_t end = at;
        while (end < s.size() && !dom::isHtmlSpace(s[end])) ++end;
        if (end > at) out.push_back(s.substr(at, end - at));
        at = end;
      }
      return out;
    }

    void tryAll(const dom::DocumentFragment* shadow, SubjectKind kind, uint32_t tree) {
      if (const Index* index = impl_.indexOf(shadow)) tryAll(*index, kind, tree);
    }
    void tryAll(const Index& index, SubjectKind kind, uint32_t tree) {
      const RuleIndex& rules = index.of(kind, target_);
      const auto tryBucket = [&](const auto& map, const Atom& name) {
        if (map.empty()) return;
        if (const auto it = map.find(name); it != map.end()) tryEntries(it->second, tree);
      };
      if (!id_.empty()) tryBucket(rules.ids, id_);
      for (const Atom& c : e_.classes()) tryBucket(rules.classes, quirks_ ? foldCase(c) : c);
      tryBucket(rules.types, type_);
      tryEntries(rules.others, tree);
    }
    void tryEntries(const std::vector<Entry>& entries, uint32_t tree) {
      for (const Entry& entry : entries) {
        if (entry.ancestors[0]) {
          if (!filterBuilt_) filter_.build(e_, quirks_);
          filterBuilt_ = true;
          if (!std::all_of(entry.ancestors.begin(), entry.ancestors.end(), [&](uint32_t h) { return h == 0 || filter_.mayContain(h); })) continue;
        }
        if (matches(*entry.selector, e_, context_)) {
          impl_.matched.push_back({entry.block, tree ? levelOf(tree, entry.level) : kUaLevel, entry.selector->specificity, entry.order});
        }
      }
    }

    const Impl& impl_;
    const Element& e_;
    const Target target_;
    const bool quirks_;
    MatchContext context_;
    Atom type_, id_;
    AncestorFilter filter_;
    bool filterBuilt_ = false;
  };

  void collect(const Element& e, Target target) const {
    matched.clear();
    Collector(*this, e, target).run();
    std::sort(matched.begin(), matched.end(),
              [](const Matched& a, const Matched& b) { return a.key() < b.key(); });
  }

  // The rule with this name that an element means, looking outwards from its tree.
  std::shared_ptr<const KeyframesRule> keyframes(const Element& e, const std::string& name) const {
    std::shared_ptr<const KeyframesRule> found;
    const auto lookIn = [&](const dom::DocumentFragment* shadow) {
      const Index* const index = indexOf(shadow);
      if (!index) return false;
      if (const auto it = index->keyframes.find(name); it != index->keyframes.end()) found = it->second.rule;
      return found != nullptr;
    };
    for (const Element* at = &e; at;) {
      const dom::DocumentFragment* const shadow = at->shadowTree();
      if (lookIn(shadow)) return found;
      at = shadow ? shadow->host() : nullptr;
    }
    if (e.shadowRoot() && lookIn(e.shadowRoot())) return found;
    for (const Element* slot = e.assignedSlot(); slot; slot = slot->assignedSlot()) {
      if (lookIn(slot->shadowTree())) return found;
    }
    return nullptr;
  }

  std::shared_ptr<const DeclarationBlock> inlineStyle(const Element& e) const {
    const std::string* text = e.attribute("style");
    if (!text || text->empty() || (mayUseStyle && !mayUseStyle(e))) return nullptr;
    if (const auto it = inlineStyles.find(*text); it != inlineStyles.end()) return it->second;
    auto block = parseInlineStyle(*text, resolve);
    // The parsed form is several times larger than the text.
    if (inlineBytes + text->size() > kMaxInlineCacheBytes / 8) {
      inlineStyles.clear();
      inlineBytes = 0;
    }
    if (text->size() < kMaxInlineCacheBytes / 64) {
      inlineBytes += text->size();
      inlineStyles.emplace(*text, block);
    }
    return block;
  }

  // Lists the blocks from strongest to weakest.
  void orderSteps(const DeclarationBlock* inlineBlock, const DeclarationBlock* hints) const {
    steps.clear();
    const bool anyImportant =
        (inlineBlock && inlineBlock->hasImportant) ||
        std::any_of(matched.begin(), matched.end(), [](auto& m) { return m.block->hasImportant; });
    if (anyImportant) {
      // Among important declarations, the built-in ones, then the inner trees and
      // then the first layers win.
      const auto add = [&](size_t begin, size_t end) {
        for (size_t i = end; i-- > begin;) {
          if (matched[i].block->hasImportant) {
            steps.push_back({matched[i].block, matched[i].level, true});
          }
        }
      };
      size_t i = 0;
      while (i < matched.size() && matched[i].level == kUaLevel) ++i;
      add(0, i);
      bool inlineAdded = !inlineBlock || !inlineBlock->hasImportant;
      const auto addInline = [&] {
        if (!inlineAdded) steps.push_back({inlineBlock, kInlineLevel, true});
        inlineAdded = true;
      };
      while (i < matched.size()) {
        const size_t begin = i;
        if (matched[i].level >= levelOf(kOwnTree, 0)) addInline();
        while (i < matched.size() && matched[i].level == matched[begin].level) ++i;
        add(begin, i);
      }
      addInline();
    }
    bool inlineAdded = !inlineBlock || !inlineBlock->hasNormal;
    const auto addInline = [&] {
      if (!inlineAdded) steps.push_back({inlineBlock, kInlineLevel, false});
      inlineAdded = true;
    };
    bool hintsAdded = !hints || !hints->hasNormal;
    for (size_t i = matched.size(); i-- > 0;) {
      if (matched[i].level < kInlineLevel) addInline();
      if (!hintsAdded && matched[i].level < kHintLevel) {
        steps.push_back({hints, kHintLevel, false});
        hintsAdded = true;
      }
      if (matched[i].block->hasNormal) steps.push_back({matched[i].block, matched[i].level, false});
    }
    addInline();
    if (!hintsAdded) steps.push_back({hints, kHintLevel, false});
  }

  // ---- Cascade ----

  // Values that do not come from declarations.
  struct Given {
    const ComputedStyle* style;
    const std::vector<Animated>* props;
    bool isOnlyCustom = false;
  };

  bool applies(const Declaration& d, const Step& step) const {
    return d.important == step.important && (!d.quirk || isQuirky());
  }

  // The declaration that is next in the cascade after `revert` or
  // `revert-layer` in a step.
  template <typename Predicate>
  std::pair<const Declaration*, size_t> rollBack(size_t from, Wide wide,
                                                 const Predicate& isSameProperty) const {
    const uint32_t level = steps[from].level;
    if (wide == Wide::Revert && level == kUaLevel) return {nullptr, 0};
    for (size_t i = from + 1; i < steps.size(); ++i) {
      if (steps[i].level == level || (wide == Wide::Revert && steps[i].level != kUaLevel)) continue;
      const auto& list = steps[i].block->list;
      for (auto d = list.rbegin(); d != list.rend(); ++d) {
        if (applies(*d, steps[i]) && isSameProperty(*d)) return {&*d, i};
      }
    }
    return {nullptr, 0};
  }

  std::shared_ptr<const CustomProperties> cascadeCustom(
      const std::shared_ptr<const CustomProperties>& parent, const LengthContext& lengths, bool& usesFont, const Given* given) const {
    const CustomContext context{currentRegistry(), lengths};
    // Sorted by name, with the strongest declaration first.
    std::stable_sort(customDeclarations.begin(), customDeclarations.end(),
                     [](const auto& a, const auto& b) {
                       return std::less<>()(&a.first->raw->name.str(), &b.first->raw->name.str());
                     });
    std::vector<CustomDeclaration> declared;
    const Atom* last = nullptr;
    for (auto [d, step] : customDeclarations) {
      const Atom& name = d->raw->name;
      if (last && *last == name) continue;
      last = &name;
      while (d && (d->wide == Wide::Revert || d->wide == Wide::RevertLayer)) {
        std::tie(d, step) = rollBack(step, d->wide, [&](const Declaration& o) {
          return o.prop == Prop::Custom && o.raw->name == name;
        });
      }
      if (!d || d->wide == Wide::Unset) continue;
      if (d->wide == Wide::Inherit) {
        const PropertyRule* const rule = context.registry.find(name);
        if (rule && !rule->inherits) declared.push_back({name, nullptr, true});
        continue;
      }
      declared.push_back({name, d->wide == Wide::Initial ? nullptr : d->raw});
    }
    if (given) {
      for (const Animated& a : *given->props) {
        if (a.prop != Prop::Custom) continue;
        std::erase_if(declared, [&](const CustomDeclaration& d) { return d.name == a.name; });
        declared.push_back({a.name, nullptr, false, customValue(*given->style, a.name)});
      }
    }
    if (declared.empty()) return CustomProperties::inheritedFrom(parent ? parent : context.registry.initial());
    for (const RecentCustom& r : recentCustom) {
      if (r.parent != parent || r.declared != declared || (r.usesFont && (r.em != lengths.em || r.rem != lengths.rem))) continue;
      usesFont = r.usesFont;
      return r.result;
    }
    auto result = computeCustomProperties(parent, declared, context, usesFont);
    RecentCustom recent{parent, result, std::move(declared), usesFont, lengths.em, lengths.rem};
    if (recentCustom.size() < kMaxCustomCache) {
      recentCustom.push_back(std::move(recent));
    } else {
      recentCustom[nextRecent++ % kMaxCustomCache] = std::move(recent);
    }
    return result;
  }

  const Resolved& resolveRaw(const std::shared_ptr<const RawValue>& raw,
                             const std::shared_ptr<const CustomProperties>& custom) const {
    const std::pair<const void*, const void*> key(raw.get(), custom.get());
    if (const auto it = resolved.find(key); it != resolved.end()) return it->second;
    if (resolved.size() >= kMaxResolvedCache) resolved.clear();
    Resolved r;
    r.raw = raw;
    r.custom = custom;
    TokenList tokens;
    if (substitute(raw->list, custom.get(), tokens)) {
      r.wide = wideKeyword(tokens.tokens);
      ParseContext context;  // URLs were resolved before
      if (r.wide == Wide::None) parseValue(raw->property, tokens.tokens, context, r.list);
    }
    return resolved.emplace(key, std::move(r)).first->second;
  }

  // Computes the style from `steps`.
  ComputedStyle cascade(const Element& e, const ComputedStyle* parent, bool hasDirection,
                        bool& hasContent, const Given* given = nullptr) const {
    ComputedStyle style = ComputedStyle::inheritedFrom(parent ? *parent : initialStyle());
    const Internal& inherited = internalOf(parent);

    ComputeContext context;
    context.parent = parent;
    context.element = &e;
    context.lengths.viewport = viewport;
    context.lengths.em = style.fontSize;
    context.lengths.rem = inherited.rootFontSize;
    context.blockAlign = inherited.blockAlign;

    // Which declaration wins, for each longhand.
    struct Winner {
      const Declaration* declaration;
      size_t step;
    };
    std::array<Winner, kPhysicalCount> winners;
    std::array<uint64_t, (kPhysicalCount + 63) / 64> decided{};
    const auto isDecided = [&](size_t i) { return decided[i / 64] >> (i % 64) & 1; };
    customDeclarations.clear();

    std::shared_ptr<const CustomProperties> custom =
        CustomProperties::inheritedFrom(parent && parent->internal ? inherited.custom : currentRegistry().initial());
    bool customUsesFont = false;
    const auto compute = [&](Prop prop) {
      Winner w = winners[static_cast<size_t>(prop)];
      const auto same = [&](const Declaration& d) {
        return d.prop != Prop::Custom && toPhysical(d.prop, style.direction) == prop;
      };
      Wide wide = Wide::Unset;
      while (w.declaration) {
        const Declaration& d = *w.declaration;
        const Value* value = &d.value;
        wide = d.wide;
        if (d.raw) {
          const Resolved& r = resolveRaw(d.raw, custom);
          wide = r.wide;
          if (wide == Wide::None) {
            const auto it = std::find_if(r.list.begin(), r.list.end(),
                                         [&](const Declaration& x) { return x.prop == d.prop; });
            if (it == r.list.end()) {
              wide = Wide::Unset;  // invalid at computed value time
            } else {
              value = &it->value;
            }
          }
        }
        if (wide == Wide::None) return applyValue(prop, *value, context, style);
        if (wide != Wide::Revert && wide != Wide::RevertLayer) break;
        const auto [next, step] = rollBack(w.step, wide, same);
        w = {next, step};
        wide = Wide::Unset;
      }
      if (wide == Wide::Unset) wide = isInherited(prop) ? Wide::Inherit : Wide::Initial;
      if (prop == Prop::Content) context.hasContent = false;
      if (wide == Wide::Initial) return applyInitial(prop, context, style);
      // Inherited properties already have the parent's value.
      if (!isInherited(prop)) copyProperty(prop, parent ? *parent : initialStyle(), style);
    };

    // Logical properties can only be mapped once the direction is known.
    if (hasDirection) {
      constexpr auto kDirection = static_cast<size_t>(Prop::Direction);
      for (size_t i = 0; i < steps.size() && !isDecided(kDirection); ++i) {
        const auto& list = steps[i].block->list;
        for (auto d = list.rbegin(); d != list.rend(); ++d) {
          if (d->prop != Prop::Direction || !applies(*d, steps[i])) continue;
          winners[kDirection] = {&*d, i};
          decided[0] |= 1;
          break;
        }
      }
    }
    // var() in the direction itself needs the custom properties first.
    for (size_t i = 0; i < steps.size(); ++i) {
      for (const Declaration& d : steps[i].block->list) {
        if (d.prop == Prop::Custom && applies(d, steps[i])) customDeclarations.push_back({&d, i});
      }
    }
    const bool hasCustoms = given && std::any_of(given->props->begin(), given->props->end(), [](const Animated& a) { return a.prop == Prop::Custom; });
    if (!customDeclarations.empty() || hasCustoms) {
      // Within a block, later declarations are stronger.
      sortCustomWithinSteps();
      custom = cascadeCustom(inherited.custom, context.lengths, customUsesFont, given);
    }
    if (isDecided(static_cast<size_t>(Prop::Direction))) compute(Prop::Direction);

    for (size_t i = 0; i < steps.size(); ++i) {
      const auto& list = steps[i].block->list;
      for (auto d = list.rbegin(); d != list.rend(); ++d) {
        if (d->prop == Prop::Custom || !applies(*d, steps[i])) continue;
        const auto p = static_cast<size_t>(toPhysical(d->prop, style.direction));
        if (isDecided(p)) continue;
        decided[p / 64] |= uint64_t{1} << (p % 64);
        winners[p] = {&*d, i};
      }
    }
    decided[0] &= ~uint64_t{1};  // the direction is done
    std::array<bool, kPhysicalCount> isGiven{};
    if (given && !given->isOnlyCustom) {
      for (const Animated& a : *given->props) {
        if (a.prop == Prop::Custom) continue;
        const auto i = static_cast<size_t>(a.prop);
        isGiven[i] = true;
        decided[i / 64] |= uint64_t{1} << (i % 64);
      }
    }

    // Until a declaration says otherwise. Borders without style vanish below.
    const Value mediumWidth = Value::numeric(3, Unit::Px);
    for (const Prop p : longhandsOf(Prop::BorderWidth)) applyValue(p, mediumWidth, context, style);

    const auto settle = [&](Prop p) {
      if (isGiven[static_cast<size_t>(p)]) return copyProperty(p, *given->style, style);
      compute(p);
    };
    const auto computeIfDeclared = [&](Prop p) {
      const auto i = static_cast<size_t>(p);
      if (!isDecided(i)) return;
      decided[i / 64] &= ~(uint64_t{1} << (i % 64));
      settle(p);
    };
    computeIfDeclared(Prop::FontFamily);
    adjustForMonospace(parent, style);
    context.lengths.em = style.fontSize;
    computeIfDeclared(Prop::FontSize);
    context.lengths.em = style.fontSize;
    if (!parent) context.lengths.rem = style.fontSize;
    if (customUsesFont) custom = cascadeCustom(inherited.custom, context.lengths, customUsesFont, given);
    computeIfDeclared(Prop::Color);
    style.border.top.color = style.border.right.color = style.border.bottom.color =
        style.border.left.color = style.textDecoration.color = style.color;
    for (size_t word = 0; word < decided.size(); ++word) {
      for (uint64_t bits = decided[word]; bits; bits &= bits - 1) {
        settle(static_cast<Prop>(word * 64 + static_cast<size_t>(std::countr_zero(bits))));
      }
    }
    hasContent = context.hasContent;

    if (!parent || !parent->internal || custom != inherited.custom ||
        context.blockAlign != inherited.blockAlign) {
      auto internal = std::make_shared<Internal>();
      internal->custom = std::move(custom);
      internal->rootFontSize = parent ? inherited.rootFontSize : style.fontSize;
      internal->blockAlign = context.blockAlign;
      style.internal = std::move(internal);
    }
    fixUp(e, parent, inherited.blockAlign, style);
    return style;
  }

  // What animations make of the style that was just computed from `steps`.
  ComputedStyle animated(const Element& e, std::optional<PseudoElement> pseudo, const ComputedStyle* parent,
                         ComputedStyle style, bool& hasContent) const {
    if (!animator || (animator->isEmpty() && !Animator::concerns(style))) return style;
    class Again final : public Cascade {
     public:
      Again(const Impl& impl, const Element& e, const ComputedStyle* parent, bool& hasContent)
          : impl_(impl), e_(e), parent_(parent), hasContent_(hasContent) {}

      ComputedStyle with(const DeclarationBlock& extra, const ComputedStyle& values, const std::vector<Animated>& props) const override {
        const Given given{&values, &props, true};
        const auto at = std::find_if(impl_.steps.begin(), impl_.steps.end(), [](const Step& s) { return !s.important; }) - impl_.steps.begin();
        impl_.steps.insert(impl_.steps.begin() + at, {&extra, kAnimationLevel, false});
        bool unused = false;
        ComputedStyle out = impl_.cascade(e_, parent_, true, unused, &given);
        impl_.steps.erase(impl_.steps.begin() + at);
        return out;
      }
      const PropertyRule* registration(const Atom& name) const override { return impl_.currentRegistry().find(name); }
      const Registry& registry() const override { return impl_.currentRegistry(); }
      ComputedStyle over(const ComputedStyle& values, const std::vector<Animated>& props) const override {
        const Given given{&values, &props};
        return impl_.cascade(e_, parent_, true, hasContent_, &given);
      }
      std::shared_ptr<const KeyframesRule> keyframes(const std::string& name) const override {
        return impl_.keyframes(e_, name);
      }

     private:
      const Impl& impl_;
      const Element& e_;
      const ComputedStyle* parent_;
      bool& hasContent_;
    };
    return animator->apply(e, pseudo, std::move(style), Again(*this, e, parent, hasContent));
  }

  void sortCustomWithinSteps() const {
    auto it = customDeclarations.begin();
    while (it != customDeclarations.end()) {
      const auto end = std::find_if(it, customDeclarations.end(),
                                    [&](const auto& x) { return x.second != it->second; });
      std::reverse(it, end);
      it = end;
    }
  }

  static void applyInitial(Prop prop, ComputeContext& context, ComputedStyle& style) {
    switch (prop) {
      case Prop::FontSize: {
        constexpr uint8_t kMedium = 3;  // smaller for monospace fonts
        return applyValue(prop, Value::ofKeyword(kMedium), context, style);
      }
      case Prop::BorderTopWidth:
      case Prop::BorderRightWidth:
      case Prop::BorderBottomWidth:
      case Prop::BorderLeftWidth:
        return applyValue(prop, Value::numeric(3, Unit::Px), context, style);
      case Prop::BorderTopColor:
      case Prop::BorderRightColor:
      case Prop::BorderBottomColor:
      case Prop::BorderLeftColor:
      case Prop::TextDecorationColor: {
        Value current;
        current.kind = Value::Kind::CurrentColor;
        return applyValue(prop, current, context, style);
      }
      case Prop::TextAlign: context.blockAlign = BlockAlign::None; break;
      default: break;
    }
    copyProperty(prop, initialStyle(), style);
  }

  // Changing between the generic monospace font and others scales the
  // inherited size, as the default size of that font is smaller.
  static void adjustForMonospace(const ComputedStyle* parent, ComputedStyle& style) {
    const auto monospace = [](const ComputedStyle& s) {
      return s.fontFamilies.size() == 1 && s.fontFamilies[0] == "monospace";
    };
    const bool before = parent && monospace(*parent), after = monospace(style);
    if (before == after) return;
    style.fontSize = after ? style.fontSize * 13 / 16 : style.fontSize * 16 / 13;
  }

  static void fixUp(const Element& e, const ComputedStyle* parent, BlockAlign align,
                    ComputedStyle& style) {
    for (BorderSide* side :
         {&style.border.top, &style.border.right, &style.border.bottom, &style.border.left}) {
      if (side->style == BorderStyle::None || side->style == BorderStyle::Hidden) side->width = 0;
    }

    const auto scrolls = [](Overflow o) { return o != Overflow::Visible && o != Overflow::Clip; };
    if (scrolls(style.overflowX) != scrolls(style.overflowY)) {
      Overflow& other = scrolls(style.overflowX) ? style.overflowY : style.overflowX;
      other = other == Overflow::Visible ? Overflow::Auto : Overflow::Hidden;
    }

    if (style.display == Display::Contents && isReplaced(e)) style.display = Display::None;
    const bool outOfFlow =
        style.position == Position::Absolute || style.position == Position::Fixed;
    if (outOfFlow) style.floating = Float::None;
    const bool isItem = parent && (isFlex(parent->display) || isGrid(parent->display) || parent->hasItems);
    style.hasItems = isItem && style.display == Display::Contents;
    if (outOfFlow || style.floating != Float::None || isItem || !parent) blockify(style.display);
    if (!parent && style.display == Display::Contents) style.display = Display::Block;
    // "auto" means something only for the items of such containers, and where it
    // keeps content from being cut off by an aspect ratio.
    for (Length* l : {&style.minWidth, &style.minHeight}) {
      if (l->isAuto && l->intrinsic == Intrinsic::None && !isItem && style.aspectRatio <= 0) *l = {};
    }

    // <center> and align="center" also move blocks that are not as wide as
    // their container.
    const auto isZero = [](const Length& l) { return l == Length{}; };
    if (parent && align != BlockAlign::None && !outOfFlow && style.floating == Float::None &&
        isBlockLevel(style.display) && isZero(style.margin.left) && isZero(style.margin.right)) {
      if (align != BlockAlign::Left) style.margin.left = Length::automatic();
      if (align != BlockAlign::Right) style.margin.right = Length::automatic();
    }
  }
};

StyleEngine::StyleEngine(const dom::Document& document, UrlResolver resolve)
    : impl_(std::make_unique<Impl>(document, std::move(resolve))) {}
StyleEngine::~StyleEngine() = default;

void StyleEngine::setViewport(const Viewport& viewport) {
  if (viewport.width != impl_->viewport.width || viewport.height != impl_->viewport.height) impl_->isRegistryOld = true;
  impl_->viewport = viewport;
  impl_->author->mediaMayHaveChanged(viewport);
  for (const auto& [shadow, scope] : impl_->shadows) scope->mediaMayHaveChanged(viewport);
}

void StyleEngine::setStyleFilter(std::function<bool(const Element&)> mayUse) { impl_->mayUseStyle = std::move(mayUse); }

void StyleEngine::setAnimator(Animator* animator) { impl_->animator = animator; }

void StyleEngine::setInteraction(const Interaction& interaction) {
  impl_->interaction = interaction;
}

std::shared_ptr<const TokenList> customValue(const ComputedStyle& style, const Atom& name) {
  const auto& custom = internalOf(&style).custom;
  return custom ? custom->share(name) : nullptr;
}
void setCustomValue(ComputedStyle& style, const Atom& name, std::shared_ptr<const TokenList> value) {
  auto internal = std::make_shared<Internal>(internalOf(&style));
  internal->custom = CustomProperties::extend(std::move(internal->custom), {{name, std::move(value)}});
  style.internal = std::move(internal);
}
bool hasSameCustoms(const ComputedStyle& a, const ComputedStyle& b) { return internalOf(&a).custom == internalOf(&b).custom; }

std::string customProperty(const ComputedStyle& style, std::string_view name) {
  const auto& custom = internalOf(&style).custom;
  const TokenList* const value = custom ? custom->find(Atom(name)) : nullptr;
  return value ? serializeTokens(trimSpace(value->tokens)) : "";
}

void StyleEngine::setAuthorSheets(std::vector<AuthorSheet> sheets) {
  std::erase_if(sheets, [](const AuthorSheet& s) { return !s.sheet; });
  impl_->resolved.clear();
  impl_->recentCustom.clear();
  impl_->isRegistryOld = true;
  if (!impl_->author->isFrom(sheets)) impl_->author = std::make_shared<Scope>(std::move(sheets));
}

void StyleEngine::setShadowSheets(ShadowSheets sheets) {
  // By the first sheet, which is nearly always enough.
  std::unordered_multimap<const Stylesheet*, std::shared_ptr<Scope>> known;
  for (const auto& [shadow, scope] : impl_->shadows) {
    const auto range = known.equal_range(scope->sheets[0].sheet.get());
    if (std::none_of(range.first, range.second, [&](const auto& k) { return k.second == scope; })) known.emplace(scope->sheets[0].sheet.get(), scope);
  }
  impl_->shadows.clear();
  impl_->isRegistryOld = true;
  for (auto& [shadow, list] : sheets) {
    std::erase_if(list, [](const AuthorSheet& s) { return !s.sheet; });
    if (list.empty()) continue;
    const Stylesheet* const first = list[0].sheet.get();
    const auto range = known.equal_range(first);
    const auto it = std::find_if(range.first, range.second, [&](const auto& k) { return k.second->isFrom(list); });
    std::shared_ptr<Scope> scope = it != range.second ? it->second : std::make_shared<Scope>(std::move(list));
    if (it == range.second) known.emplace(first, scope);
    impl_->shadows.emplace(shadow, std::move(scope));
  }
}

bool StyleEngine::registerProperty(std::shared_ptr<const PropertyRule> rule) {
  const Atom name = rule->name;
  if (!impl_->registered.emplace(name, std::move(rule)).second) return false;
  impl_->isRegistryOld = true;
  return true;
}

std::vector<std::shared_ptr<const FontFaceRule>> StyleEngine::fontFaces() const {
  const Index* const index = impl_->indexOf(nullptr);
  return index ? index->fontFaces : std::vector<std::shared_ptr<const FontFaceRule>>();
}

ComputedStyle StyleEngine::styleFor(const Element& element, const ComputedStyle* parent) const {
  impl_->collect(element, Target::Element);
  const auto inlineBlock = impl_->inlineStyle(element);
  DeclarationBlock hints;
  addPresentationalHints(element, impl_->resolve, hints);
  impl_->orderSteps(inlineBlock.get(), &hints);
  const bool hasDirection =
      std::any_of(impl_->steps.begin(), impl_->steps.end(),
                  [](const Step& s) { return s.block->hasDirection; });
  bool hasContent = false;
  ComputedStyle style = impl_->cascade(element, parent, hasDirection, hasContent);
  style = impl_->animated(element, std::nullopt, parent, std::move(style), hasContent);
  style.content.clear();  // has no effect on elements
  style.contentInserts = nullptr;
  return style;
}

std::optional<ComputedStyle> StyleEngine::styleForPseudo(const Element& element,
                                                         PseudoElement pseudo,
                                                         const ComputedStyle& style) const {
  impl_->collect(element, pseudo == PseudoElement::Before ? Target::Before : pseudo == PseudoElement::After ? Target::After : Target::FileButton);
  if (impl_->matched.empty()) return std::nullopt;
  impl_->orderSteps(nullptr, nullptr);
  const bool hasDirection =
      std::any_of(impl_->steps.begin(), impl_->steps.end(),
                  [](const Step& s) { return s.block->hasDirection; });
  bool hasContent = false;
  ComputedStyle out = impl_->cascade(element, &style, hasDirection, hasContent);
  // This one has what it shows from elsewhere.
  hasContent |= pseudo == PseudoElement::FileButton;
  if (hasContent && out.display != Display::None) out = impl_->animated(element, pseudo, &style, std::move(out), hasContent);
  if (!hasContent || out.display == Display::None) return std::nullopt;
  return out;
}

std::string_view nameOf(PseudoElement e) {
  return e == PseudoElement::Before ? "::before" : e == PseudoElement::After ? "::after" : "::file-selector-button";
}

bool StyleEngine::dependsOnHover() const {
  const auto uses = [&](const dom::DocumentFragment* shadow) {
    const Index* const index = impl_->indexOf(shadow);
    return index && index->usesHover;
  };
  return impl_->builtInIndex().usesHover || uses(nullptr) ||
         std::any_of(impl_->shadows.begin(), impl_->shadows.end(), [&](const auto& s) { return uses(s.first); });
}

bool StyleEngine::matchesMedia(std::string_view query) const {
  const TokenList tokens = tokenize(query);
  const ImportConditions conditions = ImportConditions::parse(tokens.tokens);
  return conditions.supported && conditions.media.matches(impl_->viewport);
}

}  // namespace twb::css
