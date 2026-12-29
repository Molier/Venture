// Some Quest games draw a screen-space effect, such as a flashlight's pool of
// light, at a fixed place in each eye's image, mirrored between the eyes:
//   x = FragCoord.x / width - 0.5 + (eye ? 0.13 : -0.13)
// The number is where straight ahead lies in a Quest 3's images, which reach
// further out than in. In a headset with other angles the two copies fall on
// different points of the world and the effect doubles. Shaders that compute
// such an x get the screen position moved by the difference between the two
// headsets, so x is zero where the host's straight ahead is.
#include "eye_mirror.h"

#include <bit>
#include <cmath>
#include <string_view>

#include "common/environment.h"

namespace venture::vulkan {
namespace {
// SPIR-V opcodes, decorations and storage classes (SPIRV-Headers).
enum : std::uint32_t {
  ExtInstImport = 11,
  ExtInst = 12,
  EntryPoint = 15,
  TypeInt = 21,
  TypeFloat = 22,
  TypeVector = 23,
  TypePointer = 32,
  LastType = 39,
  Constant = 43,
  ConstantComposite = 44,
  Function = 54,
  Variable = 59,
  Load = 61,
  AccessChain = 65,
  InBoundsAccessChain = 66,
  Decorate = 71,
  VectorShuffle = 79,
  CompositeExtract = 81,
  ConvertSToF = 111,
  ConvertUToF = 112,
  FNegate = 127,
  FAdd = 129,
  FSub = 131,
  FMul = 133,
  FDiv = 136,
  VectorTimesScalar = 142,
  Select = 169,
  IEqual = 170,
  INotEqual = 171,
  FragmentModel = 4,
  BuiltIn = 11,
  FragCoord = 15,
  ViewIndex = 4440,
  Uniform = 2,
  PushConstant = 9,
  StorageBuffer = 12,
  FMix = 46,  // GLSL.std.450
};

// The left eye's angles; the right eye's mirror them. No game says which
// headset it was tuned on: Quest 3 is an assumption, as the current Quest with
// the most to gain.
constexpr double reference_out = 54, reference_in = 40;

// Straight ahead in an image, from its centre, as a fraction of its width.
double straight_ahead(double left, double right) {
  const double l = std::tan(left), r = std::tan(right);
  return -(l + r) / (r - l) / 2;
}
double reference_ahead() {
  constexpr double degree = 3.14159265358979323846 / 180;
  return straight_ahead(-reference_out * degree, reference_in * degree);
}

using Words = std::span<const std::uint32_t>;
struct Shader {
  Words code;
  std::uint32_t view = 0, position = 0;  // the ViewIndex and FragCoord variables
  std::uint32_t glsl = 0;
  std::size_t functions = 0;             // the first OpFunction
  std::vector<std::uint32_t> at;         // id -> its instruction; 0 for those not followed
  mutable unsigned steps = 0;            // taken for the current site

