#include <unicode/brkiter.h>
#include <unicode/coll.h>
#include <unicode/dtptngen.h>
#include <unicode/listformatter.h>
#include <unicode/localpointer.h>
#include <unicode/locdspnm.h>
#include <unicode/ucurr.h>
#include <unicode/uloc.h>
#include <unicode/ulistformatter.h>

#include <algorithm>

#include "js/builtins/intl.h"

// Everything about texts: comparing, listing, naming and dividing them.
namespace twb::js::intl {
namespace {

Thrown failed(VM& vm) { return vm.throwRangeError("this is not possible in this language"); }

// ---- Collator ----

class Collator final : public IntlObject {
 public:
  static constexpr Kind kKind = Kind::Collator;
  static constexpr const char* kName = "Collator";
  explicit Collator(Shape* shape) : IntlObject(shape, kKind) {}
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visit(bound);
  }
  std::unique_ptr<icu::Collator> collator;
  std::string locale, usage, sensitivity, collation, caseFirst;
  bool isNumeric = false, ignoresPunctuation = false;
  NativeFunction* bound = nullptr;
};

std::vector<std::string> collationsFor(const std::string& locale) {
  UErrorCode status = U_ZERO_ERROR;
  std::vector<std::string> out = {""};
  const icu::LocalPointer<icu::StringEnumeration> list(icu::Collator::getKeywordValuesForLocale("collation", toIcu(locale), false, status));
  while (const char* s = U_SUCCESS(status) ? list->next(nullptr, status) : nullptr) {
    const char* const name = uloc_toUnicodeLocaleType("co", s);
    if (const std::string known = name ? name : s; known != "standard" && known != "search") out.push_back(known);
  }
  return out;
}

Collator* makeCollator(VM& vm, Shape* shape, Value locales, Value options) {
  std::vector<std::string> requested;
  TRY_VOID(readLocales(vm, locales, requested));
  TRY(Object* o, optionsFrom(vm, options, true));
  TRY(const auto usage, textOption(vm, o, "usage", {"sort", "search"}, "sort"));
  TRY_VOID(readMatcher(vm, o));
  TRY(const auto collation, typeOption(vm, o, "collation"));
  TRY(const auto isNumeric, flagOption(vm, o, "numeric"));
  TRY(const auto caseFirst, textOption(vm, o, "caseFirst", {"upper", "lower", "false"}));
  std::vector<Extension> extensions = {
      {"co", collation, collationsFor},
      {"kf", caseFirst, [](const std::string&) { return std::vector<std::string>{"false", "lower", "upper"}; }},
      {"kn", isNumeric ? std::optional<std::string>(*isNumeric ? "true" : "false") : std::nullopt, [](const std::string&) { return std::vector<std::string>{"false", "true"}; }}};
  const Resolved r = resolveLocale(requested, extensions);
  TRY(const auto sensitivity, textOption(vm, o, "sensitivity", {"base", "accent", "case", "variant"}, "variant"));
  TRY(const auto ignores, flagOption(vm, o, "ignorePunctuation"));

  auto* const c = vm.heap().make<Collator>(shape);
  c->locale = r.locale;
  c->usage = *usage;
  c->sensitivity = *sensitivity;
  c->collation = extensions[0].value;
  c->caseFirst = extensions[1].value;
  c->isNumeric = extensions[2].value == "true";
  UErrorCode status = U_ZERO_ERROR;
  icu::Locale l = toIcu(r.data);
  if (*usage == "search") {
    l.setUnicodeKeywordValue("co", "search", status);
  } else if (!c->collation.empty()) {
    l.setUnicodeKeywordValue("co", c->collation, status);
  }
  c->collator.reset(icu::Collator::createInstance(l, status));
  if (U_FAILURE(status) || !c->collator) return failed(vm);
  icu::Collator& i = *c->collator;
  i.setAttribute(UCOL_NORMALIZATION_MODE, UCOL_ON, status);
  if (c->isNumeric) i.setAttribute(UCOL_NUMERIC_COLLATION, UCOL_ON, status);
  if (c->caseFirst != "false") i.setAttribute(UCOL_CASE_FIRST, c->caseFirst == "upper" ? UCOL_UPPER_FIRST : UCOL_LOWER_FIRST, status);
  if (*sensitivity == "variant") {
    i.setStrength(icu::Collator::TERTIARY);
  } else {
    i.setStrength(*sensitivity == "accent" ? icu::Collator::SECONDARY : icu::Collator::PRIMARY);
    if (*sensitivity == "case") i.setAttribute(UCOL_CASE_LEVEL, UCOL_ON, status);
  }
  if (ignores) i.setAttribute(UCOL_ALTERNATE_HANDLING, *ignores ? UCOL_SHIFTED : UCOL_NON_IGNORABLE, status);
  c->ignoresPunctuation = i.getAttribute(UCOL_ALTERNATE_HANDLING, status) == UCOL_SHIFTED;
  return c;
}

Value compareTexts(VM& vm, const Collator& c, Value a, Value b) {
  TRY(const String* x, toString(vm, a));
  TRY(const String* y, toString(vm, b));
  UErrorCode status = U_ZERO_ERROR;
  return static_cast<int32_t>(c.collator->compare(fromJs(x), fromJs(y), status));
}

void setupCollator(VM& v, Object* intl) {
  defineClass(v, intl, "Collator", [](VM& vm, Args& args) -> Value {
    if (!args.isConstruct()) return makeCollator(vm, vm.rootShape(vm.intrinsic(Intrinsic::IntlCollatorPrototype)), args[0], args[1]);
    TRY(Shape* shape, shapeForNew(vm, args, Intrinsic::IntlCollatorPrototype));
    return makeCollator(vm, shape, args[0], args[1]);
  }, Intrinsic::IntlCollatorPrototype);
  Object* const p = v.intrinsic(Intrinsic::IntlCollatorPrototype);
  defineGetter(v, p, "compare", [](VM& vm, Args& args) -> Value {
    TRY(auto* c, thisAsIntl<Collator>(vm, args));
    if (!c->bound) c->bound = makeClosure(vm, [](VM& m, Args& a) -> Value { return compareTexts(m, *asIntl<Collator>(captured(a, 0)), a[0], a[1]); }, 2, {c});
    return c->bound;
  });
  defineFunctions(v, p, {{"resolvedOptions", [](VM& vm, Args& args) -> Value {
    TRY(const auto* c, thisAsIntl<Collator>(vm, args));
    Object* const o = vm.object();
    put(vm, o, "locale", c->locale);
    put(vm, o, "usage", c->usage);
    put(vm, o, "sensitivity", c->sensitivity);
    put(vm, o, "ignorePunctuation", c->ignoresPunctuation);
    put(vm, o, "collation", c->collation.empty() ? "default" : c->collation);
    put(vm, o, "numeric", c->isNumeric);
    put(vm, o, "caseFirst", c->caseFirst);
    return o;
  }, 0}});
}

// ---- ListFormat ----

class ListFormat final : public IntlObject {
 public:
  static constexpr Kind kKind = Kind::ListFormat;
  static constexpr const char* kName = "ListFormat";
  explicit ListFormat(Shape* shape) : IntlObject(shape, kKind) {}
  std::unique_ptr<icu::ListFormatter> formatter;
  std::string locale, type, style;
};

Value newListFormat(VM& vm, Args& args) {
  if (!args.isConstruct()) return vm.throwTypeError("Intl.ListFormat has to be called with 'new'");
  TRY(Shape* shape, shapeForNew(vm, args, Intrinsic::IntlListFormatPrototype));
  std::vector<std::string> requested;
  TRY_VOID(readLocales(vm, args[0], requested));
  TRY(Object* o, optionsFrom(vm, args[1], false));
  TRY_VOID(readMatcher(vm, o));
  std::vector<Extension> none;
  const Resolved r = resolveLocale(requested, none);
  TRY(const auto type, textOption(vm, o, "type", {"conjunction", "disjunction", "unit"}, "conjunction"));
  TRY(const auto style, textOption(vm, o, "style", {"long", "short", "narrow"}, "long"));
  auto* const f = vm.heap().make<ListFormat>(shape);
  f->locale = r.locale;
  f->type = *type;
  f->style = *style;
  UErrorCode status = U_ZERO_ERROR;
  f->formatter.reset(icu::ListFormatter::createInstance(
      toIcu(r.data), *type == "conjunction" ? ULISTFMT_TYPE_AND : *type == "disjunction" ? ULISTFMT_TYPE_OR : ULISTFMT_TYPE_UNITS,
      *style == "long" ? ULISTFMT_WIDTH_WIDE : *style == "short" ? ULISTFMT_WIDTH_SHORT : ULISTFMT_WIDTH_NARROW, status));
  return U_FAILURE(status) ? Value(failed(vm)) : Value(f);
}

template <bool AsParts>
Value formatList(VM& vm, Args& args) {
  TRY(const auto* f, thisAsIntl<ListFormat>(vm, args));
  std::vector<icu::UnicodeString> items;
  if (!args[0].isUndefined()) {
    iterate(vm, args[0], [&](Value v) {
      if (!v.isString()) return static_cast<bool>(vm.throwTypeError("a list can only have texts"));
      items.push_back(fromJs(v.asString()));
      return vm.checkLimits();
    });
    if (vm.hasException()) return {};
  }
  UErrorCode status = U_ZERO_ERROR;
  const icu::FormattedList list = f->formatter->formatStringsToValue(items.data(), static_cast<int32_t>(items.size()), status);
  const icu::UnicodeString text = list.toString(status);
  if (U_FAILURE(status)) return failed(vm);
  if (!AsParts) return textOf(vm, text);
  std::vector<Part> parts;
  icu::ConstrainedFieldPosition at;
  at.constrainCategory(UFIELD_CATEGORY_LIST);
  // Items without any characters are parts too.
  int32_t end = 0;
  while (list.nextPosition(at, status)) {
    if (at.getField() != ULISTFMT_ELEMENT_FIELD) continue;
    if (at.getStart() > end) parts.push_back({"literal", end, at.getStart()});
    parts.push_back({"element", at.getStart(), at.getLimit()});
    end = at.getLimit();
  }
  if (text.length() > end) parts.push_back({"literal", end, text.length()});
  return partsToJs(vm, text, parts);
}

void setupListFormat(VM& v, Object* intl) {
  defineClass(v, intl, "ListFormat", newListFormat, Intrinsic::IntlListFormatPrototype);
  defineFunctions(v, v.intrinsic(Intrinsic::IntlListFormatPrototype), {
      {"format", formatList<false>, 1},
      {"formatToParts", formatList<true>, 1},
      {"resolvedOptions", [](VM& vm, Args& args) -> Value {
         TRY(const auto* f, thisAsIntl<ListFormat>(vm, args));
         Object* const o = vm.object();
         put(vm, o, "locale", f->locale);
         put(vm, o, "type", f->type);
         put(vm, o, "style", f->style);
         return o;
       }, 0},
  });
}

// ---- DisplayNames ----

class DisplayNames final : public IntlObject {
 public:
  static constexpr Kind kKind = Kind::DisplayNames;
  static constexpr const char* kName = "DisplayNames";
  explicit DisplayNames(Shape* shape) : IntlObject(shape, kKind) {}
  std::unique_ptr<icu::LocaleDisplayNames> names;
  std::unique_ptr<icu::DateTimePatternGenerator> fields;
  std::string locale, data, style, type, fallback, languageDisplay;
};

Value newDisplayNames(VM& vm, Args& args) {
  if (!args.isConstruct()) return vm.throwTypeError("Intl.DisplayNames has to be called with 'new'");
  TRY(Shape* shape, shapeForNew(vm, args, Intrinsic::IntlDisplayNamesPrototype));
  std::vector<std::string> requested;
  TRY_VOID(readLocales(vm, args[0], requested));
  if (args[1].isUndefined()) return vm.throwTypeError("the options are missing");
  TRY(Object* o, optionsFrom(vm, args[1], false));
  TRY_VOID(readMatcher(vm, o));
  std::vector<Extension> none;
  const Resolved r = resolveLocale(requested, none);
  TRY(const auto style, textOption(vm, o, "style", {"narrow", "short", "long"}, "long"));
  TRY(const auto type, textOption(vm, o, "type", {"language", "region", "script", "currency", "calendar", "dateTimeField"}));
  if (!type) return vm.throwTypeError("the type is missing");
  TRY(const auto fallback, textOption(vm, o, "fallback", {"code", "none"}, "code"));
  TRY(const auto display, textOption(vm, o, "languageDisplay", {"dialect", "standard"}, "dialect"));
  auto* const d = vm.heap().make<DisplayNames>(shape);
  d->locale = r.locale;
  d->data = r.data;
  d->style = *style;
  d->type = *type;
  d->fallback = *fallback;
  d->languageDisplay = *display;
  UErrorCode status = U_ZERO_ERROR;
  if (*type == "dateTimeField") {
    d->fields.reset(icu::DateTimePatternGenerator::createInstance(toIcu(r.data), status));
  } else {
    UDisplayContext contexts[] = {*display == "dialect" ? UDISPCTX_DIALECT_NAMES : UDISPCTX_STANDARD_NAMES, *style == "long" ? UDISPCTX_LENGTH_FULL : UDISPCTX_LENGTH_SHORT,
                                  UDISPCTX_NO_SUBSTITUTE};
    d->names.reset(icu::LocaleDisplayNames::createInstance(toIcu(r.data), contexts, 3));
  }
  return U_FAILURE(status) ? Value(failed(vm)) : Value(d);
}

Value nameOf(VM& vm, Args& args) {
  TRY(const auto* d, thisAsIntl<DisplayNames>(vm, args));
  TRY(const String* s, toString(vm, args[0]));
  std::string code = s->toUtf8();
  const auto wrong = [&] { return vm.throwRangeError("'" + code + "' is no code of this type"); };
  const auto isAll = [&](size_t min, size_t max, bool letters, bool digits) {
    return code.size() >= min && code.size() <= max && std::all_of(code.begin(), code.end(), [&](char c) {
             return (letters && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) || (digits && c >= '0' && c <= '9');
           });
  };
  icu::UnicodeString out;
  out.setToBogus();
  if (d->type == "language") {
    // Only a language with script, region and variants.
    if (!isLanguageTag(code) || code.find("-u-") != std::string::npos) return wrong();
    for (size_t i = 0; i + 2 < code.size(); ++i) {
      if (code[i] == '-' && code[i + 2] == '-') return wrong();
    }
    TRY(code, canonicalTag(vm, code));
    d->names->localeDisplayName(toIcu(code), out);
  } else if (d->type == "region") {
    if (!isAll(2, 2, true, false) && !isAll(3, 3, false, true)) return wrong();
    code = upper(code);
    d->names->regionDisplayName(code.c_str(), out);
  } else if (d->type == "script") {
    if (!isAll(4, 4, true, false)) return wrong();
    code = upper(code.substr(0, 1)) + lower(code.substr(1));
    d->names->scriptDisplayName(code.c_str(), out);
  } else if (d->type == "calendar") {
    if (!isLanguageTag("en-u-ca-" + code) || code.size() < 3) return wrong();
    for (size_t i = 0, start = 0; i <= code.size(); ++i) {
      if (i < code.size() && code[i] != '-') continue;
      if (i - start < 3) return wrong();
      start = i + 1;
    }
    code = lower(code);
    const char* const old = uloc_toLegacyType("calendar", code.c_str());
    d->names->keyValueDisplayName("calendar", old ? old : code.c_str(), out);
    if (old && out == icu::UnicodeString::fromUTF8(old)) out.setToBogus();
  } else if (d->type == "currency") {
    if (!isAll(3, 3, true, false)) return wrong();
    code = upper(code);
    int32_t length = 0;
    UErrorCode status = U_ZERO_ERROR;
    icu::UnicodeString name(code.c_str(), -1, US_INV);  // may be the answer
    const char16_t* const found = ucurr_getName(name.getTerminatedBuffer(), toIcu(d->data).getName(),
                                                d->style == "long" ? UCURR_LONG_NAME : d->style == "short" ? UCURR_SYMBOL_NAME : UCURR_NARROW_SYMBOL_NAME, nullptr, &length, &status);
    if (U_SUCCESS(status) && status != U_USING_DEFAULT_WARNING) out = icu::UnicodeString(found, length);
  } else {
    constexpr std::pair<const char*, UDateTimePatternField> kFields[] = {
        {"era", UDATPG_ERA_FIELD}, {"year", UDATPG_YEAR_FIELD}, {"quarter", UDATPG_QUARTER_FIELD}, {"month", UDATPG_MONTH_FIELD}, {"weekOfYear", UDATPG_WEEK_OF_YEAR_FIELD},
        {"weekday", UDATPG_WEEKDAY_FIELD}, {"day", UDATPG_DAY_FIELD}, {"dayPeriod", UDATPG_DAYPERIOD_FIELD}, {"hour", UDATPG_HOUR_FIELD}, {"minute", UDATPG_MINUTE_FIELD},
        {"second", UDATPG_SECOND_FIELD}, {"timeZoneName", UDATPG_ZONE_FIELD}};
    const auto* const field = std::find_if(std::begin(kFields), std::end(kFields), [&](const auto& f) { return code == f.first; });
    if (field == std::end(kFields)) return wrong();
    out = d->fields->getFieldDisplayName(field->second, d->style == "long" ? UDATPG_WIDE : d->style == "short" ? UDATPG_ABBREVIATED : UDATPG_NARROW);
  }
  if (!out.isBogus() && out.length() > 0) return textOf(vm, out);
  return d->fallback == "code" ? Value(vm.string(code)) : Value();
}

void setupDisplayNames(VM& v, Object* intl) {
  NativeFunction* const c = defineClass(v, intl, "DisplayNames", newDisplayNames, Intrinsic::IntlDisplayNamesPrototype);
  c->setDirect(v, v.names.length, 2, kConfigurable);
  defineFunctions(v, v.intrinsic(Intrinsic::IntlDisplayNamesPrototype), {
      {"of", nameOf, 1},
      {"resolvedOptions", [](VM& vm, Args& args) -> Value {
         TRY(const auto* d, thisAsIntl<DisplayNames>(vm, args));
         Object* const o = vm.object();
         put(vm, o, "locale", d->locale);
         put(vm, o, "style", d->style);
         put(vm, o, "type", d->type);
         put(vm, o, "fallback", d->fallback);
         if (d->type == "language") put(vm, o, "languageDisplay", d->languageDisplay);
         return o;
       }, 0},
  });
}

// ---- Segmenter ----

class Segmenter final : public IntlObject {
 public:
  static constexpr Kind kKind = Kind::Segmenter;
  static constexpr const char* kName = "Segmenter";
  explicit Segmenter(Shape* shape) : IntlObject(shape, kKind) {}
  std::string locale, granularity;
  std::unique_ptr<icu::BreakIterator> breaks;
};

// A text that is being divided: what segment() returns, and iterators of that.
class Segments final : public IntlObject {
 public:
  static constexpr Kind kKind = Kind::Segments;
  static constexpr const char* kName = "Segments";
  Segments(Shape* shape, Kind k, const icu::BreakIterator& b, String* s, bool words)
      : IntlObject(shape, k), input(s), text(std::make_unique<icu::UnicodeString>(fromJs(s))), breaks(b.clone()), isWords(words) {
    breaks->setText(*text);
    breaks->first();
  }
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visit(input);
  }
  String* const input;
  const std::unique_ptr<icu::UnicodeString> text;
  const std::unique_ptr<icu::BreakIterator> breaks;
  const bool isWords;
};

