#include "css/values.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numbers>

#include "base/strings.h"

namespace twb::css {
namespace {

constexpr int kMaxCalcDepth = 32;
constexpr int kMaxCalcStack = 128;

struct UnitInfo {
  std::string_view name;
  Unit unit;
  double factor;
};
constexpr UnitInfo kUnits[] = {
    {"px", Unit::Px, 1},
    {"em", Unit::Em, 1},
    {"rem", Unit::Rem, 1},
    {"%", Unit::Percent, 1},
    {"vw", Unit::Vw, 1},
    {"vh", Unit::Vh, 1},
    {"vmin", Unit::Vmin, 1},
    {"vmax", Unit::Vmax, 1},
    {"pt", Unit::Px, 96.0 / 72},
    {"pc", Unit::Px, 16},
    {"in", Unit::Px, 96},
    {"cm", Unit::Px, 96 / 2.54},
    {"mm", Unit::Px, 96 / 25.4},
    {"q", Unit::Px, 96 / 101.6},
    // Font metrics are not known here.
    {"ex", Unit::Em, 0.5},
    {"ch", Unit::Em, 0.5},
    {"cap", Unit::Em, 0.7},
    {"ic", Unit::Em, 1},
    {"lh", Unit::Em, 1.2},
    {"rex", Unit::Rem, 0.5},
    {"rch", Unit::Rem, 0.5},
    {"rcap", Unit::Rem, 0.7},
    {"ric", Unit::Rem, 1},
    {"rlh", Unit::Rem, 1.2},
    {"vi", Unit::Vw, 1},
    {"vb", Unit::Vh, 1},
    {"cqw", Unit::Vw, 1},
    {"cqi", Unit::Vw, 1},
    {"cqh", Unit::Vh, 1},
    {"cqb", Unit::Vh, 1},
    {"cqmin", Unit::Vmin, 1},
    {"cqmax", Unit::Vmax, 1},
    {"deg", Unit::Deg, 1},
    {"grad", Unit::Deg, 0.9},
    {"rad", Unit::Deg, 180 / std::numbers::pi},
    {"turn", Unit::Deg, 360},
    {"s", Unit::Ms, 1000},
    {"ms", Unit::Ms, 1},
};

const UnitInfo* findUnit(std::string_view name) {
  for (const UnitInfo& u : kUnits) {
    if (equalsIgnoreAsciiCase(name, u.name)) return &u;
  }
  // The small, large and dynamic viewports are all the same here.
  if (name.size() > 2 && asciiLower(name[1]) == 'v' &&
      std::string_view("sld").find(asciiLower(name[0])) != std::string_view::npos) {
    for (const UnitInfo& u : kUnits) {
      if (u.name[0] == 'v' && equalsIgnoreAsciiCase(name.substr(1), u.name)) return &u;
    }
  }
  return nullptr;
}

struct CalcValue {
  double v = 0;  // pixels or a plain number
  double percent = 0;
};

double unitPixels(Unit unit, const LengthContext& c) {
  const float w = c.viewport.width, h = c.viewport.height;
  switch (unit) {
    case Unit::Em: return c.em;
    case Unit::Rem: return c.rem;
    case Unit::Vw: return w / 100;
    case Unit::Vh: return h / 100;
    case Unit::Vmin: return std::min(w, h) / 100;
    case Unit::Vmax: return std::max(w, h) / 100;
    default: return 1;
  }
}

CalcValue resolveUnit(double number, Unit unit, const LengthContext& c) {
  if (unit != Unit::Percent) return {number * unitPixels(unit, c), 0};
  if (c.percentBase) return {number * *c.percentBase / 100, 0};
  return {0, number};
}

double roundTo(CalcOp::Code code, double a, double step) {
  if (step == 0) return std::numeric_limits<double>::quiet_NaN();
  step = std::abs(step);
  const double q = a / step;
  switch (code) {
    case CalcOp::Code::RoundUp: return std::ceil(q) * step;
    case CalcOp::Code::RoundDown: return std::floor(q) * step;
    case CalcOp::Code::RoundToZero: return std::trunc(q) * step;
    default: return std::floor(q + 0.5) * step;
  }
}

CalcValue applyBinary(CalcOp::Code code, CalcValue a, CalcValue b, const LengthContext& c) {
  using Code = CalcOp::Code;
  switch (code) {
    case Code::Add: return {a.v + b.v, a.percent + b.percent};
    case Code::Subtract: return {a.v - b.v, a.percent - b.percent};
    // The parser made sure that one side is a plain number.
    case Code::Multiply:
      // Not 0 * infinity, which is NaN.
      return {a.v * b.v, a.percent != 0 ? a.percent * b.v : b.percent != 0 ? a.v * b.percent : 0};
    case Code::Divide: return {a.v / b.v, a.percent / b.v};
    default: break;
  }
  // Comparing percentages with lengths needs the base of the percentages, which
  // only layout knows. The viewport width is a good guess for the outer
  // containers where such expressions are used. It only selects an argument.
  const auto size = [&](CalcValue x) {
    return x.percent == 0 ? x.v : x.v + x.percent * std::max(c.viewport.width, 1.f) / 100;
  };
  const double x = size(a), y = size(b);
  switch (code) {
    case Code::Min: return y < x ? b : a;
    case Code::Max: return y > x ? b : a;
    case Code::Mod: return {y == 0 ? std::nan("") : x - std::floor(x / y) * y, 0};
    case Code::Rem: return {y == 0 ? std::nan("") : std::fmod(x, y), 0};
    case Code::Atan2: return {std::atan2(x, y) * 180 / std::numbers::pi, 0};
    case Code::Pow: return {std::pow(x, y), 0};
    case Code::Hypot: return {std::hypot(x, y), 0};
    case Code::Log: return {std::log(x) / std::log(y), 0};
    default: return {roundTo(code, x, y), 0};
  }
}

// Angles are in degrees.
double applyUnary(CalcOp::Code code, double x) {
  constexpr double kDegree = std::numbers::pi / 180;
  switch (code) {
    case CalcOp::Code::Sin: return std::sin(x * kDegree);
    case CalcOp::Code::Cos: return std::cos(x * kDegree);
    case CalcOp::Code::Tan: return std::tan(x * kDegree);
    case CalcOp::Code::Asin: return std::asin(x) / kDegree;
    case CalcOp::Code::Acos: return std::acos(x) / kDegree;
    case CalcOp::Code::Atan: return std::atan(x) / kDegree;
    case CalcOp::Code::Sqrt: return std::sqrt(x);
    default: return std::exp(x);
  }
}

CalcValue evaluate(const std::vector<CalcOp>& ops, const LengthContext& c) {
  std::array<CalcValue, kMaxCalcStack + 1> stack;
  size_t n = 0;
  for (const CalcOp& op : ops) {
    switch (op.code) {
      case CalcOp::Code::Push: stack[n++] = resolveUnit(op.number, op.unit, c); break;
      case CalcOp::Code::Abs:
        stack[n - 1] = {std::abs(stack[n - 1].v), std::abs(stack[n - 1].percent)};
        break;
      case CalcOp::Code::Sign: {
        const double s = stack[n - 1].v + stack[n - 1].percent;
        stack[n - 1] = {static_cast<double>((s > 0) - (s < 0)), 0};
        break;
      }
      case CalcOp::Code::Sin:
      case CalcOp::Code::Cos:
      case CalcOp::Code::Tan:
      case CalcOp::Code::Asin:
      case CalcOp::Code::Acos:
      case CalcOp::Code::Atan:
      case CalcOp::Code::Sqrt:
      case CalcOp::Code::Exp: stack[n - 1] = {applyUnary(op.code, stack[n - 1].v), 0}; break;
      default:
        --n;
        stack[n - 1] = applyBinary(op.code, stack[n - 1], stack[n], c);
    }
  }
  return stack[0];
}

// Parses a math function into postfix operations.
class CalcParser {
 public:
  enum class Type { Invalid, Number, Length, Angle, Time };

