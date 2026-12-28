// Correcting games that hard-code a headset's lens geometry into screen-space
// stereo terms.
//
// Some Quest games place a screen-space effect (a flashlight pool, a lens
// flare) at a fixed per-eye screen position instead of projecting a world
// point: the term's center is a constant, mirrored per eye through
// StereoPassIndex. That constant is only right for the lens geometry it was
// tuned on — where "straight ahead" lies in an eye's image depends on that
// eye's frustum angles — so on any other headset the two eyes' copies land on
// different world points and the effect doubles.
//
// Venture cannot reproject the term (it is screen-space by construction), but
// it can translate the constant: compute where straight ahead lies in each eye
// of the host's actual frustum and move the term's center there, keeping the
// game's own per-material variation and animation around it. A host whose
// geometry matches the game's assumption is an exact no-op.
//
// The correction is per game (a bundled record of the geometry and constant
// the game assumes) and off unless the game is listed:
//   VENTURE_VIEW_OFFSET = auto | off | 0 | false   (auto: listed games only;
//                                                   off/0/false: never)
#pragma once
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace venture::library::view_offset {

// The lens geometry and screen-space constant a game's term assumes.
struct Record {
  std::string_view package;
  float ref_out_deg;   // temporal half-angle of the left eye the constant was tuned on
  float ref_in_deg;    // nasal half-angle
  float ref_offset_m;  // per-eye offset from the head center it assumes
  float constant;      // the term's center magnitude in shader space (half NDC)
};

// The bundled record for a package, or nullptr.
const Record* find(std::string_view package);

// One eye's frustum angles in radians, OpenXR order (left/down negative).
struct Fov {
  float left, right, up, down;
};

// Process state. begin() reads VENTURE_VIEW_OFFSET and the bundled table; the
// XR side offers the host's per-eye angles (located views win over remembered
// ones); the Vulkan shader layer calls rewrite() for every guest module, which
// uses the angles known at that moment. Angles offered later reach the modules
// loaded after them. Everything is a no-op until begin() has armed a listed game.
void begin(std::string_view package);
// A listed game with the switch on: it needs the host's angles before it loads
// shaders (xr/view_probe.h).
bool armed();
void offer_located(const Fov& left, const Fov& right);
void offer_remembered(const Fov& left, const Fov& right);

// Word-level correction of one guest shader module. Returns the corrected
// words, or an empty vector when the module stays untouched (switch off, game
// not listed, no host angles yet, no matching term, or the host geometry
// already matches the game's assumption).
std::vector<std::uint32_t> rewrite(std::span<const std::uint32_t> code);

} // namespace venture::library::view_offset
