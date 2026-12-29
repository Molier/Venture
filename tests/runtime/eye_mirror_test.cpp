#include <doctest/doctest.h>

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <initializer_list>

#include "common/environment.h"
#include "hle/vulkan/eye_mirror.h"

using namespace venture;
namespace {
using Code = std::vector<std::uint32_t>;
constexpr float degree = 3.14159265f / 180;
std::array<XrFovf, 2> eyes(float out, float in) {
  return {{{-out * degree, in * degree, 0.8f, -0.8f}, {-in * degree, out * degree, 0.8f, -0.8f}}};
}
struct Effect {
  float left = -0.13f, right = 0.13f;  // the offset in each eye
  float centre = -0.5f, scale = 1;     // x = FragCoord.x * buffer * scale + centre
  bool select = false;                 // OpSelect instead of FMix
  bool subtract = false;               // offset by OpFSub
  std::uint32_t by_builtin = 4440;     // what picks the eye: ViewIndex
  std::uint32_t component = 0;         // of FragCoord
};
Code module(const Effect& e) {
  Code code{0x07230203, 0x00010300, 0, 50, 0};
  const auto op = [&](std::uint32_t opcode, std::initializer_list<std::uint32_t> words) {
    code.push_back(std::uint32_t(words.size() + 1) << 16 | opcode);
    code.insert(code.end(), words);
  };
  const auto number = [](float v) { return std::bit_cast<std::uint32_t>(v); };
  op(17, {1});                                              // Shader
  op(17, {4439});                                           // MultiView
  op(11, {1, 0x4c534c47, 0x6474732e, 0x3035342e, 0});       // %1 GLSL.std.450
  op(14, {0, 1});
  op(15, {4, 2, 0x6e69616d, 0, 3, 4, 5});                   // fragment %2 "main" %3 %4 %5
  op(16, {2, 7});                                           // OriginUpperLeft
  op(71, {3, 11, e.by_builtin});
  op(71, {3, 14});                                          // Flat
  op(71, {4, 11, 15});                                      // FragCoord
  op(71, {5, 30, 0});
  op(71, {6, 2});                                           // %6 push constants { float }
  op(72, {6, 0, 35, 0});
  op(19, {7});
  op(33, {8, 7});
  op(21, {9, 32, 0});                                       // %9 uint
  op(22, {10, 32});                                         // %10 float
  op(23, {11, 10, 4});
  op(20, {12});                                             // %12 bool
  op(30, {6, 10});
  op(32, {13, 1, 9});
  op(32, {14, 1, 11});
  op(32, {15, 3, 10});
  op(32, {16, 9, 6});
  op(32, {17, 9, 10});
  op(59, {13, 3, 1});
  op(59, {14, 4, 1});
  op(59, {15, 5, 3});
  op(59, {16, 18, 9});
  op(43, {9, 19, 0});
  op(43, {10, 20, number(e.left)});
  op(43, {10, 21, number(e.right)});
  op(43, {10, 22, number(e.centre)});
  op(43, {10, 23, number(e.scale)});
  op(54, {7, 2, 0, 8});
  op(248, {24});
  op(61, {9, 25, 3});
  op(61, {11, 26, 4});
  op(81, {10, 27, 26, e.component});
  op(65, {17, 28, 18, 19});
  op(61, {10, 29, 28});                                     // one over the width
  op(133, {10, 30, 27, 29});
  op(133, {10, 31, 30, 23});
  op(129, {10, 32, 31, 22});                                // %32 x
  if (e.select) {
    op(171, {12, 33, 25, 19});
    op(169, {10, 34, 33, 21, 20});
  } else {
    op(112, {10, 33, 25});
    op(12, {10, 34, 1, 46, 20, 21, 33});
  }
  if (e.subtract) op(131, {10, 35, 32, 34});
  else op(129, {10, 35, 34, 32});
  op(62, {5, 35});
  op(253, {});
  op(56, {});
  return code;
}
// VENTURE_VULKAN_ALIGN_MIRRORED=0 for one scope.
struct AlignOff {
  AlignOff() { set("0"); }
  ~AlignOff() { set(""); }
  static void set(const char* value) {
#ifdef _WIN32
    _putenv_s("VENTURE_VULKAN_ALIGN_MIRRORED", value);
#else
    if (*value) setenv("VENTURE_VULKAN_ALIGN_MIRRORED", value, 1); else unsetenv("VENTURE_VULKAN_ALIGN_MIRRORED");
#endif
    environment::refresh();
  }
};
// How far each eye's x moves in the changed module.
std::array<float, 2> moved(const Code& code) {
  const auto constant = [&](std::uint32_t id) {
    for (std::size_t i = 5; i < code.size(); i += code[i] >> 16)
      if ((code[i] & 0xffff) == 43 && code[i + 2] == id) return std::bit_cast<float>(code[i + 3]);
    return 0.0f;
  };
  const auto left = constant(50);
  return {left, left + constant(51)};
}
}  // namespace