  explicit Shader(Words words) : code(words) {}
  // Finds the parts below. False: not a fragment shader that reads both
  // built-ins (nearly every shader; the annotations alone say so), or malformed.
  bool parse() {
    if (code.size() < 5 || code[0] != 0x07230203 || code[3] > 0x3fffff) return false;
    bool fragment = false;
    for (std::size_t i = 5; i < code.size();) {
      const auto count = code[i] >> 16, op = code[i] & 0xffff;
      if (!count || count > code.size() - i) return false;
      const auto w = code.subspan(i, count);
      if (op == EntryPoint && count > 1) fragment |= w[1] == FragmentModel;
      if (op == ExtInstImport && count > 2 && w[2] == 0x4c534c47) glsl = w[1];  // "GLSL"
      if (op == Decorate && count == 4 && w[2] == BuiltIn) {
        if (w[3] == ViewIndex) view = w[1];
        if (w[3] == FragCoord) position = w[1];
      }
      if (op >= TypeInt && op <= LastType && at.empty()) {
        if (!fragment || !view || !position) return false;
        at.resize(code[3]);
      }
      if (op == Function && !functions) functions = i;
      if (const auto id = result(w, op); id && id < at.size()) at[id] = std::uint32_t(i);
      i += count;
    }
    return functions != 0;
  }
  // The id an instruction defines, for the instructions followed here.
  static std::uint32_t result(Words w, std::uint32_t op) {
    switch (op) {
      case TypeInt: case TypeFloat: case TypeVector: case TypePointer:
        return w.size() >= 3 ? w[1] : 0;
      case ExtInst: case Constant: case ConstantComposite: case Variable: case Load: case AccessChain:
      case InBoundsAccessChain: case VectorShuffle: case CompositeExtract: case ConvertSToF: case ConvertUToF:
      case FNegate: case FAdd: case FSub: case FMul: case FDiv: case VectorTimesScalar: case Select: case IEqual:
      case INotEqual:
        return w.size() >= 4 ? w[2] : 0;
      default: return 0;
    }
  }
  struct Definition {
    std::uint32_t op = 0;
    Words w;
    // Word `i`, or 0, which is no id.
    std::uint32_t operator[](std::size_t i) const { return i < w.size() ? w[i] : 0; }
    std::size_t size() const { return w.size(); }
  };
  Definition def(std::uint32_t id) const {
    // A malformed module can define values in a circle: stop there.
    if (id >= at.size() || !at[id] || ++steps > 1000) return {};
    const auto i = at[id];
    return {code[i] & 0xffff, code.subspan(i, code[i] >> 16)};
  }
  bool is_float(std::uint32_t type) const {
    const auto t = def(type);
    return t.op == TypeFloat && t[2] == 32;
  }
  bool is_int(std::uint32_t type) const {
    auto t = def(type);
    if (t.op == TypeVector) t = def(t[2]);
    return t.op == TypeInt && t[2] == 32;
  }
  // The number a constant, or one component of a constant vector, holds.
  std::optional<double> constant(std::uint32_t id, std::uint32_t component = 0) const {
    auto d = def(id);
    if (d.op == ConstantComposite) d = def(d[3 + component]);
    if (d.op != Constant || d.size() != 4) return {};
    if (is_float(d[1])) return std::bit_cast<float>(d[3]);
    if (is_int(d[1])) return double(d[3]);
    return {};
  }
  // The start of a pointer, past its indices.
  std::uint32_t base(std::uint32_t pointer) const {
    const auto d = def(pointer);
    return d.op == AccessChain || d.op == InBoundsAccessChain ? base(d[3]) : pointer;
  }

