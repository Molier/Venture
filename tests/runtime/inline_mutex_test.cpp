// Guest mutex locks and unlocks completed by emitted code (VENTURE_JIT_INLINE_MUTEX,
// Dynarmic UserConfig::svc_inline). ctest runs every case with the switch on and off:
// the guest must see the same, only the CPU's inline call count differs. The fault
// cases need the switch: the C++ handler is not protected against a bad mutex.
#include <doctest/doctest.h>
#include "common/environment.h"
#include "core/address_space.h"
#include "core/error.h"
#include "core/hle_runtime.h"
#include "core/signal_frame.h"
#include "core/signals.h"
#include "core/thread_runtime.h"
#include "cpu/jit_backend.h"
#include "cpu/portable_cache.h"
#include "libc_b/test.h"
#include <dynarmic/interface/A64/a64.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <cstring>
#include <map>
#include <optional>
#include <mutex>
#include <thread>
#include <tuple>
#include <vector>

using namespace venture;
using venture::test::libc_b::call;
using venture::test::libc_b::function_id;
using venture::test::libc_b::library;
using venture::test::libc_b::Thread;
namespace {
struct Mutex {
  std::uint32_t state = 0, owner = 0, depth = 0, unused[7]{};
  bool operator==(const Mutex&) const = default;
};
constexpr std::uint32_t kNormal = 0, kRecursive = 1, kErrorCheck = 2;
GuestAddr symbol(const char* name) {
  const auto p = library().find_symbol(name);
  REQUIRE(p);
  return p;
}
const hle::FunctionInfo& info(const char* name) { return hle::function(function_id(symbol(name))); }
std::uint64_t inlined(GuestThread& thread) { return thread.cpu().inline_calls(); }

// AAPCS64 guest functions. x0 mutex, x1 counter, x2 rounds, x3 lock, x4 unlock.
// stress: { lock; ++*counter; unlock } x rounds, returns the ORed results.
// nested: { lock; lock; ++; unlock; ++; unlock }. attempt: as stress where x3 may
// fail, returns the successes. until: { lock; unlock } until *(u32*)x1.
// registers(x0, x1 function, x2 out): all other registers known before the call,
// stored after it. refault(x0 mutex, x1 lock, x2 unlock, x3 page, x4 {go, rounds}):
// { load *page; lock; unlock; wait for go }.
constexpr std::array stress_code{
    0xa9bb7bfdu, 0xa90153f3u, 0xa9025bf5u, 0xa90363f7u, 0xaa0003f3u, 0xaa0103f4u, 0xaa0203f5u, 0xaa0303f6u,
    0xaa0403f7u, 0xd2800018u, 0xaa1303e0u, 0xd63f02c0u, 0xaa000318u, 0xf9400288u, 0x91000508u, 0xf9000288u,
    0xaa1303e0u, 0xd63f02e0u, 0xaa000318u, 0xf10006b5u, 0x54fffec1u, 0xaa1803e0u, 0xa94363f7u, 0xa9425bf5u,
    0xa94153f3u, 0xa8c57bfdu, 0xd65f03c0u,
};
constexpr std::array nested_code{
    0xa9bb7bfdu, 0xa90153f3u, 0xa9025bf5u, 0xa90363f7u, 0xaa0003f3u, 0xaa0103f4u, 0xaa0203f5u, 0xaa0303f6u,
    0xaa0403f7u, 0xd2800018u, 0xaa1303e0u, 0xd63f02c0u, 0xaa000318u, 0xaa1303e0u, 0xd63f02c0u, 0xaa000318u,
    0xf9400288u, 0x91000508u, 0xf9000288u, 0xaa1303e0u, 0xd63f02e0u, 0xaa000318u, 0xf9400288u, 0x91000508u,
    0xf9000288u, 0xaa1303e0u, 0xd63f02e0u, 0xaa000318u, 0xf10006b5u, 0x54fffda1u, 0xaa1803e0u, 0xa94363f7u,
    0xa9425bf5u, 0xa94153f3u, 0xa8c57bfdu, 0xd65f03c0u,
};
constexpr std::array attempt_code{
    0xa9bb7bfdu, 0xa90153f3u, 0xa9025bf5u, 0xa90363f7u, 0xaa0003f3u, 0xaa0103f4u, 0xaa0203f5u, 0xaa0303f6u,
    0xaa0403f7u, 0xd2800018u, 0xaa1303e0u, 0xd63f02c0u, 0x350000e0u, 0xf9400288u, 0x91000508u, 0xf9000288u,
    0x91000718u, 0xaa1303e0u, 0xd63f02e0u, 0xf10006b5u, 0x54fffec1u, 0xaa1803e0u, 0xa94363f7u, 0xa9425bf5u,
    0xa94153f3u, 0xa8c57bfdu, 0xd65f03c0u,
};
constexpr std::array until_code{
    0xa9bb7bfdu, 0xa90153f3u, 0xa9025bf5u, 0xa90363f7u, 0xaa0003f3u, 0xaa0103f4u, 0xaa0203f5u, 0xaa0303f6u,
    0xaa0403f7u, 0xd2800018u, 0xaa1303e0u, 0xd63f02c0u, 0x35000100u, 0xaa1303e0u, 0xd63f02e0u, 0x350000a0u,
    0x91000718u, 0xb9400288u, 0x34ffff08u, 0xaa1803e0u, 0xa94363f7u, 0xa9425bf5u, 0xa94153f3u, 0xa8c57bfdu,
    0xd65f03c0u,
};
constexpr std::array registers_code{
    0xa9b97bfdu, 0xa90153f3u, 0xa9025bf5u, 0xa90363f7u, 0xa9046bf9u, 0xa90573fbu, 0xf90033e2u, 0xaa0103f0u,
    0xd2802021u, 0xd2802042u, 0xd2802063u, 0xd2802084u, 0xd28020a5u, 0xd28020c6u, 0xd28020e7u, 0xd2802108u,
    0xd2802129u, 0xd280214au, 0xd280216bu, 0xd280218cu, 0xd28021adu, 0xd28021ceu, 0xd28021efu, 0xd2802273u,
    0xd2802294u, 0xd28022b5u, 0xd28022d6u, 0xd28022f7u, 0xd2802318u, 0xd2802339u, 0xd280235au, 0xd280237bu,
    0xd280239cu, 0xf104043fu, 0xd63f0200u, 0xf94033f0u, 0xa9000600u, 0xa9010e02u, 0xa9021604u, 0xa9031e06u,
    0xa9042608u, 0xa9052e0au, 0xa906360cu, 0xa9073e0eu, 0xa909d213u, 0xa90ada15u, 0xa90be217u, 0xa90cea19u,
    0xa90df21bu, 0xd53b4201u, 0xf9007601u, 0xa94573fbu, 0xa9446bf9u, 0xa94363f7u, 0xa9425bf5u, 0xa94153f3u,
    0xa8c77bfdu, 0xd65f03c0u,
};
constexpr std::array refault_code{
    0xa9bc7bfdu, 0xa90153f3u, 0xa9025bf5u, 0xf9001bf7u, 0xaa0003f3u, 0xaa0103f4u, 0xaa0203f5u, 0xaa0303f6u,
    0xaa0403f7u, 0xd2800000u, 0xd2800008u, 0xeb08011fu, 0xf94002c8u, 0xaa1303e0u, 0xd63f0280u, 0xaa1303e0u,
    0xd63f02a0u, 0xb94002e8u, 0x34ffffe8u, 0xb90002ffu, 0xb94006e8u, 0x51000508u, 0xb90006e8u, 0x35fffe48u,
    0xd2800000u, 0xf9401bf7u, 0xa9425bf5u, 0xa94153f3u, 0xa8c47bfdu, 0xd65f03c0u,
};

GuestAddr stub(std::span<const std::uint32_t> code, std::string_view name) { return hle::code_stub(code, name); }

struct Pages {
  GuestAddr address;
  explicit Pages(std::uint64_t count) {
    address = AddressSpace::get().allocate(count * kGuestPageSize, kProtRead | kProtWrite, "[inline mutex test]");
    REQUIRE(address);
  }
  ~Pages() { AddressSpace::get().free(address); }
};
struct Handler {
  int signo;
  signals::Action previous;
  Handler(int signo, GuestAddr handler) : signo(signo) {
    signals::Action action{handler, 0, 4};
    REQUIRE(signals::set_action(signo, &action, &previous) == 0);
  }
  ~Handler() { signals::set_action(signo, &previous, nullptr); }
};
}  // namespace

