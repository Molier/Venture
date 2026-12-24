#include "common/library/view_offset.h"

#include "common/environment.h"
#include "common/log.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cmath>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace venture::library::view_offset {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kDegrees = kPi / 180.0;
// A centre or shift that moves by less than this keeps the value in use: half
// NDC, so 1.5 pixels across a 3000 pixel eye.
constexpr double kCentreTolerance = 5e-4;

// Bundled records: games whose screen-space stereo terms hard-code a lens
// geometry, with the geometry and constant they assume. Verified entries
// only; unlisted games are never touched.
//
// com.Survios.Midnight (Alien: Rogue Incursion) tunes its flashlight pool to
// the Quest 3's native left-eye frustum (54 deg out / 40 deg in, 0.032 m eye
// offset); its shader constant is the float32 literal 0.1300048828125 (half
// NDC), i.e. where straight ahead lies in a Quest 3 left-eye image at the
// nominal distance derived below.
constexpr Record kRecords[] = {
    {"com.Survios.Midnight", 54.0f, 40.0f, 0.032f, 0.1300048828125f},
};

enum class Source { none, remembered, located };

struct State {
  bool begun = false;
  bool armed = false;
  Record record{};
  std::array<std::optional<Fov>, 2> located, remembered;
  bool has_constants = false;
  std::uint32_t changes = 0;  // times the constants moved after first use
  float cL = 0, cR = 0;  // shader space (half NDC)
  double delta = 0;      // term-B endpoint shift, kept in double for exact adds
  std::uint64_t patched = 0;
};

State& state() {
  static State s;
  return s;
}
std::mutex& mutex() {
  static std::mutex m;
  return m;
}

double radians(float degrees) { return double(degrees) * kDegrees; }

// NDC x of the world point straight ahead at distance d_nom, seen from an eye
// at head-x p whose frustum spans [aL, aR] (radians, aL < 0 < aR).
double straight_ahead_ndc(double aL, double aR, double p, double d_nom) {
  const double tL = std::tan(aL), tR = std::tan(aR);
  return -2.0 * tL / (tR - tL) - 1.0 - (p / d_nom) * 2.0 / (tR - tL);
}

// The distance at which the record's reference geometry reproduces the game's
// constant exactly, so a host with that geometry is an exact no-op.
double nominal_distance(const Record& r) {
  const double aL = -radians(r.ref_out_deg), aR = radians(r.ref_in_deg);
  const double tL = std::tan(aL), tR = std::tan(aR);
  const double x0 = -2.0 * tL / (tR - tL) - 1.0;
  const double target = 2.0 * double(r.constant); // NDC
  return double(r.ref_offset_m) * 2.0 / (tR - tL) / (target - x0);
}

struct Constants {
  float cL, cR;   // shader space (half NDC)
  double delta_d; // term-B endpoint shift
  Source source;
  Fov left, right;
};

// Per-eye shader-space centers and the term-B endpoint shift from the host's
// per-eye angles. Eye 0 sits at -ref_offset, eye 1 at +ref_offset (the offset
// the game assumes; the parallax term is insensitive to the real offset).
// Located angles win over remembered ones.
std::optional<Constants> compute(const State& s) {
  const Fov* fovs[2];
  Source src = Source::none;
  if (s.located[0] && s.located[1]) {
    fovs[0] = &*s.located[0]; fovs[1] = &*s.located[1]; src = Source::located;
  } else if (s.remembered[0] && s.remembered[1]) {
    fovs[0] = &*s.remembered[0]; fovs[1] = &*s.remembered[1]; src = Source::remembered;
  } else {
    return std::nullopt;
  }
  const Record& r = s.record;
  const double d = nominal_distance(r);
  const double xL = straight_ahead_ndc(fovs[0]->left, fovs[0]->right, -double(r.ref_offset_m), d);
  const double xR = straight_ahead_ndc(fovs[1]->left, fovs[1]->right, +double(r.ref_offset_m), d);
  // Term B's mirror structure (mix(_126, -_126, pass)) allows only an
  // anti-symmetric shift; this is the least-squares fit of the two eyes'
  // needed shifts, exact when the eyes are mirror images.
  const double delta = double(r.constant) + (xR - xL) / 4.0;
  return Constants{float(xL / 2.0), float(xR / 2.0), delta, src, *fovs[0], *fovs[1]};
}