  // What a value that depends on nothing but the eye is in view `eye`.
  std::optional<double> in_eye(std::uint32_t id, int eye) const {
    const auto d = def(id);
    switch (d.op) {
      case Constant: return constant(id);
      case CompositeExtract: case ConvertSToF: case ConvertUToF: return in_eye(d[3], eye);
      case IEqual: case INotEqual: {
        const auto a = in_eye(d[3], eye), b = in_eye(d[4], eye);
        if (!a || !b) return {};
        return (*a == *b) == (d.op == IEqual);
      }
      case Load: {
        if (d[3] == view) return eye;
        // A whole number from a table with an entry per eye: Unreal keeps the
        // eye's own index in its InstancedView buffer.
        const auto chain = def(d[3]);
        if ((chain.op != AccessChain && chain.op != InBoundsAccessChain) || !is_int(d[1])) return {};
        for (std::size_t i = 4; i < chain.size(); ++i)
          if (def(chain[i]).op != Constant && in_eye(chain[i], eye)) return eye;
        return {};
      }
      default: return {};
    }
  }
  bool opposite(std::uint32_t a, std::uint32_t b) const {
    const auto x = constant(a), y = constant(b);
    if (x && y) return *x == -*y;
    const auto negates = [&](std::uint32_t id, std::uint32_t of) {
      const auto d = def(id);
      return (d.op == FNegate && d[3] == of) ||
             (d.op == FMul && ((d[3] == of && constant(d[4]) == -1) || (d[4] == of && constant(d[3]) == -1)));
    };
    return negates(a, b) || negates(b, a);
  }
  // The left eye's side of a value that changes sign between the eyes, or 0.
  std::uint32_t mirrored(std::uint32_t id) const {
    const auto d = def(id);
    std::uint32_t zero, one, by;
    if (d.op == ExtInst && d[3] == glsl && d[4] == FMix)
      zero = d[5], one = d[6], by = d[7];
    else if (d.op == Select)
      zero = d[5], one = d[4], by = d[3];
    else
      return 0;
    const auto l = in_eye(by, 0), r = in_eye(by, 1);
    if (!l || !r || *l + *r != 1 || *l * *r != 0 || !opposite(zero, one)) return 0;
    return *l == 0 ? zero : one;
  }
  // The part of a value that is written into the shader; the middle of the way
  // for one that moves between two such values. None when the game supplies it
  // all at run time: it may already follow the host's angles.
  std::optional<double> written(std::uint32_t id) const {
    const auto d = def(id);
    switch (d.op) {
      case Constant: return constant(id);
      case FNegate: {
        const auto a = written(d[3]);
        return a ? std::optional(-*a) : a;
      }
      case FMul: {
        const auto a = written(d[3]), b = written(d[4]);
        return a && b ? std::optional(*a * *b) : std::nullopt;
      }
      case FAdd: case FSub: {
        const auto a = written(d[3]), b = written(d[4]);
        if (!a && !b) return {};
        return a.value_or(0) + (d.op == FAdd ? 1 : -1) * b.value_or(0);
      }
      case ExtInst: {
        if (d[3] != glsl || d[4] != FMix) return {};
        const auto a = written(d[5]), b = written(d[6]);
        return a && b ? std::optional((*a + *b) / 2) : std::nullopt;
      }
      default: return {};
    }
  }
  // Read from a buffer or push constants, so the same for the whole image.
  bool uniform(std::uint32_t id) const {
    const auto d = def(id);
    if (d.op == CompositeExtract) return uniform(d[3]);
    if (d.op == VectorShuffle) return uniform(d[3]) && uniform(d[4]);
    if (d.op != Load) return false;
    const auto storage = def(base(d[3]))[3];
    return storage == Uniform || storage == PushConstant || storage == StorageBuffer;
  }
  // FragCoord.x * scale + offset; `scaled` once a uniform scale was applied.
  struct Position {
    double offset = 0;
    bool scaled = false;
  };
  std::optional<Position> screen_x(std::uint32_t id, std::uint32_t component = 0) const {
    const auto d = def(id);
    switch (d.op) {
      case Load: {
        const auto chain = def(d[3]);
        const bool x = d[3] == position ? component == 0
                                        : (chain.op == AccessChain || chain.op == InBoundsAccessChain) &&
                                              chain.size() == 5 && chain[3] == position && constant(chain[4]) == 0;
        return x ? std::optional(Position{}) : std::nullopt;
      }
      case CompositeExtract: return d.size() == 5 ? screen_x(d[3], d[4]) : std::nullopt;
      case VectorShuffle:  // x and y are always in the first of the two vectors
        return d[5 + component] < 2 ? screen_x(d[3], d[5 + component]) : std::nullopt;
      case FMul: case FDiv: case VectorTimesScalar: {
        auto x = screen_x(d[3], component);
        auto by = d[4];
        if (!x && d.op == FMul) x = screen_x(by, component), by = d[3];
        if (!x) return {};
        if (const auto c = constant(by, component)) {
          if (*c <= 0) return {};
          x->offset = d.op == FDiv ? x->offset / *c : x->offset * *c;
        } else if (x->offset == 0 && uniform(by)) {
          x->scaled = true;
        } else {
          return {};
        }
        return x;
      }
      case FAdd: case FSub: {
        auto x = screen_x(d[3], component);
        auto by = d[4];
        if (!x && d.op == FAdd) x = screen_x(by, component), by = d[3];
        if (!x) return {};
        if (const auto c = constant(by, component))
          x->offset += d.op == FAdd ? *c : -*c;
        else if (d.op != FSub || x->scaled || x->offset != 0 || !uniform(by))  // else the viewport's corner
          return {};
        return x;
      }
      default: return {};
    }
  }