TEST_CASE("every mutex state: emitted code completes what the in-JIT handler completes, with its effects") {
  Thread t(2001);
  const std::uint32_t me = t.thread.tid();
  unsigned completed = 0, called = 0, waits = 0;
  for (const char* name : {"pthread_mutex_lock", "pthread_mutex_unlock"}) {
    const bool lock = std::string_view(name) == "pthread_mutex_lock";
    const auto thunk = symbol(name);
    const auto& function = info(name);
    REQUIRE(function.try_handler);
    for (std::uint32_t low = 0; low < 4; ++low)
      for (std::uint32_t type = 0; type < 4; ++type)
        for (const std::uint32_t extra : {0u, 0x2000u, 0x3ffcu})
          for (const std::uint32_t owner : {0u, me, 0x1234u})
            for (const std::uint32_t depth : {0u, 1u, 2u, UINT_MAX}) {
              const Mutex initial{low | type << 14 | extra, owner, depth, {1, 2, 3, 4, 5, 6, 7}};
              CAPTURE(name);
              CAPTURE(initial.state);
              CAPTURE(owner);
              CAPTURE(depth);
              alignas(16) Mutex expected = initial;
              auto& cpu = t.thread.cpu();
              cpu.set_x(0, h2g(&expected));
              hle::CallContext context(t.thread, cpu, function);
              const bool fast = function.try_handler(context);
              if (!fast) {
                REQUIRE(expected == initial);
                if (lock && low && initial.state != 0xffff && !(type && owner == me)) { ++waits; continue; }
                cpu.set_x(0, h2g(&expected));
                hle::CallContext again(t.thread, cpu, function);
                function.handler(again);
              }
              const auto result = cpu.x(0);
              alignas(16) Mutex actual = initial;
              const auto before = inlined(t.thread);
              CHECK(t.thread.call(thunk, {h2g(&actual)}) == result);
              CHECK(actual == expected);
              CHECK(inlined(t.thread) - before == (fast && hle::inline_ops_enabled() ? 1 : 0));
              ++(fast ? completed : called);
            }
  }
  std::printf("inline mutex: switch=%d states completed=%u called=%u would wait=%u\n", hle::inline_ops_enabled(), completed, called, waits);
  CHECK(completed > 50); CHECK(called > 50); CHECK(waits > 50);
}