Value segmentData(VM& vm, const Segments& s, int32_t start, int32_t end) {
  Object* const o = vm.object();
  put(vm, o, "segment", Value(vm.substring(s.input, static_cast<uint32_t>(start), static_cast<uint32_t>(end))));
  put(vm, o, "index", start);
  put(vm, o, "input", s.input);
  // The status belongs to the end of the word.
  if (s.isWords) put(vm, o, "isWordLike", s.breaks->getRuleStatus() >= UBRK_WORD_NUMBER);
  return o;
}

void setupSegmenter(VM& v, Object* intl) {
  defineClass(v, intl, "Segmenter", [](VM& vm, Args& args) -> Value {
    if (!args.isConstruct()) return vm.throwTypeError("Intl.Segmenter has to be called with 'new'");
    TRY(Shape* shape, shapeForNew(vm, args, Intrinsic::IntlSegmenterPrototype));
    std::vector<std::string> requested;
    TRY_VOID(readLocales(vm, args[0], requested));
    TRY(Object* o, optionsFrom(vm, args[1], false));
    TRY_VOID(readMatcher(vm, o));
    std::vector<Extension> none;
    const Resolved r = resolveLocale(requested, none);
    TRY(const auto granularity, textOption(vm, o, "granularity", {"grapheme", "word", "sentence"}, "grapheme"));
    auto* const s = vm.heap().make<Segmenter>(shape);
    s->locale = r.locale;
    s->granularity = *granularity;
    UErrorCode status = U_ZERO_ERROR;
    const icu::Locale l = toIcu(r.data);
    s->breaks.reset(*granularity == "grapheme" ? icu::BreakIterator::createCharacterInstance(l, status)
                    : *granularity == "word"   ? icu::BreakIterator::createWordInstance(l, status)
                                               : icu::BreakIterator::createSentenceInstance(l, status));
    return U_FAILURE(status) || !s->breaks ? Value(failed(vm)) : Value(s);
  }, Intrinsic::IntlSegmenterPrototype);
  defineFunctions(v, v.intrinsic(Intrinsic::IntlSegmenterPrototype), {
      {"resolvedOptions", [](VM& vm, Args& args) -> Value {
         TRY(const auto* s, thisAsIntl<Segmenter>(vm, args));
         Object* const o = vm.object();
         put(vm, o, "locale", s->locale);
         put(vm, o, "granularity", s->granularity);
         return o;
       }, 0},
      {"segment", [](VM& vm, Args& args) -> Value {
         TRY(const auto* s, thisAsIntl<Segmenter>(vm, args));
         TRY(String* text, toString(vm, args[0]));
         return vm.heap().make<Segments>(vm.rootShape(vm.intrinsic(Intrinsic::IntlSegmentsPrototype)), Kind::Segments, *s->breaks, text, s->granularity == "word");
       }, 1},
  });
  Object* const segments = makeIntrinsic(v, Intrinsic::IntlSegmentsPrototype);
  defineFunctions(v, segments, {
      {"containing", [](VM& vm, Args& args) -> Value {
         TRY(const auto* s, thisAsIntl<Segments>(vm, args));
         TRY(const double at, toIntegerOrInfinity(vm, args[0]));
         const int32_t length = s->text->length();
         if (!(at >= 0 && at < length)) return {};
         const int32_t i = s->text->getChar32Start(static_cast<int32_t>(at));
         const int32_t start = s->breaks->isBoundary(i) ? i : s->breaks->preceding(i);
         const int32_t end = s->breaks->following(i);
         return segmentData(vm, *s, start, end);
       }, 1},
      {"@@iterator", [](VM& vm, Args& args) -> Value {
         TRY(const auto* s, thisAsIntl<Segments>(vm, args));
         return vm.heap().make<Segments>(vm.rootShape(vm.intrinsic(Intrinsic::IntlSegmentIteratorPrototype)), Kind::SegmentIterator, *s->breaks, s->input, s->isWords);
       }, 0},
  });
  Object* const iterator = makeIntrinsic(v, Intrinsic::IntlSegmentIteratorPrototype, v.intrinsic(Intrinsic::IteratorPrototype));
  defineTag(v, iterator, "Segmenter String Iterator");
  defineFunctions(v, iterator, {{"next", [](VM& vm, Args& args) -> Value {
    auto* const o = as<IntlObject>(args.thisValue);
    if (!o || o->kind != Kind::SegmentIterator) return vm.throwTypeError("'this' is no iterator of segments");
    const auto* const s = static_cast<Segments*>(o);
    const int32_t start = s->breaks->current();
    const int32_t end = start == icu::BreakIterator::DONE || start >= s->text->length() ? icu::BreakIterator::DONE : s->breaks->next();
    if (end == icu::BreakIterator::DONE) return vm.iterResult({}, true);
    return vm.iterResult(segmentData(vm, *s, start, end), false);
  }, 0}});
}

}  // namespace

Value compareIn(VM& vm, Value a, Value b, Value locales, Value options) {
  TRY(const auto* c, makeCollator(vm, vm.rootShape(vm.intrinsic(Intrinsic::IntlCollatorPrototype)), locales, options));
  return compareTexts(vm, *c, a, b);
}

Value changeCaseIn(VM& vm, String* s, Value locales, bool isUpper) {
  std::vector<std::string> requested;
  TRY_VOID(readLocales(vm, locales, requested));
  const icu::Locale l = requested.empty() ? icu::Locale::getRoot() : toIcu(withoutExtension(requested[0]));
  icu::UnicodeString text = fromJs(s);
  if (isUpper) {
    text.toUpper(l);
  } else {
    text.toLower(l);
  }
  return textOf(vm, text);
}

void setupTexts(VM& vm, Object* intl) {
  setupCollator(vm, intl);
  setupListFormat(vm, intl);
  setupDisplayNames(vm, intl);
  setupSegmenter(vm, intl);
}

}  // namespace twb::js::intl
