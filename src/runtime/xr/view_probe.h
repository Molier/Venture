#pragma once
#include <chrono>

namespace venture::xr {
// Some games' shaders are corrected for the host's lens angles as they load
// (common/library/view_offset.h). They load before the game creates its
// session, and OpenXR reports the angles only through one. For such a game,
// opens a session on the shared device, locates the views once and destroys it
// again. Call before guest code runs. False when no correction is armed or the
// host gave no angles within `limit`; angles remembered from an earlier run then
// apply until the game's own views are located.
bool offer_startup_view_angles(std::chrono::milliseconds limit = std::chrono::seconds(2));
}  // namespace venture::xr