// SPIR-V word-level pattern (validated offline against all 1050 modules of
// com.Survios.Midnight build 526346):
//  - term A: OpExtInst FMix(Cneg, Cpos, selector) with OpConstant floats
//    -/+0.1300048828125 and selector an OpConvertSToF/OpConvertUToF result
//    (the StereoPassIndex float); the term centers where mix + screen_x = 0,
//    i.e. at -Cneg (left eye) / -Cpos (right eye) in shader space.
//  - term B: the two OpConstants -0.2159423828125 and -0.114013671875 feeding
//    one FMix (the _126 warm-up mix); mix is linear in its constant arguments,
//    so adding delta to both shifts _126 by exactly delta at every warm-up
//    state and translates the term's center without touching its animation.
constexpr std::uint32_t kOpExtInst = 12, kOpConstant = 43;
constexpr std::uint32_t kOpConvertSToF = 111, kOpConvertUToF = 112;
constexpr std::uint32_t kFMix = 46; // GLSL.std.450
// Debug/annotation opcodes: their operand words are not code uses (a literal
// there, e.g. an OpMemberDecorate Offset, can collide with an id), so they are
// not counted at all.
constexpr bool kSkipOp(std::uint32_t op) {
  switch (op) {
    case 5: case 6: case 7: case 8: case 10: case 11: case 14: case 15: case 16: case 17:
    case 71: case 72: case 73: case 74: case 317: case 330: case 332:
      return true;
    default:
      return false;
  }
}

constexpr std::uint32_t kNeg13 = std::bit_cast<std::uint32_t>(-0.1300048828125f);
constexpr std::uint32_t kPos13 = std::bit_cast<std::uint32_t>(0.1300048828125f);
constexpr std::uint32_t kNeg215 = std::bit_cast<std::uint32_t>(-0.2159423828125f);
constexpr std::uint32_t kNeg114 = std::bit_cast<std::uint32_t>(-0.114013671875f);
constexpr float kTolerance = 1e-6f;

std::uint64_t fnv1a64(std::span<const std::uint32_t> code) {
  std::uint64_t hash = 14695981039346656037ull;
  const auto* bytes = reinterpret_cast<const unsigned char*>(code.data());
  for (std::size_t i = 0; i < code.size() * 4; ++i) hash = (hash ^ bytes[i]) * 1099511628211ull;
  return hash;
}

} // namespace

const Record* find(std::string_view package) {
  for (const auto& r : kRecords)
    if (r.package == package) return &r;
  return nullptr;
}

void begin(std::string_view package) {
  std::lock_guard lock(mutex());
  State& s = state();
  // Called from main before the host runtime is initialized, so no angles have
  // been offered yet; the XR side offers them afterwards (located views during
  // the session, the remembered ones when the host is recalled).
  s = State{};
  s.begun = true;
  const Record* r = find(package);
  const char* mode = venture::environment::getenv("VENTURE_VIEW_OFFSET");
  // "off", "0" and "false" all disable, matching the codebase's switch style
  // (e.g. VENTURE_VULKAN_ZERO_INIT_LOCALS in hle/vulkan/shader.cpp).
  const bool off = mode && (std::string_view(mode) == "off" || std::string_view(mode) == "0" ||
                            std::string_view(mode) == "false");
  if (!r) {
    if (mode && *mode)
      log::info("view-offset", "{}: VENTURE_VIEW_OFFSET={} but no bundled record; no correction", package, mode);
    return;
  }
  s.record = *r;
  s.armed = !off;
  log::info("view-offset", "{}: {} screen-space stereo correction (assumes {:.0f}/{:.0f} deg eyes at {} m, constant {}; VENTURE_VIEW_OFFSET={})",
            package, s.armed ? "applying" : "NOT applying (switch off)", r->ref_out_deg, r->ref_in_deg,
            r->ref_offset_m, r->constant, mode && *mode ? mode : "auto");
}

