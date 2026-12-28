#pragma once
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>
#include <vulkan/vulkan.h>

namespace venture::vulkan {
// Keeps blocks of mappable system memory allocated ahead of their use. The
// kernel has to find and clear every page of such a block, 1 to 5 ms for
// 32 MiB. Once no free 2 MiB pages are left it also moves other memory aside
// for them, up to 100 ms, and games allocate such blocks in rows on the thread
// that renders. A worker does that here instead. For each block size it holds
// twice as many as were asked for so far, up to a limit; the driver still
// serves what the reserve does not have.
// The driver allocates under a lock of the whole GPU address space, which every
// other allocation then waits for. So the worker allocates only after `quiet`
// without a request, never while a level loads, and calls `prepare` first to
// have the kernel gather the pages outside that lock.
class MemoryReserve {
 public:
  static constexpr VkDeviceSize smallest = 8u << 20;
  struct Counts {
    std::uint64_t ready = 0, missed = 0;  // requests served from here, by the driver
    std::uint64_t missed_ns = 0;          // what the latter cost their callers
    VkDeviceSize held = 0;
  };

  // `limit`: bytes per block size. `held_changed` is told how many allocations
  // the reserve holds more or less.
  MemoryReserve(VkDevice device, PFN_vkFreeMemory free, VkDeviceSize limit, std::uint32_t memory_types,
                std::function<void(int)> held_changed = {}, std::chrono::milliseconds quiet = {},
                std::function<void(VkDeviceSize)> prepare = {})
      : device_(device), free_(free), limit_(limit), memory_types_(memory_types),
        held_changed_(std::move(held_changed)), quiet_(quiet), prepare_(std::move(prepare)),
        worker_([this](std::stop_token stop) { work(stop); }) {}
  ~MemoryReserve() { stop(); }

  VkResult allocate(PFN_vkAllocateMemory driver, const VkMemoryAllocateInfo& info, VkDeviceMemory* out) {
    const auto* flags = static_cast<const VkMemoryAllocateFlagsInfo*>(info.pNext);
    const bool plain = !flags || (flags->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO && !flags->pNext);
    if (!plain || info.allocationSize < smallest || info.allocationSize > limit_ ||
        !(memory_types_ >> info.memoryTypeIndex & 1))
      return driver(device_, &info, nullptr, out);
    const Kind wanted{driver, info.allocationSize, info.memoryTypeIndex, flags ? flags->flags : 0,
                      flags ? flags->deviceMask : 0, 1, {}};
    {
      std::lock_guard lock(mutex_);
      *out = VK_NULL_HANDLE;
      last_request_ = std::chrono::steady_clock::now();
      auto kind = std::ranges::find_if(kinds_, [&](const Kind& k) { return k.same(wanted); });
      if (kind == kinds_.end()) {
        if (kinds_.size() < 8) kinds_.push_back(wanted);
      } else if (++kind->asked; !kind->blocks.empty()) {
        *out = kind->blocks.back();
        kind->blocks.pop_back();
        ++counts_.ready;
        counts_.held -= info.allocationSize;
      }
    }
    wake_.notify_one();
    if (*out) {
      if (held_changed_) held_changed_(-1);
      return VK_SUCCESS;
    }
    const auto start = std::chrono::steady_clock::now();
    const auto result = driver(device_, &info, nullptr, out);
    std::lock_guard lock(mutex_);
    ++counts_.missed;
    counts_.missed_ns += std::uint64_t(std::chrono::nanoseconds(std::chrono::steady_clock::now() - start).count());
    return result;
  }

