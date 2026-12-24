#include "common/library/view_offset.h"

#include "common/environment.h"

#include <doctest/doctest.h>

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace {

constexpr float kPi = 3.14159265358979f;
float rad(float deg) { return deg * kPi / 180.0f; }

void set_env(const char* value) {
  if (value)
    setenv("VENTURE_VIEW_OFFSET", value, 1);
  else
    unsetenv("VENTURE_VIEW_OFFSET");
  venture::environment::refresh();
}

// A synthetic guest module carrying both mirrored terms plus decoys, in the
// exact shapes the offline validation found in com.Survios.Midnight's modules.
// IDs: 1 ext import, 2 float type, 3 int type, 4..7 the four constants,
// 8 int zero, 9 the pass float, 10 term A FMix, 11 term B FMix,
// 12..15 decoy constants, 16..17 decoy FMixes.
std::vector<std::uint32_t> module() {
  std::vector<std::uint32_t> w = {
      0x07230203, 0x00010000, 0, 64, 0, // header: magic, version, generator, bound, schema
      (2u << 16) | 17, 1,               // OpCapability Shader
      (6u << 16) | 11, 1, 0x4c534c47, 0x6474732e, 0x3034352e, 0, // OpExtInstImport %1 "GLSL.std.450"
      (3u << 16) | 14, 0, 1,            // OpMemoryModel Logical GLSL450
      (3u << 16) | 22, 2, 32,           // OpTypeFloat %2 32
      (4u << 16) | 21, 3, 32, 1,        // OpTypeInt %3 32 signed
      (4u << 16) | 43, 2, 4, 0xbe052000, // OpConstant %4 -0.1300048828125
      (4u << 16) | 43, 2, 5, 0x3e052000, // OpConstant %5 +0.1300048828125
      (4u << 16) | 43, 2, 6, 0xbe5d2000, // OpConstant %6 -0.2159423828125
      (4u << 16) | 43, 2, 7, 0xbde98000, // OpConstant %7 -0.114013671875
      (4u << 16) | 43, 3, 8, 0,         // OpConstant %8 int 0
      (4u << 16) | 111, 2, 9, 8,        // OpConvertSToF %9 %8 (the pass float)
      (8u << 16) | 12, 2, 10, 1, 46, 4, 5, 9,  // term A: FMix(%4, %5, %9)
      (8u << 16) | 12, 2, 11, 1, 46, 6, 7, 9,  // term B: FMix(%6, %7, %9)
      (4u << 16) | 43, 2, 12, 0x3e052000, // decoy constant %12 +0.13 (own id)
      (8u << 16) | 12, 2, 16, 1, 46, 12, 12, 9, // decoy: both +0.13, same id twice
      (4u << 16) | 43, 2, 13, 0x3f000000, // decoy constant %13 +0.5
      (4u << 16) | 43, 2, 14, 0x3e800000, // decoy constant %14 +0.25
      (8u << 16) | 12, 2, 17, 1, 46, 13, 14, 9, // decoy: unrelated constants
  };
  return w;
}

float as_float(std::uint32_t bits) { return std::bit_cast<float>(bits); }

venture::library::view_offset::Fov fov(float l, float r, float u, float d) {
  return {rad(l), rad(r), rad(u), rad(d)};
}

const venture::library::view_offset::Fov kQuest3L = fov(-54.f, 40.f, 43.98f, -54.27f);
const venture::library::view_offset::Fov kQuest3R = fov(-40.f, 54.f, 43.98f, -54.27f);
const venture::library::view_offset::Fov kFrameL = fov(-59.2f, 50.3f, 49.5f, -59.9f);
const venture::library::view_offset::Fov kFrameR = fov(-50.2f, 59.1f, 49.6f, -59.7f);
const venture::library::view_offset::Fov kMockL = fov(-59.2f, 50.3f, 49.5f, -59.9f);
const venture::library::view_offset::Fov kMockR = fov(-50.3f, 59.2f, 49.5f, -59.9f);
const venture::library::view_offset::Fov kSym = fov(-45.8f, 45.8f, 45.8f, -45.8f);

// Word index of an OpConstant's value word, found by scanning (robust to
// layout edits above).
std::size_t const_value_index(const std::vector<std::uint32_t>& w, std::uint32_t id) {
  for (std::size_t i = 5; i < w.size();) {
    const std::uint32_t count = w[i] >> 16, op = w[i] & 0xFFFF;
    if (count == 0 || i + count > w.size()) break;
    if (op == 43 && count == 4 && w[i + 2] == id) return i + 3;
    i += count;
  }
  REQUIRE(false);
  return 0;
}

std::size_t diff_words(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b) {
  REQUIRE(a.size() == b.size());
  std::size_t n = 0;
  for (std::size_t i = 0; i < a.size(); ++i)
    if (a[i] != b[i]) ++n;
  return n;
}

} // namespace

