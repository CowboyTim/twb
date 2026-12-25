#include "bindings/import_map.h"

#include "bindings/glue.h"

namespace twb::bindings {

using namespace js;

namespace {

// Names such as "./a.js" and "https://b/c.js", in contrast to "react".
std::optional<url::Url> urlLike(const std::string& name, const url::Url* base) {
  if (name.starts_with("/") || name.starts_with("./") || name.starts_with("../")) return base ? url::Url::parse(name, base) : std::nullopt;
  return url::Url::parse(name);
}

// Those whose path can be told from the rest.
bool isSpecial(const url::Url& u) {
  const std::string& s = u.scheme();
  return u.isHttp() || s == "ws" || s == "wss" || s == "ftp" || s == "file";
}

bool isWithin(const std::string& base, const std::string& scope) { return base == scope || (scope.ends_with("/") && base.starts_with(scope)); }

void warn(Context& c, const std::string& text) { c.client().console("warn", "In an import map, " + text + "."); }

// Calls f(key, value) for what the member has. Throws if it is there but no object.
template <typename F>
void forMembers(Context& c, Object* o, const char* member, F f) {
  VM& vm = c.vm();
  const Value v = o->get(vm, vm.key(member));
  if (vm.hasException() || v.isUndefined()) return;
  if (!v.isObject() || isArray(vm, v)) return typeError(c, std::string("in an import map, '") + member + "' has to be an object");
  ValueList keys(vm);
  v.asObject()->ownKeys(vm, keys);
  for (const Value key : keys) {
    const Value value = v.asObject()->get(vm, toPropertyKey(vm, key));
    if (vm.hasException()) return;
    f(toText(vm, key), value);
    if (vm.hasException()) return;
  }
}

}  // namespace

void ImportMap::add(Context& c, const std::string& json, const url::Url& base) {
  VM& vm = c.vm();
  const Value v = c.parseJson(json);
  if (vm.hasException()) return;
  if (!v.isObject() || isArray(vm, v)) return typeError(c, "an import map has to be an object");
  const Handle<Object> top(vm, v.asObject());

  const auto readName = [&](Names& to, const std::string& key, Value value) {
    if (key.empty()) return warn(c, "a name is empty");
    const auto u = urlLike(key, &base);
    std::optional<std::string>& address = to[u ? u->href() : key];
    address = std::nullopt;
    if (!value.isString()) return warn(c, "'" + key + "' does not stand for a text");
    const std::string text = toText(vm, value);
    const auto target = urlLike(text, &base);
    if (!target) return warn(c, "'" + text + "' is no URL");
    if (key.ends_with("/") && !target->href().ends_with("/")) return warn(c, "'" + key + "' ends with a slash, but '" + text + "' does not");
    address = target->href();
  };
  Names names;
  std::map<std::string, Names, std::greater<>> scopes;
  std::map<std::string, std::string> integrity;
  forMembers(c, top.get(), "imports", [&](const std::string& key, Value value) { readName(names, key, value); });
  if (vm.hasException()) return;
  forMembers(c, top.get(), "scopes", [&](const std::string& prefix, Value value) {
    if (!value.isObject() || isArray(vm, value)) return typeError(c, "in an import map, the scope '" + prefix + "' has to be an object");
    const auto u = url::Url::parse(prefix, &base);
    if (!u) return warn(c, "the scope '" + prefix + "' is no URL");
    Names& to = scopes[u->href()];
    ValueList keys(vm);
    value.asObject()->ownKeys(vm, keys);
    for (const Value key : keys) {
      const Value of = value.asObject()->get(vm, toPropertyKey(vm, key));
      if (vm.hasException()) return;
      readName(to, toText(vm, key), of);
    }
  });
  if (vm.hasException()) return;
  forMembers(c, top.get(), "integrity", [&](const std::string& key, Value value) {
    const auto u = urlLike(key, &base);
    if (!u) return warn(c, "'" + key + "' is no URL");
    if (!value.isString()) return warn(c, "the integrity of '" + key + "' is no text");
    integrity[u->href()] = toText(vm, value);
  });
  if (vm.hasException()) return;

  // Names that are in use stay what they are.
  const auto dropUsed = [](Names& from, const Used& u) {
    std::erase_if(from, [&](const auto& n) { return n.first == u.name || (n.first.ends_with("/") && u.canBePrefixed && u.name.starts_with(n.first)); });
  };
  for (const Used& u : used_) {
    dropUsed(names, u);
    for (auto& [prefix, own] : scopes) {
      if (isWithin(u.base, prefix)) dropUsed(own, u);
    }
  }
  names_.merge(names);
  for (auto& [prefix, own] : scopes) scopes_[prefix].merge(own);
  integrity_.merge(integrity);
}

std::string ImportMap::integrity(const std::string& url) const {
  const auto it = integrity_.find(url);
  return it == integrity_.end() ? "" : it->second;
}

std::optional<std::string> ImportMap::resolve(const std::string& base, const std::string& specifier, std::string& problem) {
  const auto b = url::Url::parse(base);
  const auto u = urlLike(specifier, b ? &*b : nullptr);
  const std::string name = u ? u->href() : specifier;
  const bool canBePrefixed = !u || isSpecial(*u);
  const auto quoted = "'" + specifier + "'";
  // Whether the names say something about this one, if only that it can't be had.
  std::optional<std::string> found;
  const auto look = [&](const Names& names) {
    for (const auto& [key, address] : names) {
      const bool isPrefix = key.ends_with("/") && canBePrefixed && name.starts_with(key);
      if (key != name && !isPrefix) continue;
      if (!address) {
        problem = "the import map does not allow " + quoted;
      } else if (key == name) {
        found = address;
      } else {
        const auto start = url::Url::parse(*address);
        const auto all = start ? url::Url::parse(name.substr(key.size()), &*start) : std::nullopt;
        if (all && all->href().starts_with(*address)) {
          found = all->href();
        } else {
          problem = quoted + " leads out of what the import map has for '" + key + "'";
        }
      }
      return true;
    }
    return false;
  };
  bool isKnown = false;
  for (const auto& [prefix, names] : scopes_) {
    if (isWithin(base, prefix) && (isKnown = look(names))) break;
  }
  if (!isKnown && !look(names_)) {
    if (u) {
      found = name;
    } else {
      problem = quoted + " is no valid name of a module";
    }
  }
  if (found) used_.insert({base, name, canBePrefixed});
  return found;
}

}  // namespace twb::bindings