  std::vector<CalcOp> ops;
  const ChannelNames* channels = nullptr;  // the keywords of a relative colour
  bool relative = false;  // the result depends on the element or viewport
  bool hasPercent = false;
  bool hasLength = false;

  static bool isMathFunction(const Token& t) {
    constexpr std::string_view kNames[] = {"calc",  "min", "max", "clamp",       "abs",
                                           "sign", "mod", "rem", "-webkit-calc", "round", "sin", "cos",
                                           "tan", "asin", "acos", "atan", "atan2", "pow", "sqrt", "hypot", "log", "exp"};
    return t.is(TokenType::Function) && std::any_of(std::begin(kNames), std::end(kNames),
                                                    [&](auto n) { return isFunction(t, n); });
  }

  // `t` starts at the function token.
  Type function(Tokens t, int depth) {
    if (depth > kMaxCalcDepth) return Type::Invalid;
    const Tokens inside = blockContents(t, 0);
    const Token& name = t[0];
    if (isFunction(name, "calc") || isFunction(name, "-webkit-calc")) return sum(inside, depth);
    std::vector<Tokens> args = splitCommas(inside);
    using Code = CalcOp::Code;
    const auto fold = [&](Code code) {
      const Type type = sum(args[0], depth);
      for (size_t i = 1; i < args.size(); ++i) {
        if (type == Type::Invalid || sum(args[i], depth) != type) return Type::Invalid;
        emit(code);
      }
      return type;
    };
    if (isFunction(name, "min")) return fold(Code::Min);
    if (isFunction(name, "max")) return fold(Code::Max);
    if (isFunction(name, "clamp")) {
      if (args.size() != 3) return Type::Invalid;
      const auto isNone = [](Tokens a) {
        a = trimSpace(a);
        return a.size() == 1 && isIdent(a[0], "none");
      };
      const bool noMin = isNone(args[0]), noMax = isNone(args[2]);
      const Type type = noMin ? sum(args[1], depth) : sum(args[0], depth);
      if (type == Type::Invalid) return type;
      if (!noMin && sum(args[1], depth) != type) return Type::Invalid;
      if (!noMax) {
        if (sum(args[2], depth) != type) return Type::Invalid;
        emit(Code::Min);
      }
      if (!noMin) emit(Code::Max);
      return type;
    }
    if (isFunction(name, "abs") || isFunction(name, "sign")) {
      if (args.size() != 1) return Type::Invalid;
      // The lengths in a sign() are only its sign, so they do not make the rest a length.
      const bool hadLength = hasLength;
      const Type type = sum(args[0], depth);
      if (type == Type::Invalid) return type;
      const bool sign = isFunction(name, "sign");
      emit(sign ? Code::Sign : Code::Abs);
      if (sign) hasLength = hadLength;
      return sign ? Type::Number : type;
    }
    constexpr std::pair<std::string_view, Code> kUnary[] = {{"sin", Code::Sin},   {"cos", Code::Cos},   {"tan", Code::Tan},
                                                            {"asin", Code::Asin}, {"acos", Code::Acos}, {"atan", Code::Atan},
                                                            {"sqrt", Code::Sqrt}, {"exp", Code::Exp}};
    for (const auto& [text, unary] : kUnary) {
      if (!isFunction(name, text)) continue;
      const Type type = args.size() == 1 ? sum(args[0], depth) : Type::Invalid;
      const bool takesAngle = unary == Code::Sin || unary == Code::Cos || unary == Code::Tan;
      if (type != Type::Number && !(takesAngle && type == Type::Angle)) return Type::Invalid;
      if (takesAngle && type == Type::Number) {  // is in radians
        push(180 / std::numbers::pi, Unit::Number);
        emit(Code::Multiply);
      }
      emit(unary);
      return unary == Code::Asin || unary == Code::Acos || unary == Code::Atan ? Type::Angle : Type::Number;
    }
    if (isFunction(name, "hypot")) {
      // One alone is only made positive.
      if (args.size() > 1) return fold(Code::Hypot);
      const Type type = sum(args[0], depth);
      if (type != Type::Invalid) emit(Code::Abs);
      return type;
    }
    if (isFunction(name, "atan2")) return args.size() == 2 && fold(Code::Atan2) != Type::Invalid ? Type::Angle : Type::Invalid;
    if (isFunction(name, "pow")) return args.size() == 2 && fold(Code::Pow) == Type::Number ? Type::Number : Type::Invalid;
    if (isFunction(name, "log")) {
      if (args.size() == 2) return fold(Code::Log) == Type::Number ? Type::Number : Type::Invalid;
      if (args.size() != 1 || sum(args[0], depth) != Type::Number) return Type::Invalid;
      push(std::numbers::e, Unit::Number);
      emit(Code::Log);
      return Type::Number;
    }
    Code code = Code::RoundNearest;
    if (isFunction(name, "mod")) {
      code = Code::Mod;
    } else if (isFunction(name, "rem")) {
      code = Code::Rem;
    } else if (!isFunction(name, "round")) {
      return Type::Invalid;
    } else if (const Tokens s = trimSpace(args[0]); s.size() == 1 && s[0].is(TokenType::Ident)) {
      if (isIdent(s[0], "up")) {
        code = Code::RoundUp;
      } else if (isIdent(s[0], "down")) {
        code = Code::RoundDown;
      } else if (isIdent(s[0], "to-zero")) {
        code = Code::RoundToZero;
      } else if (!isIdent(s[0], "nearest")) {
        return Type::Invalid;
      }
      args.erase(args.begin());
    }
    if (args.size() == 1 && code != Code::Mod && code != Code::Rem) {
      const Type type = sum(args[0], depth);
      if (type != Type::Number) return Type::Invalid;
      push(1, Unit::Number);
      emit(code);
      return type;
    }
    return args.size() == 2 ? fold(code) : Type::Invalid;
  }

