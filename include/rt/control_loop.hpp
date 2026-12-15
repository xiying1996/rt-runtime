// SPDX-License-Identifier: MIT
#pragma once
//
// rt/control_loop.hpp — 控制环骨架
//
// 这个类只做三件事：
//   1. 以固定周期唤醒（混合睡眠 + 自旋，可选实时优先级）
//   2. 每个周期执行 "poll -> policy -> write"
//   3. 记录每个周期的抖动和 deadline miss
//
// 它不做的事（故意的）：
//   - 不管策略是同步还是异步（那是 Policy 的实现细节）
//   - 不管线程池（一个控制环一个线程，简单可预测）
//   - 不管日志（控制路径上不允许 IO）

#include "rt/plugin.hpp"
#include "rt/rt_clock.hpp"
#include "rt/rt_thread.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

namespace rt {

using steady = std::chrono::steady_clock;

struct ControlLoopConfig {
  int hz = 500;

  // 提前多久醒来自旋。
  //
  // 这个值不是随便填的，它必须**大于 OS 定时器的最小睡眠粒度**。
  // 实测（macOS M2 Pro）：
  //   500Hz 周期 2000us，slack=300us -> 睡眠实际落在 ~500us 粒度上，
  //     醒来已晚 110us，p50 = 110us
  //   slack=500us -> p50 = 0us
  //   slack=1500us -> 睡眠请求小于粒度被舍入，出现 24 秒级离群值
  // 经验法则：slack ∈ [2x 定时器粒度, 0.4 x 周期]。
  std::chrono::nanoseconds spin_slack{500'000};
  bool use_rt_priority = true;
  int rt_priority = 80;
};

struct ControlLoopStats {
  std::uint64_t cycles = 0;
  std::uint64_t deadline_misses = 0;   // 周期超时
  std::uint64_t sensor_starved = 0;    // 没有新观测
  std::uint64_t max_cycle_ns = 0;      // 单周期最长耗时
};

class ControlLoop {
 public:
  ControlLoop(Sensor& s, Policy& p, Actuator& a, ControlLoopConfig cfg)
      : sensor_(s), policy_(p), actuator_(a), cfg_(cfg) {}

  // 运行 n 个周期后返回。run_forever 由调用方用 stop() 控制。
  void run(std::uint64_t cycles) noexcept {
    const auto period = std::chrono::nanoseconds(1'000'000'000LL / cfg_.hz);
    if (cfg_.use_rt_priority) {
      rt_prio_result_ = promote_current_thread_to_rt(cfg_.rt_priority);
    }

    auto next = steady::now() + period;
    for (std::uint64_t i = 0; i < cycles; ++i) {
      wait_until(next);

      const auto t_start = steady::now();
      const auto late = std::chrono::duration_cast<std::chrono::nanoseconds>(t_start - next);
      if (late.count() > 0) {
        jitter_.record(static_cast<std::uint64_t>(late.count()));
        // 迟到超过一个周期 = 硬 deadline miss，真实系统里应触发降级或急停
        if (late > period) stats_.deadline_misses++;
      } else {
        jitter_.record(0);
      }

      Observation obs;
      if (!sensor_.poll(obs)) {
        stats_.sensor_starved++;
      } else {
        Action act;
        policy_.infer(obs, act);
        actuator_.write(act);
      }

      const auto t_end = steady::now();
      const auto dur = static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(t_end - t_start).count());
      if (dur > stats_.max_cycle_ns) stats_.max_cycle_ns = dur;
      stats_.cycles++;

      next += period;
    }
  }

  const ControlLoopStats& stats() const noexcept { return stats_; }
  const LatencyHistogram& jitter() const noexcept { return jitter_; }
  RtResult rt_priority_result() const noexcept { return rt_prio_result_; }
  const ControlLoopConfig& config() const noexcept { return cfg_; }

 private:
  void wait_until(steady::time_point tp) noexcept {
    const auto wake = tp - cfg_.spin_slack;
    if (steady::now() < wake) std::this_thread::sleep_until(wake);
    while (steady::now() < tp) {
      // 自旋：用 CPU 换确定性
    }
  }

  Sensor& sensor_;
  Policy& policy_;
  Actuator& actuator_;
  ControlLoopConfig cfg_;
  ControlLoopStats stats_{};
  LatencyHistogram jitter_;
  RtResult rt_prio_result_ = RtResult::kOk;
};

}  // namespace rt
