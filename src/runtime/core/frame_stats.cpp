#include "core/frame_stats.h"
#include "common/environment.h"
#include "common/log.h"
#include "core/stall_watch.h"
#include <atomic>
#include <chrono>
#include <format>
#include <mutex>
#include <shared_mutex>
#include <string_view>
#include <unordered_set>
#ifdef __linux__
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#endif

namespace venture::frame_stats {
namespace {
constexpr auto relaxed = std::memory_order_relaxed;
std::atomic<std::uint64_t> madvise_calls{0}, mprotect_calls{0};
std::atomic<std::uint64_t> host_ns[3]{};
std::atomic<std::uint64_t> submit_ns{0}, blocked_ns{0}, rt_blocked_ns{0}, binary_wait_submits{0};
std::shared_mutex semaphores_mutex;
std::unordered_set<std::uint64_t>& timeline_semaphores() {
  static auto* set = new std::unordered_set<std::uint64_t>;  // outlives late guest threads
  return *set;
}

std::int64_t wall_now() noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch()).count();
}
std::int64_t thread_cpu_now() noexcept {
#ifdef __linux__
  if (timespec t{}; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) == 0) return t.tv_sec * 1'000'000'000LL + t.tv_nsec;
#endif
  return -1;
}
// Performance switches this run may have: named once, as the environment gave
// them. "default" means unset; what the build does then is the build's choice.
constexpr const char* switches[] = {
    "VENTURE_VULKAN_SUBMIT_THREAD", "VENTURE_JIT_INLINE_MUTEX", "VENTURE_HLE_PLAIN_IN_JIT",
    "VENTURE_MADV_ZERO_LIMIT", "VENTURE_MADV_ONE_CALL", "VENTURE_VULKAN_OBSERVED_SNAPSHOT", "VENTURE_UE_RHI_THREAD",
    "MESA_VK_ENABLE_SUBMIT_THREAD"};

double ms(std::uint64_t ns) noexcept { return static_cast<double>(ns) / 1e6; }

struct Output {
  std::mutex mutex;
  std::FILE* csv = nullptr;
  Recorder recorder{nullptr};
  Output() {
    std::string path;
    if (const auto* value = environment::getenv("VENTURE_FRAME_STATS_CSV"); value && *value) path = value;
    else if (const auto log_file = log::file(); !log_file.empty()) path = log_file + ".frames.csv";
    else path = "venture-frames.csv";
    csv = std::fopen(path.c_str(), "w");
    std::string names;
    for (const auto* name : switches) {
      const auto* value = environment::getenv(name);
      names += std::format(" {}={}", name, value ? value : "default");
    }
    if (csv) {
      std::fprintf(csv, "# venture frame stats;%s\n%s\n", names.c_str(), csv_header());
      std::fflush(csv);
      log::info("frame-stats", "on, one row per frame in {}; switches:{}", path, names);
    } else {
      log::warn("frame-stats", "cannot write {}, log lines only; switches:{}", path, names);
    }
    recorder = Recorder(csv);
  }
};
}  // namespace

bool enabled() noexcept {
  static const bool on = [] {
    const auto* value = environment::getenv("VENTURE_FRAME_STATS");
    return value && std::string_view(value) == "1";
  }();
  return on;
}

void count_madvise() noexcept { madvise_calls.fetch_add(1, relaxed); }
void count_mprotect() noexcept { mprotect_calls.fetch_add(1, relaxed); }
void add_host_ns(Host call, std::int64_t ns) noexcept {
  if (ns > 0) host_ns[static_cast<unsigned>(call)].fetch_add(static_cast<std::uint64_t>(ns), relaxed);
}

void add_submit_ns(std::int64_t wall_ns, std::int64_t blocked, bool render_thread) noexcept {
  if (wall_ns > 0) submit_ns.fetch_add(static_cast<std::uint64_t>(wall_ns), relaxed);
  if (blocked <= 0) return;
  blocked_ns.fetch_add(static_cast<std::uint64_t>(blocked), relaxed);
  if (render_thread) rt_blocked_ns.fetch_add(static_cast<std::uint64_t>(blocked), relaxed);
}