 private:
  static bool isUnary(CalcOp::Code code) {
    using Code = CalcOp::Code;
    switch (code) {
      case Code::Abs:
      case Code::Sign:
      case Code::Sin:
      case Code::Cos:
      case Code::Tan:
      case Code::Asin:
      case Code::Acos:
      case Code::Atan:
      case Code::Sqrt:
      case Code::Exp: return true;
      default: return false;
    }
  }
  void push(double number, Unit unit) {
    ops.push_back({CalcOp::Code::Push, unit, number});
    maxStack_ = std::max(maxStack_, ++stack_);
  }
  void emit(CalcOp::Code code) {
    ops.push_back({code, Unit::Number, 0});
    if (!isUnary(code)) --stack_;
  }

  Type sum(Tokens tokens, int depth) {
    tokens = trimSpace(tokens);
    size_t i = 0;
    const Type type = product(tokens, i, depth);
    while (type != Type::Invalid && i < tokens.size()) {
      // The operators need white space on both sides.
      if (i + 2 >= tokens.size() || !tokens[i].is(TokenType::Whitespace) ||
          !tokens[i + 2].is(TokenType::Whitespace)) {
        return Type::Invalid;
      }
      const bool plus = tokens[i + 1].isDelim('+');
      if (!plus && !tokens[i + 1].isDelim('-')) return Type::Invalid;
      i += 3;
      if (product(tokens, i, depth) != type) return Type::Invalid;
      emit(plus ? CalcOp::Code::Add : CalcOp::Code::Subtract);
    }
    return maxStack_ > kMaxCalcStack ? Type::Invalid : type;
  }

