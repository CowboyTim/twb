// Willem van Schaik's PngSuite, http://www.schaik.com/pngsuite/

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>

#include "decoder/image.h"
#include "test.h"

using namespace twb;

namespace {

std::map<std::string, std::vector<uint8_t>> files() {
  std::map<std::string, std::vector<uint8_t>> out;
  for (const auto& e : std::filesystem::directory_iterator(TWB_PNGSUITE)) {
    if (e.path().extension() != ".png") continue;
    std::ifstream in(e.path(), std::ios::binary);
    const std::string bytes(std::istreambuf_iterator<char>(in), {});
    out[e.path().stem()] = {bytes.begin(), bytes.end()};
  }
  return out;
}

}  // namespace

TEST(valid_files) {
  int count = 0;
  for (const auto& [name, bytes] : files()) {
    if (name[0] == 'x' || name == "PngSuite") continue;
    const auto image = decoder::decodeImage(bytes);
    EXPECT(image.has_value());
    if (!image) {
      std::cerr << name << '\n';
      continue;
    }
    ++count;
    uint32_t width = 32, height = 32;
    if (name[0] == 's') width = height = static_cast<uint32_t>(std::stoi(name.substr(1, 2)));
    if (name.starts_with("cdf")) width = 8;
    if (name.starts_with("cdh")) height = 8;
    if (name.starts_with("cds")) width = height = 8;
    if (name.starts_with("PngSuite")) continue;
    EXPECT_EQ(name + ' ' + std::to_string(image->width) + 'x' + std::to_string(image->height),
              name + ' ' + std::to_string(width) + 'x' + std::to_string(height));
    // Every row got decoded: in files without transparency all is opaque.
    const bool transparent = name.starts_with("tb") || name.starts_with("tp1") ||
                             name.starts_with("tm") || name[5] == 'a' ||
                             name.substr(3).find('a') != std::string::npos;
    if (!transparent && !name.starts_with("bg")) {
      bool opaque = true;
      for (size_t i = 3; i < image->rgba.size(); i += 4) opaque &= image->rgba[i] == 255;
      EXPECT_EQ(name + (opaque ? " opaque" : " not opaque"), name + " opaque");
    }
  }
  EXPECT(count > 150);
}

// The suite has these pictures twice: as they are, and interlaced.
TEST(interlacing_makes_no_difference) {
  const auto all = files();
  int compared = 0;
  for (const auto& [name, bytes] : all) {
    if (name.size() < 8 || name[3] != 'n' || (!name.starts_with("bas") && name[0] != 's')) continue;
    std::string twin = name;
    twin[3] = 'i';
    const auto other = all.find(twin);
    if (other == all.end()) continue;
    const auto a = decoder::decodeImage(bytes), b = decoder::decodeImage(other->second);
    EXPECT_EQ(name + (a && b && a->rgba == b->rgba ? " same" : " differs"), name + " same");
    ++compared;
  }
  EXPECT_EQ(compared, 15 + 18);
}

TEST(corrupt_files) {
  int count = 0;
  for (const auto& [name, bytes] : files()) {
    if (name[0] != 'x') continue;
    ++count;
    const auto image = decoder::decodeImage(bytes);
    // Of these two only a checksum is wrong, after or among the pixels.
    if (image && !name.starts_with("xcs")) {
      EXPECT_EQ(name, "rejected");
    }
  }
  EXPECT_EQ(count, 14);
}