TEST_CASE("null, destroyed, unaligned and page-crossing mutexes take the call") {
  Thread t(2002);
  const auto lock = symbol("pthread_mutex_lock"), unlock = symbol("pthread_mutex_unlock");
  Pages pages(2);
  const auto one = [&](GuestAddr mutex, std::uint64_t expected, bool fast) {
    CAPTURE(mutex);
    const auto before = inlined(t.thread);
    CHECK(t.thread.call(lock, {mutex}) == expected);
    CHECK(inlined(t.thread) - before == (fast && hle::inline_ops_enabled() ? 1 : 0));
  };
  one(0, err::kEINVAL, false);
  alignas(16) Mutex destroyed;
  REQUIRE(call("pthread_mutex_destroy", {h2g(&destroyed)}) == 0);
  one(h2g(&destroyed), err::kEINVAL, false);
  CHECK(t.thread.call(unlock, {h2g(&destroyed)}) == static_cast<std::uint64_t>(err::kEPERM));
  CHECK(destroyed.state == 0xffff);
  for (const unsigned offset : {0u, 0xff0u, 0xff4u, 0xff8u, 0xffcu, 0x1000u}) {
    const auto mutex = pages.address + offset;
    CAPTURE(offset);
    one(mutex, 0, offset <= 0xff4 || offset == 0x1000);
    CHECK(g2h<std::uint32_t>(mutex)[0] == 1);
    CHECK(g2h<std::uint32_t>(mutex)[1] == static_cast<std::uint32_t>(t.thread.tid()));
    CHECK(t.thread.call(unlock, {mutex}) == 0);
    CHECK(g2h<std::uint32_t>(mutex)[0] == 0);
    std::memset(g2h(mutex), 0, 12);
  }
  const auto unaligned = pages.address + 0x102;
  one(unaligned, 0, false);
  CHECK(t.thread.call(unlock, {unaligned}) == 0);
}

TEST_CASE("a completed lock or unlock changes X0 only, a call leaves the same registers") {
  Thread t(2003);
  const auto function = stub(registers_code, "inline mutex registers");
  const auto run = [&](const char* name, Mutex initial, std::uint64_t result) {
    alignas(16) Mutex mutex = initial;
    alignas(16) std::array<std::uint64_t, 30> out{};
    t.thread.call(function, {h2g(&mutex), symbol(name), h2g(out.data())});
    CAPTURE(name);
    CAPTURE(initial.state);
    CHECK(out[0] == result);
    for (unsigned r = 1; r < 29; ++r) {
      if (r > 15 && r < 19) continue;
      CAPTURE(r);
      CHECK(out[r] == 0x100 + r);
    }
    CHECK(out[29] == 0x60000000);  // cmp x1, x1
  };
  const std::uint32_t me = t.thread.tid();
  for (int i = 0; i < 3; ++i) {
    run("pthread_mutex_lock", {}, 0);
    run("pthread_mutex_lock", {0x4001, me, 1}, 0);
    run("pthread_mutex_lock", {0x8001, me, 1}, err::kEDEADLK);
    run("pthread_mutex_unlock", {1, me, 1}, 0);
    run("pthread_mutex_unlock", {0x4001, me, 2}, 0);
    run("pthread_mutex_unlock", {2, me, 1}, 0);
    run("pthread_mutex_unlock", {0x8001, me + 1, 1}, err::kEPERM);
  }
}