  Type product(Tokens tokens, size_t& i, int depth) {
    Type type = operand(tokens, i, depth);
    while (type != Type::Invalid) {
      size_t j = i;
      if (j < tokens.size() && tokens[j].is(TokenType::Whitespace)) ++j;
      if (j >= tokens.size()) break;
      const bool times = tokens[j].isDelim('*');
      if (!times && !tokens[j].isDelim('/')) break;
      ++j;
      if (j < tokens.size() && tokens[j].is(TokenType::Whitespace)) ++j;
      const Type right = operand(tokens, j, depth);
      if (right == Type::Invalid || (right != Type::Number && (!times || type != Type::Number))) {
        return Type::Invalid;
      }
      if (right != Type::Number) type = right;
      emit(times ? CalcOp::Code::Multiply : CalcOp::Code::Divide);
      i = j;
    }
    return type;
  }

  Type operand(Tokens tokens, size_t& i, int depth) {
    if (i >= tokens.size()) return Type::Invalid;
    const Token& t = tokens[i];
    const Tokens value = tokens.subspan(i, t.skip);
    i += t.skip;
    switch (t.type) {
      case TokenType::Number: push(t.number, Unit::Number); return Type::Number;
      case TokenType::Percentage:
        push(t.number, Unit::Percent);
        hasPercent = true;
        return Type::Length;
      case TokenType::Dimension: {
        const UnitInfo* unit = findUnit(t.text);
        if (!unit) return Type::Invalid;
        push(t.number * unit->factor, unit->unit);
        if (unit->unit == Unit::Deg) return Type::Angle;
        if (unit->unit == Unit::Ms) return Type::Time;
        hasLength = true;
        if (unit->unit != Unit::Px) relative = true;
        return Type::Length;
      }
      case TokenType::Ident: {
        double n = 0;
        if (channels) {
          for (size_t k = 0; k < 4; ++k) {
            if (equalsIgnoreAsciiCase(t.text, channels->names[k])) {
              push(channels->values[k], Unit::Number);
              return Type::Number;
            }
          }
        }
        if (isIdent(t, "pi")) {
          n = std::numbers::pi;
        } else if (isIdent(t, "e")) {
          n = std::numbers::e;
        } else if (isIdent(t, "infinity")) {
          n = std::numeric_limits<double>::infinity();
        } else if (isIdent(t, "-infinity")) {
          n = -std::numeric_limits<double>::infinity();
        } else if (isIdent(t, "nan")) {
          n = std::nan("");
        } else {
          return Type::Invalid;
        }
        push(n, Unit::Number);
        return Type::Number;
      }
      case TokenType::OpenParen:
        return depth >= kMaxCalcDepth ? Type::Invalid : sum(blockContents(value, 0), depth + 1);
      case TokenType::Function: return function(value, depth + 1);
      default: return Type::Invalid;
    }
  }

