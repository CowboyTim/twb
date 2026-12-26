#include "bindings/null_client.h"

namespace twb::bindings {

Client& nullClient() {
  static NullClient client;
  return client;
}

}  // namespace twb::bindings
