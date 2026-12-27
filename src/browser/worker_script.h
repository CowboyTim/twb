#pragma once

#include "url/url.h"

namespace twb::browser {

// Whether a page at `page` may start a worker at `script`: both must be on one site. An http page is upgraded
// to https when its script is https, so that is allowed; an http script for an https page is not.
bool mayStartWorker(const url::Url& page, const url::Url& script);

}  // namespace twb::browser