TEST_CASE("view-offset: Quest 3 host angles are an exact no-op") {
  set_env(nullptr);
  venture::library::view_offset::begin("com.Survios.Midnight");
  venture::library::view_offset::offer_located(kQuest3L, kQuest3R);
  const auto m = module();
  CHECK(venture::library::view_offset::rewrite(m).empty());
}

TEST_CASE("view-offset: Frame angles move both terms to the computed centers") {
  set_env(nullptr);
  venture::library::view_offset::begin("com.Survios.Midnight");
  venture::library::view_offset::offer_located(kFrameL, kFrameR);
  const auto m = module();
  const auto out = venture::library::view_offset::rewrite(m);
  REQUIRE(!out.empty());
  CHECK(diff_words(m, out) == 4);
  // expected values from the offline-validated formula (d_nom = 1.650993 m)
  CHECK(std::fabs(as_float(out[const_value_index(m, 4)]) - (-0.088787392f)) < 1e-6f);
  CHECK(std::fabs(as_float(out[const_value_index(m, 5)]) - 0.088712125f) < 1e-6f);
  CHECK(std::fabs(as_float(out[const_value_index(m, 6)]) - (-0.174687251f)) < 1e-6f);
  CHECK(std::fabs(as_float(out[const_value_index(m, 7)]) - (-0.072758548f)) < 1e-6f);
  // decoys untouched
  CHECK(out[const_value_index(m, 12)] == m[const_value_index(m, 12)]);
  CHECK(out[const_value_index(m, 13)] == m[const_value_index(m, 13)]);
}

TEST_CASE("view-offset: mirrored 59.2/50.3 mock angles") {
  set_env(nullptr);
  venture::library::view_offset::begin("com.Survios.Midnight");
  venture::library::view_offset::offer_located(kMockL, kMockR);
  const auto m = module();
  const auto out = venture::library::view_offset::rewrite(m);
  REQUIRE(!out.empty());
  CHECK(diff_words(m, out) == 4);
  CHECK(std::fabs(as_float(out[const_value_index(m, 4)]) - (-0.088787392f)) < 1e-6f);
  CHECK(std::fabs(as_float(out[const_value_index(m, 5)]) - 0.088787392f) < 1e-6f);
  CHECK(std::fabs(as_float(out[const_value_index(m, 6)]) - (-0.174724892f)) < 1e-6f);
  CHECK(std::fabs(as_float(out[const_value_index(m, 7)]) - (-0.072796181f)) < 1e-6f);
}

TEST_CASE("view-offset: symmetric host moves the center to the parallax-only position") {
  set_env(nullptr);
  venture::library::view_offset::begin("com.Survios.Midnight");
  venture::library::view_offset::offer_located(kSym, kSym);
  const auto m = module();
  const auto out = venture::library::view_offset::rewrite(m);
  REQUIRE(!out.empty());
  CHECK(std::fabs(as_float(out[const_value_index(m, 4)]) - (-0.009424219f)) < 1e-6f);
  CHECK(std::fabs(as_float(out[const_value_index(m, 5)]) - 0.009424219f) < 1e-6f);
  CHECK(std::fabs(as_float(out[const_value_index(m, 6)]) - (-0.095361717f)) < 1e-6f);
  CHECK(std::fabs(as_float(out[const_value_index(m, 7)]) - 0.006566992f) < 1e-6f);
}

TEST_CASE("view-offset: switch off changes nothing") {
  const auto m = module();
  for (const char* value : {"off", "0", "false"}) {
    set_env(value);
    venture::library::view_offset::begin("com.Survios.Midnight");
    venture::library::view_offset::offer_located(kFrameL, kFrameR);
    CHECK(venture::library::view_offset::rewrite(m).empty());
  }
  set_env(nullptr);
}