SubmitScope::SubmitScope(bool guest_call) noexcept {
  if (!guest_call || !enabled()) return;
  cpu_ = thread_cpu_now();
  wall_ = wall_now();
}

SubmitScope::~SubmitScope() {
  if (wall_ < 0) return;
  const auto wall = wall_now() - wall_;
  const auto cpu_end = thread_cpu_now();
  bool render_thread = false;
#ifdef __linux__
  char name[16]{};
  render_thread = prctl(PR_GET_NAME, name) == 0 && std::string_view(name).starts_with("RenderThread");
#endif
  add_submit_ns(wall, cpu_ >= 0 && cpu_end >= 0 ? wall - (cpu_end - cpu_) : 0, render_thread);
}

void semaphore_created(std::uint64_t semaphore, bool timeline) noexcept {
  if (!enabled()) return;
  try {
    std::unique_lock lock(semaphores_mutex);
    if (timeline) timeline_semaphores().insert(semaphore);
    else timeline_semaphores().erase(semaphore);
  } catch (...) {
  }
}
void semaphore_destroyed(std::uint64_t semaphore) noexcept {
  if (!enabled()) return;
  std::unique_lock lock(semaphores_mutex);
  timeline_semaphores().erase(semaphore);
}
bool binary_semaphore(std::uint64_t semaphore) noexcept {
  std::shared_lock lock(semaphores_mutex);
  return !timeline_semaphores().contains(semaphore);
}
void count_binary_wait_submit() noexcept { binary_wait_submits.fetch_add(1, relaxed); }

Sample sample(std::uint64_t index) noexcept {
  Sample s;
  s.frame = index;
  s.t_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
#ifdef __linux__
  s.thread = static_cast<std::uint64_t>(syscall(SYS_gettid));
  if (timespec t{}; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) == 0)
    s.cpu_ns = t.tv_sec * 1'000'000'000LL + t.tv_nsec;
  if (rusage usage{}; getrusage(RUSAGE_THREAD, &usage) == 0) {
    s.minflt = usage.ru_minflt;
    s.majflt = usage.ru_majflt;
  }
#endif
  s.wait_ns = host_ns[0].load(relaxed);
  s.begin_ns = host_ns[1].load(relaxed);
  s.end_ns = host_ns[2].load(relaxed);
  s.submits = stall_watch::guest_submits();
  s.madvises = madvise_calls.load(relaxed);
  s.mprotects = mprotect_calls.load(relaxed);
  s.submit_ns = submit_ns.load(relaxed);
  s.blocked_ns = blocked_ns.load(relaxed);
  s.rt_blocked_ns = rt_blocked_ns.load(relaxed);
  s.binary_waits = binary_wait_submits.load(relaxed);
  return s;
}

const char* csv_header() noexcept {
  return "frame,t_ns,frame_ms,thread_cpu_ms,xr_wait_ms,xr_begin_ms,xr_end_ms,guest_submits,minflt,majflt,madvise,mprotect,"
         "submit_ms,submit_blocked_ms,rt_submit_blocked_ms,binary_wait_submits";
}

