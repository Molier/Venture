#include <atomic>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <doctest/doctest.h>

#include "hle/vulkan/memory_reserve.h"

using venture::vulkan::MemoryReserve;
namespace {
constexpr VkDeviceSize MiB = 1u << 20;
struct Fake {
  std::mutex mutex;
  std::uintptr_t next = 1;
  std::map<VkDeviceMemory, VkMemoryAllocateFlags> live;
  std::atomic<int> room{1000};
} fake;
VkResult VKAPI_CALL allocate(VkDevice, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks*, VkDeviceMemory* out) {
  if (fake.room.fetch_sub(1) <= 0) return VK_ERROR_OUT_OF_HOST_MEMORY;
  std::lock_guard lock(fake.mutex);
  *out = reinterpret_cast<VkDeviceMemory>(fake.next++);
  const auto* flags = static_cast<const VkMemoryAllocateFlagsInfo*>(info->pNext);
  fake.live[*out] = flags ? flags->flags : 0;
  return VK_SUCCESS;
}
void VKAPI_CALL release(VkDevice, VkDeviceMemory memory, const VkAllocationCallbacks*) {
  std::lock_guard lock(fake.mutex);
  CHECK(fake.live.erase(memory) == 1);
}
std::size_t live() {
  std::lock_guard lock(fake.mutex);
  return fake.live.size();
}
void reset(int room = 1000) {
  fake.live.clear();
  fake.room = room;
}
VkMemoryAllocateInfo want(VkDeviceSize size, std::uint32_t type = 2, const void* next = nullptr) {
  return {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, next, size, type};
}
}

TEST_CASE("System memory blocks are ready after the first of their size") {
  reset();
  std::atomic<int> held = 0;
  {
    MemoryReserve reserve(nullptr, release, 64 * MiB, 1u << 2, [&](int n) { held += n; });
    VkDeviceMemory a{}, b{}, c{};
    REQUIRE(reserve.allocate(allocate, want(16 * MiB), &a) == VK_SUCCESS);
    reserve.settle();
    CHECK(held == 2);
    CHECK(live() == 3);
    REQUIRE(reserve.allocate(allocate, want(16 * MiB), &b) == VK_SUCCESS);
    CHECK(b != a);
    CHECK(reserve.counts().ready == 1);
    CHECK(reserve.counts().missed == 1);
    reserve.settle();  // and it is replaced
    CHECK(held == 4);
    CHECK(reserve.counts().held == 64 * MiB);
    // Device addresses are part of the request and of what is held for it.
    VkMemoryAllocateFlagsInfo address{};
    address.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
    address.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    REQUIRE(reserve.allocate(allocate, want(16 * MiB, 2, &address), &c) == VK_SUCCESS);
    CHECK(reserve.counts().ready == 1);
    reserve.settle();
    REQUIRE(reserve.allocate(allocate, want(16 * MiB, 2, &address), &c) == VK_SUCCESS);
    CHECK(reserve.counts().ready == 2);
    CHECK(fake.live.at(c) == VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT);
  }
  CHECK(held == 0);
  CHECK(live() == 4);  // what the callers took is theirs
}

TEST_CASE("Small, large, GPU-only and dedicated requests go to the driver") {
  reset();
  MemoryReserve reserve(nullptr, release, 64 * MiB, 1u << 2);
  VkMemoryDedicatedAllocateInfo own{};
  own.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
  VkDeviceMemory m{};
  for (const auto& info : {want(MiB), want(65 * MiB), want(16 * MiB, 0), want(16 * MiB, 2, &own)})
    CHECK(reserve.allocate(allocate, info, &m) == VK_SUCCESS);
  reserve.settle();
  CHECK(live() == 4);
  CHECK(reserve.counts().held == 0);
}

TEST_CASE("A full heap empties the reserve for good") {
  reset(3);
  std::atomic<int> held = 0;
  MemoryReserve reserve(nullptr, release, 64 * MiB, 1u << 2, [&](int n) { held += n; });
  VkDeviceMemory m{};
  REQUIRE(reserve.allocate(allocate, want(16 * MiB), &m) == VK_SUCCESS);
  reserve.settle();
  CHECK(held == 2);
  CHECK(reserve.release() == 32 * MiB);
  CHECK(held == 0);
  CHECK(reserve.allocate(allocate, want(16 * MiB), &m) == VK_ERROR_OUT_OF_HOST_MEMORY);
  fake.room = 1000;
  CHECK(reserve.allocate(allocate, want(16 * MiB), &m) == VK_SUCCESS);
  reserve.settle();
  CHECK(held == 0);
}

