#include "xr/view_probe.h"

#include <array>
#include <cmath>
#include <mutex>
#include <optional>
#include <thread>

#include "common/library/view_offset.h"
#include "common/log.h"
#include "gfx/gpu_device.h"
#include "xr/clock.h"
#include "xr/host_teardown.h"
#include "xr/host_xr.h"
#include "xr/queue.h"
#include "xr/session.h"

namespace venture::xr {
namespace {
using Clock = std::chrono::steady_clock;
constexpr auto kStep = std::chrono::milliseconds(5);

bool usable(const XrFovf& f) {
  return std::isfinite(f.angleLeft) && std::isfinite(f.angleRight) && std::isfinite(f.angleUp) &&
         std::isfinite(f.angleDown) && f.angleLeft < f.angleRight && f.angleDown < f.angleUp;
}

bool wait_until_ready(XrInstance instance, XrSession session, Clock::time_point deadline) {
  while (Clock::now() < deadline) {
    XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
    const auto result = ::xrPollEvent(instance, &event);
    if (result == XR_EVENT_UNAVAILABLE) {
      std::this_thread::sleep_for(kStep);
      continue;
    }
    if (result != XR_SUCCESS) return false;
    if (event.type != XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) continue;
    const auto& changed = reinterpret_cast<const XrEventDataSessionStateChanged&>(event);
    if (changed.session == session && changed.state == XR_SESSION_STATE_READY) return true;
  }
  return false;
}

std::optional<std::array<XrFovf, 2>> locate(XrSession session, Clock::time_point deadline) {
  XrReferenceSpaceCreateInfo space_info{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
  space_info.poseInReferenceSpace.orientation.w = 1;
  XrSpace space{};  // destroyed with the session
  if (XR_FAILED(::xrCreateReferenceSpace(session, &space_info, &space))) return std::nullopt;
  do {
    XrViewLocateInfo info{XR_TYPE_VIEW_LOCATE_INFO};
    info.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    info.space = space;
    std::int64_t monotonic = 0;
    if (XR_FAILED(clock_sample(&info.displayTime, &monotonic))) return std::nullopt;
    XrViewState state{XR_TYPE_VIEW_STATE};
    std::array<XrView, 2> views{{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}}};
    std::uint32_t count = 0;
    if (XR_SUCCEEDED(::xrLocateViews(session, &info, &state, 2, &count, views.data())) && count == 2 &&
        usable(views[0].fov) && usable(views[1].fov))
      return std::array{views[0].fov, views[1].fov};
    std::this_thread::sleep_for(kStep);
  } while (Clock::now() < deadline);
  return std::nullopt;
}
}  // namespace

bool offer_startup_view_angles(std::chrono::milliseconds limit) {
  if (!library::view_offset::armed()) return false;
  const auto& host = host_xr();
  if (!host.available) return false;
  auto& gpu = gfx::gpu_device();
  if (!gfx::gpu_device_through_xr()) return false;
  std::lock_guard lock(session().mutex);
  if (session().handle) return false;  // its views are located by whoever owns it

  XrGraphicsBindingVulkanKHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR};
  binding.instance = gpu.instance;
  binding.physicalDevice = gpu.physical_device;
  binding.device = gpu.device;
  binding.queueFamilyIndex = gpu.queue_family;
  binding.queueIndex = gpu.queue_index;
  const XrSessionCreateInfo create{XR_TYPE_SESSION_CREATE_INFO, &binding, 0, host.system};
  XrSession probe = XR_NULL_HANDLE;
  XrResult created;
  {
    HostQueueLock queue(true);
    created = queue ? ::xrCreateSession(host.instance, &create, &probe) : XR_ERROR_RUNTIME_FAILURE;
  }
  std::optional<std::array<XrFovf, 2>> fov;
  if (XR_SUCCEEDED(created)) {
    const auto deadline = Clock::now() + limit;
    const XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO, nullptr, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO};
    if (wait_until_ready(host.instance, probe, deadline) && XR_SUCCEEDED(::xrBeginSession(probe, &begin)))
      fov = locate(probe, deadline);
    {
      HostQueueLock queue(true);
      guarded_host_teardown("xrDestroySession", [&] { return ::xrDestroySession(probe); });
    }
    // Nothing about the destroyed session may reach the game's event queue.
    XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
    for (int i = 0; i < 64 && ::xrPollEvent(host.instance, &event) == XR_SUCCESS; ++i)
      event = {XR_TYPE_EVENT_DATA_BUFFER};
  }
  if (!fov) {
    log::warn("view-offset", "the host gave no view angles at startup (xrCreateSession result={}); angles remembered "
                             "from an earlier run apply until the game's views are located", int(created));
    return false;
  }
  const auto convert = [](const XrFovf& f) {
    return library::view_offset::Fov{f.angleLeft, f.angleRight, f.angleUp, f.angleDown};
  };
  log::info("view-offset", "asked the host for its view angles before the game runs");
  library::view_offset::offer_located(convert((*fov)[0]), convert((*fov)[1]));
  return true;
}
}  // namespace venture::xr
