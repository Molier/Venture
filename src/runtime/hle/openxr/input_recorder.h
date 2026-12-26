#pragma once
#include "common/environment.h"
#include "common/log.h"
#include "core/wait.h"
#include "xr/api.h"
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace venture::hle::openxr::controls {
// VENTURE_XR_INPUT_LOG=<file>: one CSV row per xrSyncActions with what the game is given: the head and
// both controllers' aim and grip poses in STAGE, and their inputs. tools/input_log_to_timeline.py makes a
// VENTURE_MOCK_INPUT timeline of it, so a worn session can be repeated on the mock runtime.
// The game's thread locates the poses and appends to a buffer; a thread of its own writes the file twice a second.
class InputRecorder {
 public:
  struct Hand {
    bool active = false;
    float trigger = 0, squeeze = 0;
    XrVector2f stick{};
    // 1 stick click, 2 stick touch, 4 X/A, 8 X/A touch, 16 Y/B, 32 Y/B touch, 64 menu, 128 trigger touch, 256 thumb rest.
    unsigned buttons = 0;
  };
  static InputRecorder* get() {
    static InputRecorder* const recorder = []() -> InputRecorder* {
      const char* path = venture::environment::getenv("VENTURE_XR_INPUT_LOG");
      if (!path || !*path) return nullptr;
      std::FILE* file = std::fopen(path, "w");
      if (!file) {
        log::warn("xr", "Input log: cannot open {}", path);
        return nullptr;
      }
      log::info("xr", "Input log: {}", path);
      return new InputRecorder(file);  // for the life of the process
    }();
    return recorder;
  }
  void record(XrSession session, XrTime now, bool focused, XrAction aim, XrAction grip,
              const std::array<XrPath, 2>& hands, const std::array<Hand, 2>& state) {
    const auto start = venture::monotonic_ns();
    if (session != session_) open_spaces(session, aim, grip, hands);
    Row row;
    row.t_ns = start;
    row.focused = focused;
    row.hands = state;
    if (stage_ && now)
      for (std::size_t i = 0; i < row.poses.size(); ++i) {
        XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
        constexpr auto valid = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
        if (spaces_[i] && XR_SUCCEEDED(::xrLocateSpace(spaces_[i], stage_, now, &location)) &&
            (location.locationFlags & valid) == valid) {
          row.poses[i] = location.pose;
          row.valid |= 1u << i;
        }
      }
    row.cost_ns = venture::monotonic_ns() - start;
    std::lock_guard lock(mutex_);
    rows_.push_back(row);
  }

 private:
  struct Row {
    std::int64_t t_ns = 0, cost_ns = 0;
    bool focused = false;
    unsigned valid = 0;  // a bit per pose
    std::array<XrPosef, 6> poses{};  // head, left aim, left grip, right aim, right grip, LOCAL's origin
    std::array<Hand, 2> hands{};
  };
  explicit InputRecorder(std::FILE* file) : file_(file) {
    rows_.reserve(512);
    std::fputs("t_ns,focused,cost_ns,valid", file_);
    for (const char* pose : {"head", "left_aim", "left_grip", "right_aim", "right_grip", "local"})
      for (const char* part : {"px", "py", "pz", "qx", "qy", "qz", "qw"}) std::fprintf(file_, ",%s_%s", pose, part);
    for (const char* hand : {"left", "right"})
      for (const char* part : {"active", "trigger", "squeeze", "stick_x", "stick_y", "buttons"})
        std::fprintf(file_, ",%s_%s", hand, part);
    std::fputc('\n', file_);
    std::fflush(file_);
    std::thread([this] { write_rows(); }).detach();
  }
  void open_spaces(XrSession session, XrAction aim, XrAction grip, const std::array<XrPath, 2>& hands) {
    session_ = session;
    stage_ = {};
    spaces_ = {};  // the earlier session took its spaces with it
    const auto reference = [&](XrReferenceSpaceType type) {
      const XrReferenceSpaceCreateInfo info{XR_TYPE_REFERENCE_SPACE_CREATE_INFO, nullptr, type, {{0, 0, 0, 1}, {}}};
      XrSpace space{};
      return XR_SUCCEEDED(::xrCreateReferenceSpace(session, &info, &space)) ? space : XrSpace{};
    };
    const auto controller = [&](XrAction action, XrPath hand) {
      const XrActionSpaceCreateInfo info{XR_TYPE_ACTION_SPACE_CREATE_INFO, nullptr, action, hand, {{0, 0, 0, 1}, {}}};
      XrSpace space{};
      return action && XR_SUCCEEDED(::xrCreateActionSpace(session, &info, &space)) ? space : XrSpace{};
    };
    stage_ = reference(XR_REFERENCE_SPACE_TYPE_STAGE);
    spaces_ = {reference(XR_REFERENCE_SPACE_TYPE_VIEW), controller(aim, hands[0]), controller(grip, hands[0]),
               controller(aim, hands[1]), controller(grip, hands[1]), reference(XR_REFERENCE_SPACE_TYPE_LOCAL)};
    if (!stage_) log::warn("xr", "Input log: the host has no STAGE space, so poses are missing");
  }
  void write_rows() {
    std::vector<Row> rows;
    rows.reserve(512);
    for (;;) {
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
      {
        std::lock_guard lock(mutex_);
        rows.swap(rows_);
      }
      for (const auto& row : rows) {
        std::fprintf(file_, "%lld,%d,%lld,%u", static_cast<long long>(row.t_ns), row.focused ? 1 : 0,
                     static_cast<long long>(row.cost_ns), row.valid);
        for (const auto& [q, p] : row.poses)
          std::fprintf(file_, ",%.5f,%.5f,%.5f,%.6f,%.6f,%.6f,%.6f", p.x, p.y, p.z, q.x, q.y, q.z, q.w);
        for (const auto& hand : row.hands)
          std::fprintf(file_, ",%d,%.4f,%.4f,%.4f,%.4f,%u", hand.active ? 1 : 0, hand.trigger, hand.squeeze,
                       hand.stick.x, hand.stick.y, hand.buttons);
        std::fputc('\n', file_);
      }
      std::fflush(file_);
      rows.clear();
    }
  }
  std::FILE* file_;
  std::mutex mutex_;
  std::vector<Row> rows_;
  XrSession session_{};
  XrSpace stage_{};
  std::array<XrSpace, 6> spaces_{};
};
}  // namespace venture::hle::openxr::controls
