// SPDX-License-Identifier: MIT
#pragma once
//
// rt/rt_clock.hpp — 单调时钟与抖动直方图
//
// 为什么不用 std::chrono::steady_clock 做控制环计时？
//   - steady_clock 在 glibc 上是 clock_gettime(CLOCK_MONOTONIC)，有 vDSO 加速，
//     但某些平台/容器里会退化成 syscall，单次 100ns~1us 不等。
//   - 控制环里每个周期取 2 次时间，若退化就是可观的抖动源。
//   - 所以这里用 rdtsc/CNTVCT 原始计数器，并在启动时标定频率。
//
// 注意：这里只做"测量"，不做"节拍"。真正的周期唤醒用 clock_nanosleep
// 的 TIMER_ABSTIME，绝不能用相对 sleep（误差会累积）。

#include <cstdint>
#include <algorithm>
#include <array>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#include <x86intrin.h>
#elif defined(__aarch64__) || defined(__arm64__)
#include <arm_neon.h>
#endif

namespace rt {

// 读取高精度计数器（不保证跨核同步，但同核测量足够）
inline std::uint64_t hw_counter() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
  return __rdtsc();
#elif defined(__aarch64__) || defined(__arm64__)
  std::uint64_t v;
  asm volatile("mrs %0, cntvct_el0" : "=r"(v));
  return v;
#else
  return 0;  // 回退到 std::chrono 由调用方处理
#endif
}

// 计数器 -> 纳秒的标定结果
struct CounterCalibration {
  double ns_per_tick = 1.0;
  bool valid = false;
};

CounterCalibration calibrate_counter();

// 固定桶数的延迟直方图：桶按 2 的幂增长，覆盖 ns 到 s。
// 目的是拿到 p50/p99/p999 与 max —— 这些才是实时系统的语言。
// 平均值毫无意义：一次 50ms 的停顿会污染 5000 个正常周期。
class LatencyHistogram {
 public:
  static constexpr int kBins = 40;  // 2^0 .. 2^40 ns

  void record(std::uint64_t ns) noexcept {
    const int bin = ns == 0 ? 0 : (64 - __builtin_clzll(ns));
    bins_[std::min(bin, kBins - 1)]++;
    total_++;
    if (ns > max_ns_) max_ns_ = ns;
  }

  std::uint64_t percentile(double p) const noexcept {
    if (total_ == 0) return 0;
    const auto target = static_cast<std::uint64_t>(p * static_cast<double>(total_));
    std::uint64_t acc = 0;
    for (int i = 0; i < kBins; ++i) {
      acc += bins_[i];
      if (acc >= target) {
        // 桶是 2 的幂区间，返回该桶下界（保守估计）
        return i == 0 ? 0 : (std::uint64_t{1} << (i - 1));
      }
    }
    return max_ns_;
  }

  std::uint64_t max() const noexcept { return max_ns_; }
  std::uint64_t count() const noexcept { return total_; }

  void reset() noexcept {
    bins_.fill(0);
    total_ = 0;
    max_ns_ = 0;
  }

 private:
  std::array<std::uint64_t, kBins> bins_{};
  std::uint64_t total_ = 0;
  std::uint64_t max_ns_ = 0;
};

}  // namespace rt