TEST_CASE("four guest threads on one mutex, a million rounds each, for every type") {
  Thread parent(2010);
  const auto lock = symbol("pthread_mutex_lock"), unlock = symbol("pthread_mutex_unlock");
  const auto once = stub(stress_code, "inline mutex stress"), twice = stub(nested_code, "inline mutex nested");
  constexpr std::uint64_t threads = 4, rounds = 1'000'000;
  for (const auto type : {kNormal, kRecursive}) {  // the cost alone, no other thread
    alignas(64) Mutex own{type << 14, 0, 0, {}};
    std::uint64_t count = 0;
    double best = 1e9;
    for (int i = 0; i < 5; ++i) {
      const auto start = std::chrono::steady_clock::now();
      CHECK(parent.thread.call(once, {h2g(&own), h2g(&count), rounds, lock, unlock}) == 0);
      best = std::min(best, std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / rounds);
    }
    CHECK(count == 5 * rounds);
    std::printf("inline mutex: switch=%d type=%u uncontended %.1f ns per lock, add, unlock\n", hle::inline_ops_enabled(), type, best);
  }
  for (const auto type : {kNormal, kRecursive, kErrorCheck})
    for (const bool nested : {false, true}) {
      if (nested && type != kRecursive) continue;
      CAPTURE(type);
      CAPTURE(nested);
      alignas(64) static Mutex mutex;
      alignas(64) static std::uint64_t counter;
      mutex = {type << 14, 0, 0, {}};
      counter = 0;
      std::atomic<std::uint64_t> failed{0}, emitted{0};
      std::atomic<unsigned> ready{0};
      const auto start = std::chrono::steady_clock::now();
      std::vector<std::thread> workers;
      for (unsigned i = 0; i < threads; ++i)
        workers.emplace_back([&, i] {
          Thread t(2011 + i);
          ++ready;
          while (ready.load() != threads) std::this_thread::yield();
          failed |= t.thread.call(nested ? twice : once, {h2g(&mutex), h2g(&counter), rounds, lock, unlock});
          emitted += inlined(t.thread);
        });
      for (auto& worker : workers) worker.join();
      CHECK(failed.load() == 0);
      CHECK(counter == threads * rounds * (nested ? 2 : 1));
      CHECK((mutex.state & 3) == 0);
      CHECK(mutex.owner == 0);
      CHECK((emitted.load() > rounds) == hle::inline_ops_enabled());
      std::printf("inline mutex: switch=%d type=%u nested=%d contended %.0f ms, emitted=%llu of %llu\n", hle::inline_ops_enabled(), type, nested,
                  std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(),
                  static_cast<unsigned long long>(emitted.load()), static_cast<unsigned long long>(threads * rounds * (nested ? 4 : 2)));
    }
}

