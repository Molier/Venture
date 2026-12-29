#pragma once
#include <openxr/openxr.h>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace venture::vulkan {
// How far straight ahead lies from where a Quest 3 has it in each eye's image,
// as a fraction of the image's width. Exactly zero for a Quest 3's own angles,
// for unknown ones and with VENTURE_VULKAN_ALIGN_MIRRORED=0.
std::array<float, 2> straight_ahead_shift(const std::optional<std::array<XrFovf, 2>>& host);
// Moves the screen positions a fragment shader mirrors between the eyes by
// `shift` (see eye_mirror.cpp). Empty means no change.
std::vector<std::uint32_t> align_mirrored_positions(std::span<const std::uint32_t> code,
                                                    const std::array<float, 2>& shift);
}  // namespace venture::vulkan
