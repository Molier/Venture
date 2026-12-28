#pragma once
#include <cstdint>
#include <vector>

namespace venture::test {
// A synthetic guest module carrying both mirrored terms plus decoys, in the
// exact shapes the offline validation found in com.Survios.Midnight's modules.
// IDs: 1 ext import, 2 float type, 3 int type, 4..7 the four constants,
// 8 int zero, 9 the pass float, 10 term A FMix, 11 term B FMix,
// 12..15 decoy constants, 16..17 decoy FMixes.
inline std::vector<std::uint32_t> view_offset_module() {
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
} // namespace venture::test