TEST_CASE("view-offset: a second use hidden in a result-less instruction blocks the patch") {
  set_env(nullptr);
  venture::library::view_offset::begin("com.Survios.Midnight");
  venture::library::view_offset::offer_located(kFrameL, kFrameR);
  auto m = module();
  // OpStore (opcode 62) has no result id, so its operands sit at words 1-2.
  // It references the term-A constant %4 and the term-B endpoint %6 a second
  // time; the use guard must see those uses and leave both terms untouched
  // (counting operands from word 3 on would miss them and patch a shared
  // constant).
  const std::uint32_t extra[] = {
      (3u << 16) | 62, 8, 4, // OpStore %8 %4
      (3u << 16) | 62, 8, 6, // OpStore %8 %6
  };
  m.insert(m.end(), extra, extra + 6);
  CHECK(venture::library::view_offset::rewrite(m).empty());
}

TEST_CASE("view-offset: an annotation literal colliding with an id does not block the patch") {
  set_env(nullptr);
  venture::library::view_offset::begin("com.Survios.Midnight");
  venture::library::view_offset::offer_located(kFrameL, kFrameR);
  auto m = module();
  // OpMemberDecorate (opcode 72, an annotation op) carries the literal 4,
  // which equals the term-A constant's id %4. Annotation words are not code
  // uses, so the patch must still happen (this literal collision appears in
  // 10 of the game's real modules).
  const std::uint32_t extra[] = {
      (5u << 16) | 72, 2, 0, 35, 4, // OpMemberDecorate %2 0 Offset 4
  };
  m.insert(m.end(), extra, extra + 5);
  const auto out = venture::library::view_offset::rewrite(m);
  REQUIRE(!out.empty());
  CHECK(diff_words(m, out) == 4);
}

TEST_CASE("view-offset: unlisted games are never touched") {
  set_env(nullptr);
  venture::library::view_offset::begin("com.example.unlisted");
  venture::library::view_offset::offer_located(kFrameL, kFrameR);
  const auto m = module();
  CHECK(venture::library::view_offset::rewrite(m).empty());
}

TEST_CASE("view-offset: no host angles yet defers; a later offer enables the correction") {
  set_env(nullptr);
  venture::library::view_offset::begin("com.Survios.Midnight");
  const auto m = module();
  CHECK(venture::library::view_offset::rewrite(m).empty()); // no angles offered yet
  venture::library::view_offset::offer_located(kFrameL, kFrameR);
  CHECK(!venture::library::view_offset::rewrite(m).empty());
}

TEST_CASE("view-offset: remembered angles apply when no located ones exist, located win otherwise") {
  set_env(nullptr);
  venture::library::view_offset::begin("com.Survios.Midnight");
  venture::library::view_offset::offer_remembered(kSym, kSym);
  const auto m = module();
  const auto out = venture::library::view_offset::rewrite(m);
  REQUIRE(!out.empty());
  CHECK(std::fabs(as_float(out[const_value_index(m, 4)]) - (-0.009424219f)) < 1e-6f); // symmetric values
  // a later located offer wins for modules not yet loaded
  venture::library::view_offset::begin("com.Survios.Midnight");
  venture::library::view_offset::offer_remembered(kSym, kSym);
  venture::library::view_offset::offer_located(kFrameL, kFrameR);
  const auto out2 = venture::library::view_offset::rewrite(m);
  REQUIRE(!out2.empty());
  CHECK(std::fabs(as_float(out2[const_value_index(m, 4)]) - (-0.088787392f)) < 1e-6f); // frame values
}

TEST_CASE("view-offset: modules without the pattern are returned untouched") {
  set_env(nullptr);
  venture::library::view_offset::begin("com.Survios.Midnight");
  venture::library::view_offset::offer_located(kFrameL, kFrameR);
  std::vector<std::uint32_t> plain = {
      0x07230203, 0x00010000, 0, 16, 0,
      (2u << 16) | 17, 1,
      (3u << 16) | 22, 2, 32,
      (4u << 16) | 43, 2, 3, 0x3f000000,
  };
  CHECK(venture::library::view_offset::rewrite(plain).empty());
}
