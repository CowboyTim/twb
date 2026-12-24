#pragma once

#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "net/transport.h"
#include "network/http_date.h"

namespace twb::network {

// The rules by which a server lets pages of other origins read what it has.

// Whether a page may send this to anyone, as a form could.
bool isSafelistedMethod(std::string_view method);
bool isSafelistedHeader(const net::Header& h);
// The names for which the server has to be asked first: lower case, sorted.
std::vector<std::string> unsafeHeaderNames(const std::vector<net::Header>& headers);

// All values of a header as one, or nullopt if there is none.
std::optional<std::string> joinedHeader(const net::ResponseHead& head, std::string_view name);

// Whether the response is for this origin ("null" for one without a name). If
// not, returns why.
std::optional<std::string> corsProblem(const net::ResponseHead& head, const std::string& origin, bool withCredentials);

// Whether a script of another origin may see this header.
class ExposedHeaders {
 public:
  ExposedHeaders(const net::ResponseHead& head, bool withCredentials);
  bool contains(std::string_view name) const;

 private:
  std::set<std::string> names_;
  bool isAll_ = false;
};

// Whether the server forbids others to embed this.
enum class Relation { SameOrigin, SameSite, CrossSite };
bool isForOthers(const net::ResponseHead& head, Relation relation);

// The answer to "may I?".
struct Permission {
  std::set<std::string> methods, headers;
  bool isAnyMethod = false, isAnyHeader = false;
  Time expires = 0;

  // `withCredentials` makes "*" an ordinary name.
  static Permission from(const net::ResponseHead& head, bool withCredentials, Time now);
  std::optional<std::string> problemWith(const std::string& method, const std::vector<std::string>& headers) const;
};

// Permissions that were given lately. In memory only.
class PermissionCache {
 public:
  const Permission* find(const std::string& key, Time now);
  void store(const std::string& key, Permission p);
  void clear() { entries_.clear(); }

 private:
  std::unordered_map<std::string, Permission> entries_;
};

}  // namespace twb::network
