#include "browser/worker_script.h"

#include <optional>
#include <string>

namespace twb::browser {

bool mayStartWorker(const url::Url& page, const url::Url& script) {
  if (!page.isHttp() || !script.isHttp()) return false;
  std::optional<url::Url> upgraded = page;
  if (page.scheme() == "http" && script.scheme() == "https") {
    upgraded = url::Url::parse("https:" + page.href().substr(page.scheme().size() + 1));
  }
  return upgraded && upgraded->site() == script.site();
}

}  // namespace twb::browser
