#include "common/library/view_offset.h"

#include "common/environment.h"
#include "view_offset_module.h"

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

using venture::test::view_offset_module;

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
  const auto m = view_offset_module();
  CHECK(venture::library::view_offset::rewrite(m).empty());
}

TEST_CASE("view-offset: Frame angles move both terms to the computed centers") {
  set_env(nullptr);
  venture::library::view_offset::begin("com.Survios.Midnight");
  venture::library::view_offset::offer_located(kFrameL, kFrameR);
  const auto m = view_offset_module();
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
  const auto m = view_offset_module();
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
  const auto m = view_offset_module();
  const auto out = venture::library::view_offset::rewrite(m);
  REQUIRE(!out.empty());
  CHECK(std::fabs(as_float(out[const_value_index(m, 4)]) - (-0.009424219f)) < 1e-6f);
  CHECK(std::fabs(as_float(out[const_value_index(m, 5)]) - 0.009424219f) < 1e-6f);
  CHECK(std::fabs(as_float(out[const_value_index(m, 6)]) - (-0.095361717f)) < 1e-6f);
  CHECK(std::fabs(as_float(out[const_value_index(m, 7)]) - 0.006566992f) < 1e-6f);
}

TEST_CASE("view-offset: switch off changes nothing") {
  const auto m = view_offset_module();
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
  auto m = view_offset_module();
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
  auto m = view_offset_module();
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
  const auto m = view_offset_module();
  CHECK(venture::library::view_offset::rewrite(m).empty());
}

TEST_CASE("view-offset: no host angles yet defers; a later offer enables the correction") {
  set_env(nullptr);
  venture::library::view_offset::begin("com.Survios.Midnight");
  const auto m = view_offset_module();
  CHECK(venture::library::view_offset::rewrite(m).empty()); // no angles offered yet
  venture::library::view_offset::offer_located(kFrameL, kFrameR);
  CHECK(!venture::library::view_offset::rewrite(m).empty());
}

TEST_CASE("view-offset: remembered angles apply when no located ones exist, located win otherwise") {
  set_env(nullptr);
  venture::library::view_offset::begin("com.Survios.Midnight");
  venture::library::view_offset::offer_remembered(kSym, kSym);
  const auto m = view_offset_module();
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

namespace {
namespace vo = venture::library::view_offset;
// What a module looks like when `l`/`r` are the only angles ever known.
std::vector<std::uint32_t> corrected_for(vo::Fov l, vo::Fov r) {
  vo::begin("com.Survios.Midnight");
  vo::offer_located(l, r);
  return vo::rewrite(view_offset_module());
}
} // namespace

TEST_CASE("view-offset: stored angles equal to the located ones give the same module") {
  set_env(nullptr);
  const auto want = corrected_for(kFrameL, kFrameR);
  vo::begin("com.Survios.Midnight");
  vo::offer_remembered(kFrameL, kFrameR);
  const auto m = view_offset_module();
  CHECK(vo::rewrite(m) == want);
  vo::offer_located(kFrameL, kFrameR);
  CHECK(vo::rewrite(m) == want);
}

TEST_CASE("view-offset: located angles that differ from the stored ones reach later modules") {
  set_env(nullptr);
  const auto stored = corrected_for(kSym, kSym);
  const auto host = corrected_for(kFrameL, kFrameR);
  vo::begin("com.Survios.Midnight");
  vo::offer_remembered(kSym, kSym);
  const auto m = view_offset_module();
  CHECK(vo::rewrite(m) == stored);
  vo::offer_located(kFrameL, kFrameR); // they arrive late
  CHECK(vo::rewrite(m) == host);
}

TEST_CASE("view-offset: with no stored angles, modules after the first located ones are corrected") {
  set_env(nullptr);
  const auto want = corrected_for(kFrameL, kFrameR);
  vo::begin("com.Survios.Midnight");
  const auto m = view_offset_module();
  CHECK(vo::rewrite(m).empty());
  vo::offer_located(kFrameL, kFrameR);
  CHECK(vo::rewrite(m) == want);
}

TEST_CASE("view-offset: another headset's angles reach later modules") {
  set_env(nullptr);
  const auto frame = corrected_for(kFrameL, kFrameR);
  const auto sym = corrected_for(kSym, kSym);
  vo::begin("com.Survios.Midnight");
  const auto m = view_offset_module();
  vo::offer_located(kFrameL, kFrameR);
  CHECK(vo::rewrite(m) == frame);
  vo::offer_located(kSym, kSym);
  CHECK(vo::rewrite(m) == sym);
  vo::offer_located(kQuest3L, kQuest3R); // the geometry the game assumes
  CHECK(vo::rewrite(m).empty());
}

TEST_CASE("view-offset: a change too small to see keeps the module identical") {
  set_env(nullptr);
  vo::begin("com.Survios.Midnight");
  const auto m = view_offset_module();
  vo::offer_located(kFrameL, kFrameR);
  const auto first = vo::rewrite(m);
  REQUIRE(!first.empty());
  vo::offer_located(fov(-59.21f, 50.3f, 49.5f, -59.9f), kFrameR);
  CHECK(vo::rewrite(m) == first);
}

TEST_CASE("view-offset: armed only for a listed game with the switch on") {
  set_env(nullptr);
  vo::begin("com.Survios.Midnight");
  CHECK(vo::armed());
  vo::begin("com.example.other");
  CHECK(!vo::armed());
  set_env("off");
  vo::begin("com.Survios.Midnight");
  CHECK(!vo::armed());
  set_env(nullptr);
  vo::begin("");
}
