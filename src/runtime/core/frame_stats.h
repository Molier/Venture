// VENTURE_FRAME_STATS=1 (off by default): one CSV row per submitted guest frame
// and one log line per second. VENTURE_FRAME_STATS_CSV=<path> sets the CSV
// (default: "<log file>.frames.csv", or "venture-frames.csv" without a log).
//
// CSV columns; "" means not measured (first row, or the guest ended this frame
// on another thread than the previous one):
//   frame          guest frames submitted successfully so far
//   t_ns           steady clock at the end of the guest's xrEndFrame
//   frame_ms       time since the previous row
//   thread_cpu_ms  CPU time the thread calling xrEndFrame used since the
//                  previous row (CLOCK_THREAD_CPUTIME_ID)
//   xr_*_ms        wall time inside host xrWaitFrame/BeginFrame/EndFrame calls
//                  that returned since the previous row, on any thread
//   guest_submits  guest vkQueueSubmit and vkQueueSubmit2 calls
//   submit_ms      wall time inside those calls, all threads
//   submit_blocked_ms     of submit_ms, the time the caller was not on a CPU
//                         (wall minus its thread CPU time; includes preemption)
//   rt_submit_blocked_ms  the same for threads named RenderThread*
//   binary_wait_submits   those calls with at least one wait on a semaphore
//                         that is not a timeline semaphore
//   minflt, majflt page faults of the xrEndFrame thread
//   madvise, mprotect  calls from Venture's own binary (all threads; not the
//                  driver's or other shared libraries')
// The host XR times and the madvise/mprotect counts come from link wrappers
// (frame_stats_wrap.cpp, Linux venture-runtime only); elsewhere they stay 0.
#pragma once
#include <cstdint>
#include <cstdio>
#include <string>

namespace venture::frame_stats {
enum class Host : unsigned { wait, begin, end };

bool enabled() noexcept;
// Relaxed atomic adds, safe from any context (signal handlers included).
void count_madvise() noexcept;
void count_mprotect() noexcept;
void add_host_ns(Host call, std::int64_t ns) noexcept;

// Around one guest vkQueueSubmit/vkQueueSubmit2 call, on the calling thread.
class SubmitScope {
 public:
  explicit SubmitScope(bool guest_call) noexcept;  // false: not counted
  ~SubmitScope();
  SubmitScope(const SubmitScope&) = delete;
  SubmitScope& operator=(const SubmitScope&) = delete;
  explicit operator bool() const noexcept { return wall_ >= 0; }

 private:
  std::int64_t wall_ = -1, cpu_ = -1;
};
void add_submit_ns(std::int64_t wall_ns, std::int64_t blocked_ns, bool render_thread) noexcept;
// The guest's semaphores, so waits can be told apart. Kept only when enabled.
void semaphore_created(std::uint64_t semaphore, bool timeline) noexcept;
void semaphore_destroyed(std::uint64_t semaphore) noexcept;
bool binary_semaphore(std::uint64_t semaphore) noexcept;
void count_binary_wait_submit() noexcept;
// After each successful guest xrEndFrame, on the calling thread.
void frame(std::uint64_t index) noexcept;

// ---- the parts of frame(), for tests -----------------------------------
struct Sample {
  std::uint64_t frame = 0;
  std::int64_t t_ns = 0;
  std::uint64_t thread = 0;
  std::int64_t cpu_ns = -1, minflt = -1, majflt = -1;  // of `thread`; -1 unavailable
  // Process totals so far.
  std::uint64_t wait_ns = 0, begin_ns = 0, end_ns = 0, submits = 0, madvises = 0, mprotects = 0;
  std::uint64_t submit_ns = 0, blocked_ns = 0, rt_blocked_ns = 0, binary_waits = 0;
};
Sample sample(std::uint64_t index) noexcept;  // the calling thread, now
const char* csv_header() noexcept;

class Recorder {
 public:
  explicit Recorder(std::FILE* csv) noexcept : csv_(csv) {}  // may be null
  // Writes the row; returns the summary line once per second, else "".
  std::string add(const Sample& now);

 private:
  struct Window {
    std::uint64_t rows = 0, cpu_rows = 0, majflt = 0;
    double wall_ms = 0, cpu_ms = 0, wait_ms = 0, begin_ms = 0, end_ms = 0;
    double submits = 0, minflt = 0, madvises = 0, mprotects = 0;
    double submit_ms = 0, blocked_ms = 0, rt_blocked_ms = 0, binary_waits = 0;
  };
  std::FILE* csv_;
  Sample last_{};
  bool started_ = false;
  Window window_{};
};
}  // namespace venture::frame_stats