TEST_CASE("trylock, timedlock and condition waits on a mutex other threads lock in emitted code") {
  Thread parent(2020);
  const auto lock = symbol("pthread_mutex_lock"), unlock = symbol("pthread_mutex_unlock"), trylock = symbol("pthread_mutex_trylock");
  const auto locked = stub(stress_code, "inline mutex mixed"), tried = stub(attempt_code, "inline mutex attempt");
  for (const auto type : {kNormal, kRecursive, kErrorCheck}) {
    CAPTURE(type);
    alignas(64) static Mutex mutex;
    alignas(64) static std::uint64_t counter;
    alignas(64) static std::uint32_t not_empty[12], not_full[12];
    static std::uint64_t items;
    mutex = {type << 14, 0, 0, {}};
    counter = items = 0;
    std::memset(not_empty, 0, sizeof(not_empty)); std::memset(not_full, 0, sizeof(not_full));
    constexpr std::uint64_t rounds = 300'000, slow = 20'000;
    std::atomic<std::uint64_t> expected{0}, bad{0}, timeouts{0};
    std::vector<std::thread> workers;
    for (int i = 0; i < 2; ++i)
      workers.emplace_back([&, i] {
        Thread t(2021 + i);
        bad += t.thread.call(locked, {h2g(&mutex), h2g(&counter), rounds, lock, unlock}) != 0;
        expected += rounds;
      });
    workers.emplace_back([&] {
      Thread t(2023);
      expected += t.thread.call(tried, {h2g(&mutex), h2g(&counter), rounds, trylock, unlock});
    });
    workers.emplace_back([&] {
      Thread t(2024);
      for (std::uint64_t n = 0; n < slow; ++n) {
        std::timespec now{};
        std::timespec_get(&now, TIME_UTC);
        const std::uint64_t deadline = now.tv_sec * 1'000'000'000ull + now.tv_nsec + 20'000;
        std::int64_t time[2]{static_cast<std::int64_t>(deadline / 1'000'000'000), static_cast<std::int64_t>(deadline % 1'000'000'000)};
        const auto r = call("pthread_mutex_timedlock", {h2g(&mutex), h2g(time)});
        if (r == err::kETIMEDOUT) { ++timeouts; continue; }
        bad += r != 0;
        ++counter; ++expected;
        bad += call("pthread_mutex_unlock", {h2g(&mutex)}) != 0;
      }
    });
    // One item at a time: a lost wakeup on either condition or the mutex hangs here.
    for (const bool producer : {false, true})
      workers.emplace_back([&, producer] {
        Thread t(2025 + producer);
        for (std::uint64_t n = 0; n < slow; ++n) {
          bad += call("pthread_mutex_lock", {h2g(&mutex)}) != 0;
          while (items == (producer ? 1 : 0))
            bad += call("pthread_cond_wait", {h2g(producer ? not_full : not_empty), h2g(&mutex)}) != 0;
          bad += type && mutex.owner != static_cast<std::uint32_t>(t.thread.tid());
          items = producer ? 1 : 0;
          ++counter; ++expected;
          bad += call("pthread_cond_signal", {h2g(producer ? not_empty : not_full)}) != 0;
          bad += call("pthread_mutex_unlock", {h2g(&mutex)}) != 0;
        }
      });
    for (auto& worker : workers) worker.join();
    CHECK(bad.load() == 0);
    CHECK(counter == expected.load());
    CHECK((mutex.state & 3) == 0);
    std::printf("inline mutex: switch=%d type=%u mixed total=%llu timeouts=%llu\n", hle::inline_ops_enabled(), type,
                static_cast<unsigned long long>(counter), static_cast<unsigned long long>(timeouts.load()));
  }
}

TEST_CASE("signals interrupt threads that lock and unlock; their handlers lock too") {
  Thread parent(2030);
  static GuestAddr lock, unlock;
  lock = symbol("pthread_mutex_lock"); unlock = symbol("pthread_mutex_unlock");
  const auto loop = stub(until_code, "inline mutex until");
  alignas(64) static Mutex shared, handled;
  alignas(64) static std::uint32_t stop;
  static std::atomic<unsigned> delivered, wrong;
  shared = {kRecursive << 14, 0, 0, {}}; handled = {};
  stop = 0; delivered = wrong = 0;
  Handler handler(10, hle::make_thunk("test", "inline mutex signal", [](hle::CallContext& ctx) {
    ++delivered;
    for (const auto function : {lock, lock, unlock, unlock}) wrong += ctx.thread().call(function, {h2g(&shared)}) != 0;
    wrong += ctx.thread().call(lock, {h2g(&handled)}) != 0;
    wrong += ctx.thread().call(unlock, {h2g(&handled)}) != 0;
  }));
  std::atomic<unsigned> running{0};
  std::array<std::uint64_t, 2> rounds{};
  std::vector<std::thread> workers;
  for (int i = 0; i < 2; ++i)
    workers.emplace_back([&, i] {
      Thread t(2031 + i);
      ++running;
      rounds[i] = t.thread.call(loop, {h2g(&shared), h2g(&stop), 0, lock, unlock});
    });
  while (running.load() != 2) std::this_thread::yield();
  for (int n = 0; n < 5000; ++n) {
    CHECK(signals::send_to_thread(42031 + (n & 1), {10, -6, 0, 1}) == 0);
    std::this_thread::sleep_for(std::chrono::microseconds(100));
  }
  std::atomic_ref(stop).store(1);
  for (auto& worker : workers) worker.join();
  CHECK(delivered.load() > 1000);
  CHECK(wrong.load() == 0);
  CHECK(rounds[0] > 1000); CHECK(rounds[1] > 1000);  // a failed operation returns its errno
  CHECK(shared.state == kRecursive << 14); CHECK(shared.owner == 0); CHECK(handled.state == 0);
  std::printf("inline mutex: switch=%d signals=%u rounds=%llu+%llu\n", hle::inline_ops_enabled(), delivered.load(),
              static_cast<unsigned long long>(rounds[0]), static_cast<unsigned long long>(rounds[1]));
}

