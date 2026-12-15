// SPDX-License-Identifier: MIT
#pragma once
//
// rt/spsc_ring.hpp — 无锁 SPSC 环形队列（header-only）
//
// 这是整个 rt-runtime 的地基：传感器线程 -> 控制线程 -> 推理线程之间的
// 观测/动作传递全部走这里，不经过任何 malloc、不加锁、不拷贝。
//
// 设计要点（每条都是面试可讲的点）：
//   1. 单生产者单消费者 => write_idx 只被生产者写，read_idx 只被消费者写，
//      不存在写-写竞争，因此不需要 CAS，只需要 release/acquire 配对。
//      这就是它比 MPSC 快一个数量级的根本原因。
//   2. 容量取 2 的幂 => idx & mask 代替 % capacity，避免除法指令。
//   3. read/write 两个 idx 分处不同 cache line => 避免 false sharing。
//   4. 满/空用单调递增的 64-bit 计数器差值判断 => 不会出现"绕回后满空歧义"。
//   5. 队列里存的是 POD 或可平凡拷贝的句柄（shared_ptr 会引入原子引用计数，
//      破坏无锁特性——这是最常见的踩坑点，见 README 的 "为什么不用 shared_ptr"）。

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>
#include <utility>

namespace rt {

inline constexpr std::size_t kCacheLine = 64;

template <typename T, std::size_t Capacity>
class SpscRing {
  static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be a power of two");
  static_assert(Capacity >= 2, "Capacity must be >= 2");
  static_assert(std::is_trivially_copyable_v<T>,
                "Use a POD handle type; non-trivial copy defeats the purpose");

 public:
  SpscRing() = default;
  SpscRing(const SpscRing&) = delete;
  SpscRing& operator=(const SpscRing&) = delete;

  // 仅生产者调用。返回 false 表示队列满（调用方决定丢帧还是重试）。
  [[nodiscard]] bool try_push(const T& v) noexcept {
    const std::uint64_t w = write_.load(std::memory_order_relaxed);
    const std::uint64_t r = read_.load(std::memory_order_acquire);
    if (w - r >= Capacity) return false;  // 满
    buf_[w & kMask] = v;
    // release：保证 buf_ 的写入对消费者可见后才更新 write_
    write_.store(w + 1, std::memory_order_release);
    return true;
  }

  // 仅消费者调用。
  [[nodiscard]] bool try_pop(T& out) noexcept {
    const std::uint64_t r = read_.load(std::memory_order_relaxed);
    const std::uint64_t w = write_.load(std::memory_order_acquire);
    if (r == w) return false;  // 空
    out = buf_[r & kMask];
    // release：保证消费者读完 buf_ 后才更新 read_，生产者才能覆写该槽位
    read_.store(r + 1, std::memory_order_release);
    return true;
  }

  std::size_t size() const noexcept {
    const std::uint64_t w = write_.load(std::memory_order_acquire);
    const std::uint64_t r = read_.load(std::memory_order_acquire);
    return static_cast<std::size_t>(w - r);
  }

  static constexpr std::size_t capacity() noexcept { return Capacity; }

 private:
  static constexpr std::uint64_t kMask = Capacity - 1;

  // 生产者独占的 cache line
  alignas(kCacheLine) std::atomic<std::uint64_t> write_{0};
  // 消费者独占的 cache line
  alignas(kCacheLine) std::atomic<std::uint64_t> read_{0};
  // 数据区，同样对齐，避免与 idx 共享 cache line
  alignas(kCacheLine) T buf_[Capacity]{};
};

}  // namespace rt