TEST_CASE("Threads never get the same block") {
  reset(100000);
  std::vector<VkDeviceMemory> got[4];
  {
    MemoryReserve reserve(nullptr, release, 64 * MiB, 1u << 2);
    std::vector<std::jthread> threads;
    for (auto& mine : got)
      threads.emplace_back([&] {
        for (int i = 0; i < 500; ++i) {
          VkDeviceMemory m{};
          if (reserve.allocate(allocate, want(16 * MiB), &m) == VK_SUCCESS) mine.push_back(m);
        }
      });
    threads.clear();
    CHECK(reserve.counts().ready + reserve.counts().missed == 2000);
  }
  std::vector<VkDeviceMemory> all;
  for (auto& mine : got) all.insert(all.end(), mine.begin(), mine.end());
  std::ranges::sort(all);
  CHECK(all.size() == 2000);
  CHECK(std::ranges::adjacent_find(all) == all.end());
  CHECK(live() == 2000);
}

TEST_CASE("Nothing is allocated ahead until the requests have stopped") {
  using namespace std::chrono_literals;
  reset();
  std::atomic<int> prepared = 0;
  const auto prepare = [&](VkDeviceSize size) { CHECK(size == 16 * MiB); ++prepared; };
  VkDeviceMemory m{};
  {
    MemoryReserve reserve(nullptr, release, 64 * MiB, 1u << 2, {}, 1h, prepare);
    REQUIRE(reserve.allocate(allocate, want(16 * MiB), &m) == VK_SUCCESS);
    std::this_thread::sleep_for(50ms);
    CHECK(live() == 1);
    CHECK(prepared == 0);
  }  // and the wait does not hold up the end
  MemoryReserve reserve(nullptr, release, 64 * MiB, 1u << 2, {}, 20ms, prepare);
  const auto start = std::chrono::steady_clock::now();
  REQUIRE(reserve.allocate(allocate, want(16 * MiB), &m) == VK_SUCCESS);
  reserve.settle();
  CHECK(std::chrono::steady_clock::now() - start >= 20ms);
  CHECK(prepared == 2);
  CHECK(reserve.counts().held == 32 * MiB);
}

TEST_CASE("A request that comes while pages are gathered puts the allocation off") {
  using namespace std::chrono_literals;
  reset();
  MemoryReserve* self = nullptr;
  std::atomic<int> prepared = 0;
  std::size_t before = 0;
  VkDeviceMemory m{}, n{};
  MemoryReserve reserve(nullptr, release, 64 * MiB, 1u << 2, {}, 20ms, [&](VkDeviceSize) {
    if (++prepared == 1) {
      CHECK(self->allocate(allocate, want(16 * MiB), &n) == VK_SUCCESS);
    } else if (prepared == 2) before = live();
  });
  self = &reserve;
  REQUIRE(reserve.allocate(allocate, want(16 * MiB), &m) == VK_SUCCESS);
  reserve.settle();
  CHECK(before == 2);  // only what was asked for
  CHECK(reserve.counts().held == 64 * MiB);
}

namespace {
struct StopGate {
  std::atomic<bool> device_destroyed{false};
  std::atomic<int> frees_after_destroy{0};
  std::atomic<bool> armed{false};
  std::promise<void>* entered = nullptr;
  std::shared_future<void>* allow = nullptr;
} stop_gate;
void VKAPI_CALL gated_release(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks* alloc) {
  if (stop_gate.device_destroyed.load()) ++stop_gate.frees_after_destroy;
  if (stop_gate.armed.exchange(false)) {
    stop_gate.entered->set_value();
    stop_gate.allow->wait();
  }
  if (stop_gate.device_destroyed.load()) ++stop_gate.frees_after_destroy;
  release(device, memory, alloc);
}
}

TEST_CASE("stop() waits for concurrent release() and prevents later frees on a destroyed device") {
  using namespace std::chrono_literals;
  reset();
  stop_gate.device_destroyed = false;
  stop_gate.frees_after_destroy = 0;
  std::promise<void> in_free, unblock_free;
  auto in_free_future = in_free.get_future();
  auto unblock_future = unblock_free.get_future().share();
  stop_gate.entered = &in_free;
  stop_gate.allow = &unblock_future;
  auto reserve = std::make_shared<MemoryReserve>(nullptr, gated_release, 64 * MiB, 1u << 2);
  VkDeviceMemory m{};
  REQUIRE(reserve->allocate(allocate, want(16 * MiB), &m) == VK_SUCCESS);
  reserve->settle();
  stop_gate.armed = true;
  // Simulates memory_pressure::monitor() holding a shared_ptr during release().
  auto relief = std::async(std::launch::async, [keep = reserve] { return keep->release(); });
  REQUIRE(in_free_future.wait_for(2s) == std::future_status::ready);
  auto teardown = std::async(std::launch::async, [&] {
    reserve->stop();
    stop_gate.device_destroyed = true;
  });
  CHECK(teardown.wait_for(30ms) == std::future_status::timeout);
  unblock_free.set_value();
  REQUIRE(teardown.wait_for(2s) == std::future_status::ready);
  CHECK(relief.get() == 32 * MiB);
  // A relief arriving after stop(), and the final shared_ptr drop, never touch the device.
  CHECK(reserve->release() == 0);
  reserve.reset();
  CHECK(stop_gate.frees_after_destroy == 0);
  CHECK(live() == 1);
}