TEST_CASE("a fault on the mutex reaches the guest handler before anything changed and is retried") {
  if (!hle::inline_ops_enabled()) return;
  Thread t(2040);
  const auto lock = symbol("pthread_mutex_lock"), unlock = symbol("pthread_mutex_unlock");
  Pages pages(1);
  alignas(16) static Mutex good;
  static GuestAddr page, mutex, repaired;
  static unsigned faults;
  static std::uint64_t address;
  static Mutex seen;
  page = pages.address; mutex = page + 0x40;
  Handler handler(signals::kSigSegv, hle::make_thunk("test", "inline mutex fault", [](hle::CallContext& ctx) {
    ++faults;
    auto& machine = g2h<signals::UContext>(ctx.x(2))->mcontext;
    address = machine.fault_address;
    if (repaired) { machine.regs[0] = repaired; return; }
    CHECK(machine.regs[0] == mutex);
    CHECK(AddressSpace::get().protect(page, kGuestPageSize, kProtRead | kProtWrite) == 0);
    seen = *g2h<Mutex>(mutex);
  }));
  const std::uint32_t me = t.thread.tid();
  for (int round = 0; round < 3; ++round)
    for (const auto protection : {kProtNone, kProtRead})
      for (const auto& [function, initial, after] : {std::tuple{lock, Mutex{}, Mutex{1, me, 1}},
                                                     std::tuple{lock, Mutex{0x4001, me, 1}, Mutex{0x4001, me, 2}},
                                                     std::tuple{unlock, Mutex{1, me, 1}, Mutex{0, 0, 1}},
                                                     std::tuple{unlock, Mutex{0x4001, me, 2}, Mutex{0x4001, me, 1}}}) {
        CAPTURE(round);
        CAPTURE(function == lock);
        CAPTURE(initial.state);
        *g2h<Mutex>(mutex) = initial;
        faults = 0; repaired = 0;
        REQUIRE(AddressSpace::get().protect(page, kGuestPageSize, protection) == 0);
        CHECK(t.thread.call(function, {mutex}) == 0);
        CHECK(faults == 1);
        CHECK(address - mutex < 12);
        CHECK(seen == initial);
        CHECK(*g2h<Mutex>(mutex) == after);
        // A fault does not cost the block its emitted operation.
        *g2h<Mutex>(mutex) = initial;
        const auto before = inlined(t.thread);
        CHECK(t.thread.call(function, {mutex}) == 0);
        CHECK(inlined(t.thread) - before == (hle::inline_ops_enabled() ? 1 : 0));
      }
  // Never mapped, non-canonical, and the end of the address space: the handler replaces the pointer.
  Pages hole(64);
  AddressSpace::get().free(hole.address);
  const auto unmapped = hole.address + 32 * kGuestPageSize;
  for (const std::uint64_t bad : {unmapped, GuestAddr{0x0000800000001000}, GuestAddr{0xfffffffffffff000}}) {
    CAPTURE(bad);
    good = {}; faults = 0; repaired = h2g(&good);
    CHECK(t.thread.call(lock, {bad}) == 0);
    CHECK(faults == 1);
    CHECK(address == bad);
    CHECK(good.state == 1); CHECK(good.owner == me); CHECK(good.depth == 1);
  }
  hole.address = AddressSpace::get().allocate(kGuestPageSize, kProtRead, "[inline mutex test]");
}

TEST_CASE("completed operations are progress between two identical faults") {
  Thread t(2050);
  Pages pages(1);
  static GuestAddr page;
  static std::atomic<unsigned> faults;
  page = pages.address; faults = 0;
  constexpr unsigned rounds = signals::kMaxUnresolvedFaults + 200;
  Handler handler(signals::kSigSegv, hle::make_thunk("test", "inline mutex refault", [](hle::CallContext&) {
    CHECK(AddressSpace::get().protect(page, kGuestPageSize, kProtRead) == 0);
    ++faults;
  }));
  alignas(16) static Mutex mutex;
  alignas(16) static std::uint32_t control[2];
  mutex = {}; control[0] = 0; control[1] = rounds;
  REQUIRE(AddressSpace::get().protect(page, kGuestPageSize, kProtNone) == 0);
  std::atomic<bool> finished{false};
  std::thread helper([&] {
    unsigned seen = 0;
    while (!finished.load()) {
      if (faults.load() == seen) { std::this_thread::yield(); continue; }
      std::this_thread::sleep_for(std::chrono::microseconds(50));  // the retried load, the lock and the unlock
      seen = faults.load();
      AddressSpace::get().protect(page, kGuestPageSize, kProtNone);
      std::atomic_ref(control[0]).store(1);
    }
  });
  const auto before = inlined(t.thread);
  CHECK(t.thread.call(stub(refault_code, "inline mutex refault loop"),
                      {h2g(&mutex), symbol("pthread_mutex_lock"), symbol("pthread_mutex_unlock"), page, h2g(control)}) == 0);
  finished = true;
  helper.join();
  CHECK(faults.load() >= rounds);
  CHECK(inlined(t.thread) - before == (hle::inline_ops_enabled() ? 2 * rounds : 0));
}