  // Memory is short: gives everything back and stays empty. Returns the bytes.
  std::uint64_t release() {
    std::vector<VkDeviceMemory> blocks;
    std::uint64_t bytes = 0;
    {
      std::lock_guard lock(mutex_);
      if (stopped_) return 0;
      ++releasing_;
      full_ = true;
      for (auto& kind : kinds_) blocks.insert(blocks.end(), kind.blocks.begin(), kind.blocks.end()), kind.blocks.clear();
      bytes = std::exchange(counts_.held, 0);
    }
    struct Done {
      MemoryReserve& self;
      ~Done() {
        std::lock_guard lock(self.mutex_);
        if (--self.releasing_ == 0) self.idle_.notify_all();
      }
    } done{*this};
    for (auto block : blocks) give_back(block);
    return bytes;
  }
  // Device teardown: joins the worker, drains any concurrent release() and
  // ensures no later release() touches device_ (which may outlive this call
  // only while a background relief holds a shared_ptr).
  void stop() {
    std::lock_guard lifecycle(stop_mutex_);
    {
      std::lock_guard lock(mutex_);
      if (stopped_) return;
      full_ = true;
    }
    worker_.request_stop();
    if (worker_.joinable()) worker_.join();
    std::vector<VkDeviceMemory> blocks;
    {
      std::unique_lock lock(mutex_);
      stopped_ = true;
      for (auto& kind : kinds_) blocks.insert(blocks.end(), kind.blocks.begin(), kind.blocks.end()), kind.blocks.clear();
      counts_.held = 0;
      idle_.wait(lock, [&] { return releasing_ == 0; });
    }
    for (auto block : blocks) give_back(block);
  }
  Counts counts() {
    std::lock_guard lock(mutex_);
    return counts_;
  }
  // Tests: until the worker has nothing to do.
  void settle() {
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [&] { return !busy_ && !next(); });
  }

 private:
  struct Kind {
    PFN_vkAllocateMemory driver;
    VkDeviceSize size;
    std::uint32_t type;
    VkMemoryAllocateFlags flags;
    std::uint32_t device_mask;
    std::uint64_t asked;
    std::vector<VkDeviceMemory> blocks;
    bool same(const Kind& o) const {
      return driver == o.driver && size == o.size && type == o.type && flags == o.flags && device_mask == o.device_mask;
    }
  };
  // The kind that lacks most, or none.
  Kind* next() {
    if (full_) return nullptr;
    Kind* best = nullptr;
    VkDeviceSize lack = 0;
    for (auto& kind : kinds_)
      if (const auto missing = std::min(limit_ / kind.size, 2 * kind.asked) - kind.blocks.size();
          missing * kind.size > lack)
        best = &kind, lack = missing * kind.size;
    return best;
  }
  void work(std::stop_token stop) {
    std::unique_lock lock(mutex_);
    while (wake_.wait(lock, stop, [&] { return next() != nullptr; })) {
      if (stop.stop_requested()) return;
      const auto request = last_request_;
      if (std::chrono::steady_clock::now() < request + quiet_) {
        wake_.wait_until(lock, stop, request + quiet_, [] { return false; });
        continue;
      }
      const auto kind = *next();
      busy_ = true;
      lock.unlock();
      if (prepare_) {
        prepare_(kind.size);
        lock.lock();
        if (full_ || last_request_ != request) {
          busy_ = false;
          idle_.notify_all();
          continue;
        }
        lock.unlock();
      }
      VkMemoryAllocateFlagsInfo flags{};
      flags.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
      flags.flags = kind.flags;
      flags.deviceMask = kind.device_mask;
      VkMemoryAllocateInfo info{};
      info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
      info.pNext = kind.flags ? &flags : nullptr;
      info.allocationSize = kind.size;
      info.memoryTypeIndex = kind.type;
      VkDeviceMemory block{};
      const bool made = kind.driver(device_, &info, nullptr, &block) == VK_SUCCESS;
      if (made && held_changed_) held_changed_(1);
      lock.lock();
      busy_ = false;
      if (!made) full_ = true;  // the callers' own requests report it
      else if (full_) {
        lock.unlock();
        give_back(block);
        lock.lock();
      } else {
        std::ranges::find_if(kinds_, [&](const Kind& k) { return k.same(kind); })->blocks.push_back(block);
        counts_.held += kind.size;
      }
      idle_.notify_all();
    }
  }
  void give_back(VkDeviceMemory block) {
    free_(device_, block, nullptr);
    if (held_changed_) held_changed_(-1);
  }

  const VkDevice device_;
  const PFN_vkFreeMemory free_;
  const VkDeviceSize limit_;
  const std::uint32_t memory_types_;
  const std::function<void(int)> held_changed_;
  const std::chrono::milliseconds quiet_;
  const std::function<void(VkDeviceSize)> prepare_;
  std::mutex stop_mutex_;
  std::mutex mutex_;
  std::condition_variable_any wake_, idle_;
  std::vector<Kind> kinds_;
  Counts counts_;
  std::chrono::steady_clock::time_point last_request_{};
  bool busy_ = false, full_ = false, stopped_ = false;
  unsigned releasing_ = 0;
  std::jthread worker_;  // last: uses all of the above
};
}
