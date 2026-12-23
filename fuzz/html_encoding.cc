#include "base/log.h"
#include "html/encoding.h"

namespace {

bool isValidUtf8(std::string_view s) {
  return twb::html::decodeText({reinterpret_cast<const uint8_t*>(s.data()), s.size()}, "utf-8") ==
         (s.starts_with("\uFEFF") ? s.substr(3) : s);
}

}  // namespace

// The first byte chooses the HTTP charset, the second the size of the pieces for
// a second run, which must give the same text.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace twb::html;
  constexpr const char* kLabels[] = {"",       "utf-8",       "utf-16le",   "utf-16be",
                                     "big5",   "euc-kr",      "euc-jp",     "shift_jis",
                                     "gbk",    "iso-2022-jp", "latin1",     "windows-1251",
                                     "hz-gb-2312"};
  if (size < 2) return 0;
  const std::span<const uint8_t> input(data + 2, size - 2);
  const char* label = kLabels[data[0] % std::size(kLabels)];
  const size_t step = data[1] % 32 + size_t{1};

  DocumentDecoder whole(label);
  std::string text = whole.write(input);
  text += whole.finish();
  DocumentDecoder split(label);
  std::string splitText;
  for (size_t i = 0; i < input.size(); i += step) {
    splitText += split.write(input.subspan(i, std::min(step, input.size() - i)));
  }
  splitText += split.finish();
  TWB_CHECK(text == splitText && whole.encoding() == split.encoding());
  TWB_CHECK(encodingFromLabel(whole.encoding()) == whole.encoding());
  TWB_CHECK(isValidUtf8(text));
  return 0;
}
