// The startup view-angle probe (xr/view_probe.h) over the mock runtime: a
// corrected game's first shader module already has the host's angles.
#include "../mock_openxr_runtime/control.h"
#include "../view_offset_module.h"
#include "common/library/view_offset.h"
#include "xr/host_xr.h"
#include "xr/sanitize.h"
#include "xr/session.h"
#include "xr/view_probe.h"
#include <doctest/doctest.h>
#include <array>
#include <limits>

namespace {
namespace vo = venture::library::view_offset;
constexpr const char *kGame = "com.Survios.Midnight";
// Half angles in degrees: left, right, up, down.
using Degrees = std::array<float, 4>;
constexpr Degrees kWide{-59.2f, 50.3f, 49.5f, -59.9f};
constexpr Degrees kNarrow{-45.8f, 45.8f, 45.8f, -45.8f};
vo::Fov radians(const Degrees &d) {
  constexpr float k = 3.14159265358979f / 180;
  return {d[0] * k, d[1] * k, d[2] * k, d[3] * k};
}
// The headset the mock wears, both eyes alike, until it goes out of scope.
struct Headset {
  explicit Headset(const Degrees &d) { wear(d); }
  ~Headset() {
    const MockXrScript script;
    ventureMockXrSetScript(&script);
    vo::begin("");
  }
  void wear(const Degrees &d) {
    MockXrScript script;
    const auto f = radians(d);
    script.view_fov = std::array{f.left, f.right, f.up, f.down};
    ventureMockXrSetScript(&script);
  }
};
// The module as it is when these are the only angles ever known.
std::vector<std::uint32_t> corrected_for(const Degrees &d) {
  vo::begin(kGame);
  vo::offer_located(radians(d), radians(d));
  return vo::rewrite(venture::test::view_offset_module());
}
// One start of the game: what its first shader module becomes.
std::vector<std::uint32_t> first_module(const Degrees *stored) {
  vo::begin(kGame);
  if (stored) vo::offer_remembered(radians(*stored), radians(*stored));
  CHECK(venture::xr::offer_startup_view_angles());
  return vo::rewrite(venture::test::view_offset_module());
}
}  // namespace

TEST_CASE("view-offset startup: with no stored angles the first module has the host's") {
  Headset headset(kWide);
  const auto want = corrected_for(kWide);
  REQUIRE(!want.empty());
  CHECK(first_module(nullptr) == want);
}

TEST_CASE("view-offset startup: stored angles equal to the host's change nothing") {
  Headset headset(kWide);
  const auto want = corrected_for(kWide);
  CHECK(first_module(&kWide) == want);
}

TEST_CASE("view-offset startup: stored angles from another headset are replaced") {
  Headset headset(kWide);
  const auto want = corrected_for(kWide);
  CHECK(first_module(&kNarrow) == want);
}

TEST_CASE("view-offset startup: a headset changed between starts is picked up") {
  Headset headset(kWide);
  const auto wide = corrected_for(kWide);
  const auto narrow = corrected_for(kNarrow);
  CHECK(first_module(nullptr) == wide);
  headset.wear(kNarrow);
  CHECK(first_module(&kWide) == narrow);
}

TEST_CASE("view-offset startup: the game opens its own session afterwards") {
  Headset headset(kWide);
  vo::begin(kGame);
  REQUIRE(venture::xr::offer_startup_view_angles());
  auto &host = venture::xr::host_xr();
  XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
  CHECK(::xrPollEvent(host.instance, &event) == XR_EVENT_UNAVAILABLE);
  auto &session = venture::xr::session();
  std::lock_guard lock(session.mutex);
  REQUIRE(session.create(venture::xr::SessionOwner::openxr) == XR_SUCCESS);
  CHECK(session.destroy(venture::xr::SessionOwner::openxr) == XR_SUCCESS);
}

TEST_CASE("view-offset startup: no session is opened for an unlisted game") {
  Headset headset(kWide);
  vo::begin("com.example.other");
  CHECK_FALSE(venture::xr::offer_startup_view_angles());
}

TEST_CASE("view-offset: a replaced undefined field of view is not taken as the host's") {
  Headset headset(kWide);
  vo::begin(kGame);
  XrViewState state{XR_TYPE_VIEW_STATE};
  std::array<XrView, 2> views{{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}}};
  for (auto &view : views) {
    view.pose.orientation.w = 1;
    view.fov.angleLeft = std::numeric_limits<float>::quiet_NaN();
  }
  venture::xr::sanitize_views(state, 2, views.data());
  CHECK(vo::rewrite(venture::test::view_offset_module()).empty());
  venture::xr::forget_located_stereo_fov();
}
