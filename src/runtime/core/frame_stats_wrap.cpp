// Link wrappers for frame_stats (ld --wrap, venture-runtime on Linux only):
// every call Venture's binary makes to these goes through here, wherever the
// call is written. Off, madvise/mprotect cost one relaxed add more and the XR
// calls one branch more.
#include "core/frame_stats.h"
#include <openxr/openxr.h>
#include <chrono>
#include <cstddef>

namespace {
template <class Call>
auto timed(venture::frame_stats::Host which, Call&& call) {
  if (!venture::frame_stats::enabled()) return call();
  const auto start = std::chrono::steady_clock::now();
  const auto result = call();
  venture::frame_stats::add_host_ns(which,
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
  return result;
}
}  // namespace

extern "C" {
int __real_madvise(void* address, std::size_t size, int advice) noexcept;
int __real_mprotect(void* address, std::size_t size, int protection) noexcept;
XrResult __real_xrWaitFrame(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state);
XrResult __real_xrBeginFrame(XrSession session, const XrFrameBeginInfo* info);
XrResult __real_xrEndFrame(XrSession session, const XrFrameEndInfo* info);

int __wrap_madvise(void* address, std::size_t size, int advice) noexcept {
  venture::frame_stats::count_madvise();
  return __real_madvise(address, size, advice);
}
int __wrap_mprotect(void* address, std::size_t size, int protection) noexcept {
  venture::frame_stats::count_mprotect();
  return __real_mprotect(address, size, protection);
}
XrResult __wrap_xrWaitFrame(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state) {
  return timed(venture::frame_stats::Host::wait, [&] { return __real_xrWaitFrame(session, info, state); });
}
XrResult __wrap_xrBeginFrame(XrSession session, const XrFrameBeginInfo* info) {
  return timed(venture::frame_stats::Host::begin, [&] { return __real_xrBeginFrame(session, info); });
}
XrResult __wrap_xrEndFrame(XrSession session, const XrFrameEndInfo* info) {
  return timed(venture::frame_stats::Host::end, [&] { return __real_xrEndFrame(session, info); });
}
}