// Ends the guest process; ctest runs it alone with --no-skip.
TEST_CASE("an unhandled fault on the mutex ends the guest with SIGSEGV, not Venture" * doctest::skip()) {
  Thread t(2060);
  int status = -1;
  try { t.thread.call(symbol("pthread_mutex_lock"), {0x0000700000000040}); } catch (const ProcessExit& exit) { status = exit.status; }
  CHECK(status == 128 + signals::kSigSegv);
}

// ctest runs these in order on one cache directory, each in its own process: on, on, off, on.
// Without address randomization the thunks keep their addresses, so a later run finds the blocks.
TEST_CASE("saved blocks follow the switch" * doctest::skip()) {
  Thread t(2070);
  auto* cache = PortableBlockCache::get();
  REQUIRE(cache);
  const auto lock = symbol("pthread_mutex_lock"), unlock = symbol("pthread_mutex_unlock");
  const auto* step = environment::getenv("VENTURE_TEST_SAVED_STEP");
  REQUIRE(step);
  const bool found = cache->contains(lock) && cache->contains(unlock);
  std::printf("inline mutex: step=%s switch=%d thunk=%llx saved block found=%d\n", step, hle::inline_ops_enabled(),
              static_cast<unsigned long long>(lock), found);
  if (std::string_view(step) == "off") CHECK_FALSE(found);
  if (std::string_view(step) == "again") CHECK(found);
  for (int thread = 0; thread < 2; ++thread)  // the second installs what the first stored
    std::thread([&, thread] {
      Thread other(2071 + thread);
      alignas(16) Mutex mutex{kRecursive << 14, 0, 0, {}};
      for (int i = 0; i < 100; ++i) {
        CHECK(other.thread.call(lock, {h2g(&mutex)}) == 0);
        CHECK(mutex.state == 0x4001);
        CHECK(other.thread.call(unlock, {h2g(&mutex)}) == 0);
        CHECK(mutex.state == 0x4000);
      }
      CHECK(other.thread.call(lock, {0}) == static_cast<std::uint64_t>(err::kEINVAL));
      CHECK(inlined(other.thread) == (hle::inline_ops_enabled() ? 200 : 0));
    }).join();
  cache->flush();
  CHECK(cache->contains(lock));
}

#if defined(__x86_64__) || defined(_M_X64)
namespace {
struct RawCallbacks final : Dynarmic::A64::UserCallbacks {
  Dynarmic::A64::Jit* jit = nullptr;
  unsigned calls = 0;
  std::uint32_t immediate = 0;
  std::uint64_t argument = 0;
  std::optional<std::uint32_t> MemoryReadCode(std::uint64_t p) override { return *reinterpret_cast<const std::uint32_t*>(p); }
  std::uint64_t MemoryRead(std::uint64_t, std::size_t) override { return 0; }
  void MemoryWrite(std::uint64_t, std::uint64_t, std::size_t) override {}
  Dynarmic::A64::Vector MemoryRead128(std::uint64_t) override { return {}; }
  void MemoryWrite128(std::uint64_t, Dynarmic::A64::Vector) override {}
  std::uint64_t MemoryAtomic(std::uint64_t, std::size_t, Dynarmic::A64::AtomicOp, std::uint64_t, std::uint64_t) override { return 0; }
  Dynarmic::A64::Vector MemoryAtomicCompareAndSwap128(std::uint64_t, Dynarmic::A64::Vector, Dynarmic::A64::Vector) override { return {}; }
  void CallSVC(std::uint32_t) override { jit->HaltExecution(); }
  void CallSVCFast(std::uint32_t) override { FAIL("unresolved call"); }
  void CallSVCFastKnown(std::uint32_t svc, const void* metadata, void*) override { CHECK(metadata == this); immediate = svc; ++calls; argument = jit->GetRegister(0); }
  void ExceptionRaised(std::uint64_t, Dynarmic::A64::Exception) override { FAIL("unexpected exception"); }
  void AddTicks(std::uint64_t) override {}
  std::uint64_t GetTicksRemaining() override { return 1'000'000; }
  std::uint64_t GetCNTPCT() override { return 0; }
};
}  // namespace