TEST_CASE("Mirrored screen positions move to the host's straight ahead") {
  const auto shift = vulkan::straight_ahead_shift(eyes(50, 45));
  CHECK(shift[0] == doctest::Approx(-0.0775).epsilon(0.01));  // nearer the image's centre than in a Quest 3
  CHECK(shift[1] == -shift[0]);
  for (const bool select : {false, true}) {
    for (const bool subtract : {false, true}) {
      Effect e{.select = select, .subtract = subtract};
      if (subtract) std::swap(e.left, e.right);
      const auto code = module(e);
      const auto out = vulkan::align_mirrored_positions(code, shift);
      REQUIRE_FALSE(out.empty());
      CHECK(out[3] == code[3] + 7);
      // The pool's centre is where x + offset is zero, so it moves against x.
      CHECK(moved(out)[0] == -shift[0]);
      CHECK(moved(out)[1] == doctest::Approx(-shift[1]));
      // Only the addition reads the moved position: %56 in place of %32.
      const Code before = subtract ? Code{0x00050083, 10, 35, 56, 34} : Code{0x00050081, 10, 35, 34, 56};
      CHECK(std::search(out.begin(), out.end(), before.begin(), before.end()) != out.end());
    }
  }
  // Units of half the width: twice the number for the same distance.
  const auto half = vulkan::align_mirrored_positions(
      module({.left = -0.26f, .right = 0.26f, .centre = -1, .scale = 2}), shift);
  REQUIRE_FALSE(half.empty());
  CHECK(moved(half)[0] == -shift[0] * 2);
}

TEST_CASE("Mirrored screen positions stay for a Quest 3, unknown angles and the switch") {
  const std::array<float, 2> none{};
  CHECK(vulkan::straight_ahead_shift(eyes(54, 40)) == none);
  CHECK(vulkan::straight_ahead_shift(std::nullopt) == none);
  CHECK(vulkan::align_mirrored_positions(module({}), none).empty());
  {
    AlignOff off;
    CHECK(vulkan::straight_ahead_shift(eyes(50, 45)) == none);
  }
  CHECK(vulkan::straight_ahead_shift(eyes(50, 45)) != none);
}

TEST_CASE("Shaders that only resemble a mirrored screen position stay as they are") {
  const auto shift = vulkan::straight_ahead_shift(eyes(50, 45));
  const auto stays = [&](const Effect& e) { return vulkan::align_mirrored_positions(module(e), shift).empty(); };
  CHECK_FALSE(stays({}));
  CHECK(stays({.left = -0.13f, .right = 0.12f}));         // not mirrored
  CHECK(stays({.left = 0.13f, .right = -0.13f}));         // the other way round
  CHECK(stays({.left = -0.01f, .right = 0.01f}));         // depth
  CHECK(stays({.left = -0.5f, .right = 0.5f}));           // halves of a double-wide image
  CHECK(stays({.centre = 0}));                            // origin at the image's edge
  CHECK(stays({.component = 1}));                         // vertical
  CHECK(stays({.by_builtin = 7}));                        // not the eye: PrimitiveId
  auto bad = module({});
  bad.push_back(0x00030001);  // truncated instruction
  CHECK(vulkan::align_mirrored_positions(bad, shift).empty());
}