std::string Recorder::add(const Sample& now) {
  if (!started_) {
    // Totals so far are loading, not this frame: the first row has no deltas.
    if (csv_) std::fprintf(csv_, "%s\n", std::format("{},{},,,,,,,,,,,,,,", now.frame, now.t_ns).c_str());
    started_ = true;
    last_ = now;
    return {};
  }
  const bool same_thread = now.thread == last_.thread;
  const bool cpu = same_thread && now.cpu_ns >= 0 && last_.cpu_ns >= 0;
  const bool faults = same_thread && now.minflt >= 0 && last_.minflt >= 0;
  const auto frame_ms = ms(static_cast<std::uint64_t>(now.t_ns - last_.t_ns));
  const auto cpu_ms = cpu ? ms(static_cast<std::uint64_t>(now.cpu_ns - last_.cpu_ns)) : 0.;
  const auto wait_ms = ms(now.wait_ns - last_.wait_ns), begin_ms = ms(now.begin_ns - last_.begin_ns),
             end_ms = ms(now.end_ns - last_.end_ns);
  const auto submits = now.submits - last_.submits, madvises = now.madvises - last_.madvises,
             mprotects = now.mprotects - last_.mprotects;
  const auto submit_ms = ms(now.submit_ns - last_.submit_ns), blocked_ms = ms(now.blocked_ns - last_.blocked_ns),
             rt_blocked_ms = ms(now.rt_blocked_ns - last_.rt_blocked_ns);
  const auto binary_waits = now.binary_waits - last_.binary_waits;
  if (csv_) {
    const auto row = std::format("{},{},{:.4f},{},{:.4f},{:.4f},{:.4f},{},{},{},{},{},{:.4f},{:.4f},{:.4f},{}",
        now.frame, now.t_ns, frame_ms,
        cpu ? std::format("{:.4f}", cpu_ms) : std::string(), wait_ms, begin_ms, end_ms, submits,
        faults ? std::to_string(now.minflt - last_.minflt) : std::string(),
        faults ? std::to_string(now.majflt - last_.majflt) : std::string(), madvises, mprotects,
        submit_ms, blocked_ms, rt_blocked_ms, binary_waits);
    std::fprintf(csv_, "%s\n", row.c_str());
  }
  auto& w = window_;
  ++w.rows;
  w.wall_ms += frame_ms;
  w.wait_ms += wait_ms;
  w.begin_ms += begin_ms;
  w.end_ms += end_ms;
  w.submits += static_cast<double>(submits);
  w.madvises += static_cast<double>(madvises);
  w.mprotects += static_cast<double>(mprotects);
  w.submit_ms += submit_ms;
  w.blocked_ms += blocked_ms;
  w.rt_blocked_ms += rt_blocked_ms;
  w.binary_waits += static_cast<double>(binary_waits);
  if (cpu) {
    ++w.cpu_rows;
    w.cpu_ms += cpu_ms;
  }
  if (faults) {
    w.minflt += static_cast<double>(now.minflt - last_.minflt);
    w.majflt += static_cast<std::uint64_t>(now.majflt - last_.majflt);
  }
  last_ = now;
  if (w.wall_ms < 1000.) return {};
  const auto n = static_cast<double>(w.rows);
  const auto cpu_n = w.cpu_rows ? static_cast<double>(w.cpu_rows) : 1.;
  auto line = std::format("frames={} fps={:.1f} per frame: ms={:.2f} thread_cpu_ms={:.2f} xr_wait_ms={:.2f} "
      "xr_begin_ms={:.2f} xr_end_ms={:.2f} guest_submits={:.1f} minflt={:.1f} madvise={:.1f} mprotect={:.1f} "
      "submit_ms={:.2f} submit_blocked_ms={:.2f} rt_submit_blocked_ms={:.2f} binary_wait_submits={:.1f}; "
      "majflt={}", w.rows, n * 1000. / w.wall_ms, w.wall_ms / n, w.cpu_ms / cpu_n, w.wait_ms / n, w.begin_ms / n,
      w.end_ms / n, w.submits / n, w.minflt / cpu_n, w.madvises / n, w.mprotects / n, w.submit_ms / n,
      w.blocked_ms / n, w.rt_blocked_ms / n, w.binary_waits / n, w.majflt);
  window_ = {};
  if (csv_) std::fflush(csv_);  // a crash loses at most the last second
  return line;
}

void frame(std::uint64_t index) noexcept {
  if (!enabled()) return;
  try {
    static Output output;  // left open: stdio flushes and closes it at exit
    std::lock_guard lock(output.mutex);
    if (const auto line = output.recorder.add(sample(index)); !line.empty())
      log::info("frame-stats", "{}", line);
  } catch (...) {
    // Statistics never stop a game.
  }
}
}  // namespace venture::frame_stats