TEST_CASE("a saved block installs only for the operation it was emitted for, and keeps its fault exits") {
  using Dynarmic::A64::InlineSvc;
  alignas(16) static const std::array<std::uint32_t, 3> code{0xd4000001u | (kSvcHleCallFast << 5), 0xd4000021u, 0x14000000u};
  Pages pages(1);
  std::map<std::uint64_t, std::vector<std::uint8_t>> blocks;
  for (const bool register_cache : {false, true}) {
    blocks.clear();
    CAPTURE(register_cache);
    const auto run = [&](InlineSvc op, Mutex initial, std::uint32_t thread, bool readable, unsigned& stores, unsigned& calls) {
      alignas(16) Mutex mutex = initial;
      const auto argument = readable ? h2g(&mutex) : pages.address;
      RawCallbacks callbacks;
      Dynarmic::A64::UserConfig config{};
      config.callbacks = &callbacks;
      config.fastmem_pointer = 0;
      config.fastmem_address_space_bits = 64;
      config.silently_mirror_fastmem = false;
      config.recompile_on_fastmem_failure = false;
      config.enable_cycle_counting = false;
      config.enable_register_cache = register_cache;
      config.cold_code_region = true;
      config.compact_block_links = true;
      config.svc_fast = kSvcHleCallFast;
      config.svc_lookup = [&](std::uint64_t, std::uint32_t) -> const void* { return &callbacks; };
      config.svc_inline = [&](const void* metadata) { CHECK(metadata == &callbacks); return op; };
      config.portable_block_sink = [&](std::uint64_t descriptor, const std::uint8_t* data, std::size_t size) {
        ++stores; blocks[descriptor].assign(data, data + size);
      };
      config.portable_block_source = [&](std::uint64_t descriptor) -> std::pair<const std::uint8_t*, std::size_t> {
        const auto it = blocks.find(descriptor);
        return it == blocks.end() ? std::pair<const std::uint8_t*, std::size_t>{} : std::pair{it->second.data(), it->second.size()};
      };
      Dynarmic::A64::Jit jit(config);
      callbacks.jit = &jit;
      jit.SetInlineSvcThread(thread);
      const auto count = jit.InlineSvcCount();
      jit.SetRegister(0, argument);
      jit.SetPC(h2g(code.data()));
      jit.Run();
      calls = callbacks.calls;
      if (calls) {
        CHECK(callbacks.argument == argument);
        CHECK(callbacks.immediate == (kSvcHleCallFast | (readable ? 0 : Dynarmic::A64::InlineSvcFault(0, false))));
      }
      CHECK(jit.InlineSvcCount() - count + calls == 1);
      return mutex;
    };
    unsigned stores = 0, calls = 0;
    CHECK(run(InlineSvc::MutexLock, {}, 77, true, stores, calls) == Mutex{1, 77, 1});
    CHECK(calls == 0); CHECK(stores > 0);
    // Installed: nothing is translated, another thread id, both fault and call exits.
    stores = 0;
    CHECK(run(InlineSvc::MutexLock, {}, 78, true, stores, calls) == Mutex{1, 78, 1});
    CHECK(calls == 0);
    CHECK(run(InlineSvc::MutexLock, {1, 77, 1}, 78, true, stores, calls) == Mutex{1, 77, 1});
    CHECK(calls == 1);
    CHECK(run(InlineSvc::MutexLock, {}, 0, true, stores, calls) == Mutex{});
    CHECK(calls == 1);
    REQUIRE(AddressSpace::get().protect(pages.address, kGuestPageSize, kProtNone) == 0);
    run(InlineSvc::MutexLock, {}, 78, false, stores, calls);
    CHECK(calls == 1);
    CHECK(stores == 0);
    // The same call now is another operation, or none: translated again.
    CHECK(run(InlineSvc::MutexUnlock, {1, 77, 1}, 77, true, stores, calls) == Mutex{0, 0, 1});
    CHECK(calls == 0); CHECK(stores > 0);
    stores = 0;
    CHECK(run(InlineSvc::None, {1, 77, 1}, 77, true, stores, calls) == Mutex{1, 77, 1});
    CHECK(calls == 1); CHECK(stores > 0);
    stores = 0;
    CHECK(run(InlineSvc::MutexLock, {}, 79, true, stores, calls) == Mutex{1, 79, 1});
    CHECK(calls == 0); CHECK(stores > 0);
  }
}
#endif