  // The width of the image in the units of the screen position `x` that this
  // addition or subtraction offsets by a mirrored value, and `x` itself.
  struct Site {
    double width;
    std::size_t operand;  // the word that names `x`
  };
  std::optional<Site> site(Words w) const {
    const auto op = w[0] & 0xffff;
    if ((op != FAdd && op != FSub) || w.size() != 5 || !is_float(w[1])) return {};
    for (const std::size_t operand : {4, 3}) {
      steps = 0;
      const auto left = mirrored(w[7 - operand]);
      if (!left) continue;
      // The image's centre is the origin: -0.5 in units of the width, -1 in
      // those of half of it. A scale known without the image's size is no width.
      const auto x = screen_x(w[operand]);
      if (!x || !x->scaled || (x->offset != -0.5 && x->offset != -1)) continue;
      const auto offset = written(left);
      if (!offset) continue;
      // Where the sum is zero in the left eye. It must be nearer straight ahead
      // in a Quest 3 than the image's centre: a small mirrored offset is depth,
      // and one the other way round is something else.
      const auto width = -2 * x->offset, zero = (op == FAdd ? -*offset : *offset) / width;
      if (zero > reference_ahead() / 2 && zero < reference_ahead() * 2) return Site{width, operand};
    }
    return {};
  }
};
}  // namespace

std::array<float, 2> straight_ahead_shift(const std::optional<std::array<XrFovf, 2>>& host) {
  const auto* setting = environment::getenv("VENTURE_VULKAN_ALIGN_MIRRORED");
  if (!host || (setting && std::string_view(setting) == "0")) return {};
  std::array<float, 2> shift{};
  for (int eye = 0; eye < 2; ++eye)
    // Only the direction counts. The effect's own distance adds the eye's offset
    // over that distance, which another image width would scale too, but by a
    // few pixels at arm's length and the shader does not say how far it is.
    shift[eye] = float(straight_ahead((*host)[eye].angleLeft, (*host)[eye].angleRight) -
                       (eye ? -1 : 1) * reference_ahead());
  // Less than a pixel either way: a Quest 3, whose angles come rounded.
  if (std::abs(shift[0]) < 2e-4f && std::abs(shift[1]) < 2e-4f) return {};
  return shift;
}

std::vector<std::uint32_t> align_mirrored_positions(std::span<const std::uint32_t> code,
                                                    const std::array<float, 2>& shift) {
  if (shift == std::array<float, 2>{}) return {};
  Shader shader(code);
  if (!shader.parse()) return {};
  const auto view_type = shader.def(shader.def(shader.def(shader.view)[1])[3]);
  if (view_type.op != TypeInt) return {};

  std::vector<std::uint32_t> out, constants;
  std::size_t copied = shader.functions;
  auto bound = code[3];
  for (auto i = shader.functions; i < code.size(); i += code[i] >> 16) {
    const auto w = code.subspan(i, code[i] >> 16);
    const auto site = shader.site(w);
    if (!site) continue;
    // x += left + (right - left) * ViewIndex, for this use of x alone.
    const auto type = w[1], left = bound, step = bound + 1, view = bound + 2, eye = bound + 3, scaled = bound + 4,
               move = bound + 5, moved = bound + 6;
    bound += 7;
    const auto number = [](double v) { return std::bit_cast<std::uint32_t>(float(v)); };
    constants.insert(constants.end(), {4 << 16 | Constant, type, left, number(-shift[0] * site->width),
                                       4 << 16 | Constant, type, step, number((shift[0] - shift[1]) * site->width)});
    out.insert(out.end(), code.begin() + copied, code.begin() + i);
    out.insert(out.end(), {4 << 16 | Load, view_type[1], view, shader.view,
                           4 << 16 | ConvertUToF, type, eye, view,
                           5 << 16 | FMul, type, scaled, eye, step,
                           5 << 16 | FAdd, type, move, left, scaled,
                           5 << 16 | FAdd, type, moved, w[site->operand], move});
    out.insert(out.end(), w.begin(), w.end());
    out[out.size() - w.size() + site->operand] = moved;
    copied = i + w.size();
  }
  if (constants.empty() || bound > 0x3fffff) return {};
  out.insert(out.end(), code.begin() + copied, code.end());
  constants.insert(constants.begin(), code.begin(), code.begin() + shader.functions);
  constants[3] = bound;
  constants.insert(constants.end(), out.begin(), out.end());
  return constants;
}
}  // namespace venture::vulkan