  int stack_ = 0, maxStack_ = 0;
};

bool parseCalc(Tokens tokens, unsigned flags, ParseContext& context, Value& out) {
  CalcParser p;
  p.channels = context.channels;
  const CalcParser::Type type = p.function(tokens, 0);
  if (type == CalcParser::Type::Invalid) return false;
  if (p.relative && (context.lengths || context.deferring)) {
    // Lengths in a colour: only sign() of them is a number, and the rest is known when used.
    const bool percent = p.hasPercent;
    if (type == CalcParser::Type::Number ? !(flags & kNumber) : !percent || !(flags & kPercent) || p.hasLength) {
      return false;
    }
    double n = 0;
    if (context.lengths) {
      const CalcValue v = evaluate(p.ops, *context.lengths);
      n = percent ? v.percent : v.v;
    } else {
      context.deferred = true;
    }
    out = Value::numeric(std::isnan(n) ? 0 : n, percent ? Unit::Percent : Unit::Number);
    return true;
  }
  if (type == CalcParser::Type::Number) {
    if (!(flags & kNumber) || p.relative || p.hasPercent) return false;
    double n = evaluate(p.ops, {}).v;
    if (std::isnan(n)) n = 0;
    out = Value::numeric(flags & kNonNegative ? std::max(n, 0.0) : n, Unit::Number);
    return true;
  }
  if (type == CalcParser::Type::Angle || type == CalcParser::Type::Time) {
    const bool isAngle = type == CalcParser::Type::Angle;
    if (!(flags & (isAngle ? kAngle : kTime)) || p.relative || p.hasPercent) return false;
    const double n = evaluate(p.ops, {}).v;
    out = Value::numeric(std::isnan(n) ? 0 : flags & kNonNegative ? std::max(n, 0.0) : n, isAngle ? Unit::Deg : Unit::Ms);
    return true;
  }
  if ((p.hasLength && !(flags & kLength)) || (p.hasPercent && !(flags & kPercent))) return false;
  // Fold what is constant, so that it costs nothing per element.
  if (!p.relative && !(p.hasLength && p.hasPercent)) {
    const CalcValue v = evaluate(p.ops, {});
    const double n = p.hasPercent ? v.percent : v.v;
    out = Value::numeric(std::isnan(n) ? 0 : flags & kNonNegative ? std::max(n, 0.0) : n,
                         p.hasPercent ? Unit::Percent : Unit::Px);
    return true;
  }
  auto data = std::make_shared<ValueData>();
  data->calc = std::move(p.ops);
  out = Value();
  out.kind = Value::Kind::Calc;
  out.unit = Unit::Px;
  out.nonNegative = flags & kNonNegative;
  out.data = std::move(data);
  return true;
}

}  // namespace

float finite(double v) {
  constexpr double kMax = 1 << 24;
  if (std::isnan(v)) return 0;
  return static_cast<float>(std::clamp(v, -kMax, kMax));
}

bool parseNumeric(Reader& c, unsigned flags, ParseContext& context, Value& out) {
  if (c.done()) return false;
  const Token& t = *c.peek();
  switch (t.type) {
    case TokenType::Number:
      if (flags & kNumber) {
        out = Value::numeric(t.number, Unit::Number);
      } else if ((flags & kLength) && (t.number == 0 || context.allowsUnitless)) {
        out = Value::numeric(t.number, Unit::Px);
      } else if ((flags & kAngle) && t.number == 0) {
        out = Value::numeric(0, Unit::Deg);
      } else if ((flags & kQuirkyLength) && context.allowQuirks) {
        out = Value::numeric(t.number, Unit::Px);
        if ((flags & kNonNegative) && t.number < 0) return false;
        context.quirkUsed = true;
      } else {
        return false;
      }
      break;
    case TokenType::Percentage:
      if (!(flags & kPercent)) return false;
      out = Value::numeric(t.number, Unit::Percent);
      break;
    case TokenType::Dimension: {
      const UnitInfo* unit = findUnit(t.text);
      if (!unit || !(flags & (unit->unit == Unit::Deg ? kAngle : unit->unit == Unit::Ms ? kTime : kLength))) return false;
      out = Value::numeric(t.number * unit->factor, unit->unit);
      break;
    }
    case TokenType::Function:
      if (!CalcParser::isMathFunction(t) || !parseCalc(c.current(), flags, context, out)) return false;
      c.next();
      return true;
    default: return false;
  }
  if ((flags & kNonNegative) && out.number < 0) return false;
  c.next();
  return true;
}

bool parseUrl(Reader& c, const ParseContext& context, std::string& out) {
  if (c.done()) return false;
  std::string_view url;
  if (c.peek()->is(TokenType::Url)) {
    url = c.peek()->text;
  } else if (isFunction(*c.peek(), "url") || isFunction(*c.peek(), "src")) {
    Reader inside(c.contents());
    if (inside.done() || !inside.peek()->is(TokenType::String)) return false;
    url = inside.peek()->text;
  } else {
    return false;
  }
  // One to a part of this document stays as it is, whatever its address.
  out = url.empty() ? "" : context.resolve && url[0] != '#'  ? (*context.resolve)(url) : std::string(url);
  c.next();
  return true;
}

Length toLength(const Value& v, const LengthContext& context) {
  CalcValue r = v.kind == Value::Kind::Calc ? evaluate(v.data->calc, context)
                                            : resolveUnit(v.number, v.unit, context);
  if (v.nonNegative) {
    // A sum of both kinds can only be clamped once the base is known.
    if (r.percent == 0) r.v = std::max(r.v, 0.0);
    if (r.v == 0) r.percent = std::max(r.percent, 0.0);
  }
  return {false, finite(r.v), finite(r.percent)};
}

double toNumber(const Value& v) { return v.number; }

double unitFactor(std::string_view name) {
  const UnitInfo* u = findUnit(name);
  return u ? u->factor : 1;
}

}  // namespace twb::css
