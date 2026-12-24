#include <doctest/doctest.h>
#include "core/frame_stats.h"
#include "core/stall_watch.h"
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>
#ifdef __linux__
#include <sys/mman.h>
#endif
using namespace venture;

namespace {
std::vector<std::string> lines(std::FILE* file) {
  std::vector<std::string> out;
  std::string line;
  std::fflush(file);
  std::rewind(file);
  for (int c; (c = std::fgetc(file)) != EOF;) {
    if (c != '\n') line += static_cast<char>(c);
    else {
      out.push_back(line);
      line.clear();
    }
  }
  return out;
}
frame_stats::Sample at(std::uint64_t frame) {
  frame_stats::Sample s;
  s.frame = frame;
  s.t_ns = static_cast<std::int64_t>(frame) * 250'000'000;  // 4 fps
  s.thread = 7;
  s.cpu_ns = static_cast<std::int64_t>(frame) * 11'000'000;
  s.minflt = static_cast<std::int64_t>(frame) * 3;
  s.majflt = 0;
  s.wait_ns = frame * 2'000'000;
  s.begin_ns = frame * 100'000;
  s.end_ns = frame * 500'000;
  s.submits = frame * 46;
  s.madvises = frame * 5;
  s.mprotects = frame * 9;
  s.submit_ns = frame * 3'000'000;
  s.blocked_ns = frame * 2'000'000;
  s.rt_blocked_ns = frame * 1'500'000;
  s.binary_waits = frame * 4;
  return s;
}
}  // namespace

TEST_CASE("frame stats rows are differences and a summary follows each second") {
  auto* file = std::tmpfile();
  REQUIRE(file);
  frame_stats::Recorder recorder(file);
  std::string summary;
  for (std::uint64_t frame = 1; frame <= 4; ++frame) CHECK(recorder.add(at(frame)).empty());
  summary = recorder.add(at(5));  // one second after the first sample
  CHECK(summary.find("frames=4 fps=4.0") != std::string::npos);
  CHECK(summary.find("ms=250.00 thread_cpu_ms=11.00 xr_wait_ms=2.00 xr_begin_ms=0.10 xr_end_ms=0.50 "
                     "guest_submits=46.0 minflt=3.0 madvise=5.0 mprotect=9.0 submit_ms=3.00 submit_blocked_ms=2.00 "
                     "rt_submit_blocked_ms=1.50 binary_wait_submits=4.0; majflt=0") != std::string::npos);
  const auto rows = lines(file);
  REQUIRE(rows.size() == 5);
  CHECK(rows[0] == "1,250000000,,,,,,,,,,,,,,");
  CHECK(rows[1] == "2,500000000,250.0000,11.0000,2.0000,0.1000,0.5000,46,3,0,5,9,3.0000,2.0000,1.5000,4");
  std::fclose(file);
}

TEST_CASE("frame stats leave per-thread columns empty when the thread changed") {
  auto* file = std::tmpfile();
  REQUIRE(file);
  frame_stats::Recorder recorder(file);
  recorder.add(at(1));
  auto other = at(2);
  other.thread = 8;
  recorder.add(other);
  const auto rows = lines(file);
  REQUIRE(rows.size() == 2);
  CHECK(rows[1] == "2,500000000,250.0000,,2.0000,0.1000,0.5000,46,,,5,9,3.0000,2.0000,1.5000,4");
  std::fclose(file);
}

#ifdef __linux__
TEST_CASE("frame stats sample the calling thread's CPU time, faults and the counters") {
  const auto before = frame_stats::sample(1);
  // 20 ms of this thread's CPU, then fresh pages.
  volatile std::uint64_t sink = 0;
  for (const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
       std::chrono::steady_clock::now() < until;)
    sink = sink + 1;
  constexpr std::size_t size = 256 * 4096;
  auto* memory = static_cast<volatile char*>(mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  REQUIRE(memory != MAP_FAILED);
  madvise(const_cast<char*>(memory), size, MADV_NOHUGEPAGE);
  for (std::size_t i = 0; i < size; i += 4096) memory[i] = 1;
  frame_stats::count_madvise();
  frame_stats::count_mprotect();
  frame_stats::add_host_ns(frame_stats::Host::wait, 1000);
  frame_stats::add_host_ns(frame_stats::Host::end, 3000);
  stall_watch::guest_submit(1, 0, false);
  frame_stats::add_submit_ns(5000, 2000, true);
  frame_stats::add_submit_ns(5000, -10, true);  // CPU time above wall time: nothing blocked
  frame_stats::count_binary_wait_submit();
  const auto after = frame_stats::sample(2);
  munmap(const_cast<char*>(memory), size);
  CHECK(after.thread == before.thread);
  CHECK(after.cpu_ns - before.cpu_ns > 5'000'000);  // shared machines get less than 20 ms
  CHECK(after.minflt - before.minflt >= 256);
  CHECK(after.madvises - before.madvises >= 1);
  CHECK(after.mprotects - before.mprotects >= 1);
  CHECK(after.wait_ns - before.wait_ns >= 1000);
  CHECK(after.end_ns - before.end_ns >= 3000);
  CHECK(after.submits - before.submits >= 1);
  CHECK(after.submit_ns - before.submit_ns >= 10000);
  CHECK(after.blocked_ns - before.blocked_ns >= 2000);
  CHECK(after.rt_blocked_ns - before.rt_blocked_ns >= 2000);
  CHECK(after.binary_waits - before.binary_waits >= 1);
}
#endif