void offer_located(const Fov& left, const Fov& right) {
  std::lock_guard lock(mutex());
  State& s = state();
  if (!s.begun) return;
  s.located[0] = left;
  s.located[1] = right;
}

bool armed() {
  std::lock_guard lock(mutex());
  return state().armed;
}

void offer_remembered(const Fov& left, const Fov& right) {
  std::lock_guard lock(mutex());
  State& s = state();
  if (!s.begun) return;
  s.remembered[0] = left;
  s.remembered[1] = right;
}

std::vector<std::uint32_t> rewrite(std::span<const std::uint32_t> code) {
  std::lock_guard lock(mutex());
  State& s = state();
  if (!s.armed || code.size() < 5) return {};
  const auto k = compute(s);
  if (!k) return {}; // no host angles yet; retry on the next module
  const bool moved = s.has_constants && (std::fabs(k->cL - s.cL) > kCentreTolerance ||
                                         std::fabs(k->cR - s.cR) > kCentreTolerance ||
                                         std::fabs(k->delta_d - s.delta) > kCentreTolerance);
  if (!s.has_constants || moved) {
    if (moved && ++s.changes <= 4)
      log::warn("view-offset", "the host angles changed; modules already loaded keep the earlier values");
    s.cL = k->cL;
    s.cR = k->cR;
    s.delta = k->delta_d;
    s.has_constants = true;
    const auto deg = [](float r) { return r * float(180.0 / kPi); };
    if (s.changes <= 4)
      log::info("view-offset", "host angles ({}): left {:.1f}/{:.1f}/{:.1f}/{:.1f} right {:.1f}/{:.1f}/{:.1f}/{:.1f} deg -> centers {:.6f}/{:.6f} shader (NDC {:.6f}/{:.6f}), term-B shift {:+.6f}",
                k->source == Source::located ? "located" : "remembered", deg(k->left.left), deg(k->left.right),
                deg(k->left.up), deg(k->left.down), deg(k->right.left), deg(k->right.right), deg(k->right.up),
                deg(k->right.down), s.cL, s.cR, 2 * s.cL, 2 * s.cR, s.delta);
  }
  std::vector<std::uint32_t> w(code.begin(), code.end());
  const std::uint32_t bound = w[3];
  struct Def {
    std::uint32_t index, op;
  };
  std::unordered_map<std::uint32_t, Def> defs;
  std::unordered_map<std::uint32_t, std::uint32_t> const_val;
  for (std::size_t i = 5; i < w.size();) {
    const std::uint32_t count = w[i] >> 16, op = w[i] & 0xFFFF;
    if (count == 0 || i + count > w.size()) break;
    if ((op == kOpExtInst || op == kOpConstant || op == kOpConvertSToF || op == kOpConvertUToF) && count >= 3)
      defs[w[i + 2]] = Def{std::uint32_t(i), op};
    if (op == kOpConstant && count == 4) const_val[w[i + 2]] = w[i + 3];
    i += count;
  }
  // Reference count per id over the instruction stream: every word below the
  // id bound in every non-debug instruction, from word 1 on. Counting from
  // word 1 (not word 3) is what makes the guard sound: result-less
  // instructions (OpStore, OpCopyMemory, OpReturnValue, OpBranch, ...) keep
  // their operands at words 1-2, and a use hidden there must still be seen.
  // A matched constant's own OpConstant contributes exactly one counted word
  // (its result id at word 2), so "referenced exactly once" is count == 2.
  // Literal words that collide with an id only inflate the count, which skips
  // the patch (the safe direction); a real code use can never be missed,
  // because every id operand is stored as its id word.
  std::unordered_map<std::uint32_t, std::uint32_t> uses;
  for (std::size_t i = 5; i < w.size();) {
    const std::uint32_t count = w[i] >> 16, op = w[i] & 0xFFFF;
    if (count == 0 || i + count > w.size()) break;
    if (!kSkipOp(op))
      for (std::size_t j = i + 1; j < i + count; ++j)
        if (w[j] < bound) ++uses[w[j]];
    i += count;
  }
  const auto val = [&](std::uint32_t id) -> std::uint32_t {
    const auto it = const_val.find(id);
    return it == const_val.end() ? 0 : it->second;
  };
  const auto def = [&](std::uint32_t id) -> const Def* {
    const auto it = defs.find(id);
    return it == defs.end() ? nullptr : &it->second;
  };
  const auto use_count = [&](std::uint32_t id) {
    const auto it = uses.find(id);
    return it == uses.end() ? 0u : it->second;
  };
  std::uint32_t changed = 0;
  for (std::size_t i = 5; i < w.size();) {
    const std::uint32_t count = w[i] >> 16, op = w[i] & 0xFFFF;
    if (count == 0 || i + count > w.size()) break;
    if (op == kOpExtInst && count == 8 && w[i + 4] == kFMix) {
      const std::uint32_t a1 = w[i + 5], a2 = w[i + 6], a3 = w[i + 7];
      const std::uint32_t v1 = val(a1), v2 = val(a2);
      const Def* d3 = def(a3);
      const bool is_conv = d3 && (d3->op == kOpConvertSToF || d3->op == kOpConvertUToF);
      // Term A: mirrored literal constants around the pass selector.
      if (v1 == kNeg13 && v2 == kPos13 && is_conv) {
        const float new_neg = -s.cL, new_pos = -s.cR;
        if (std::fabs(new_neg - std::bit_cast<float>(kNeg13)) > kTolerance ||
            std::fabs(new_pos - std::bit_cast<float>(kPos13)) > kTolerance) {
          const Def* d1 = def(a1);
          const Def* d2 = def(a2);
          if (d1 && d2 && d1->op == kOpConstant && d2->op == kOpConstant && use_count(a1) == 2 && use_count(a2) == 2) {
            w[d1->index + 3] = std::bit_cast<std::uint32_t>(new_neg);
            w[d2->index + 3] = std::bit_cast<std::uint32_t>(new_pos);
            changed += 2;
          } else {
            log::warn("view-offset", "module {:016x}: term-A constants are shared or not plain constants; left untouched", fnv1a64(code));
          }
        }
      }
      // Term B: the warm-up mix's endpoint constants (either order).
      if ((v1 == kNeg215 && v2 == kNeg114) || (v1 == kNeg114 && v2 == kNeg215)) {
        if (std::fabs(s.delta) > kTolerance) {
          const Def* d1 = def(a1);
          const Def* d2 = def(a2);
          if (d1 && d2 && d1->op == kOpConstant && d2->op == kOpConstant && use_count(a1) == 2 && use_count(a2) == 2) {
            // double add, single rounding, as validated offline
            w[d1->index + 3] = std::bit_cast<std::uint32_t>(float(double(std::bit_cast<float>(v1)) + s.delta));
            w[d2->index + 3] = std::bit_cast<std::uint32_t>(float(double(std::bit_cast<float>(v2)) + s.delta));
            changed += 2;
          } else {
            log::warn("view-offset", "module {:016x}: term-B endpoint constants are shared or not plain constants; left untouched", fnv1a64(code));
          }
        }
      }
    }
    i += count;
  }
  if (!changed) return {};
  ++s.patched;
  log::info("view-offset", "corrected module {:016x} ({} words; {} modules so far)", fnv1a64(code), changed, s.patched);
  return w;
}

} // namespace venture::library::view_offset
