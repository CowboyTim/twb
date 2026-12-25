#include "html/xml_parser.h"

#include "base/log.h"
#include "html/serialize.h"

using namespace twb;

// What was read can be written, and read again as the same.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::string_view input(reinterpret_cast<const char*>(data), size);
  dom::Document first;
  const auto error = html::parseXml(first, input);
  const std::string written = html::serializeXml(first, true);
  if (error || written.find('\0') != std::string::npos) return 0;
  // The standard has no way to write a doctype with quotes in its addresses.
  for (const dom::Node* n = first.firstChild(); n; n = n->nextSibling()) {
    if (n->type() == dom::NodeType::DocumentType && static_cast<const dom::DocumentType*>(n)->systemId.find('"') != std::string::npos) return 0;
  }
  dom::Document second;
  if (const auto again = html::parseXml(second, written)) {
    // Text between ]] and > is escaped, but comments and instructions are not.
    TWB_LOG(Error) << again->message << ": " << written;
    TWB_CHECK(false);
  }
  TWB_CHECK(html::serializeXml(second, true) == written);
  return 0;
}
