// SPDX-License-Identifier: MIT
#pragma once
//
// rt/async_policy.hpp — 异步策略执行器（action chunking）
//
// 问题：
//   π0.5 在 Orin 上一次推理 100~280ms，而控制环要 30~500Hz。
//   同步调用 = 每个控制周期都在等推理，实际控制频率被推理速度锁死。
//
// 解法：
//   把"推理"和"执行"解耦到两个线程。
//   推理线程产出一段动作序列（chunk，通常 H=10~50 步），
//   控制线程按周期消费这个 chunk，消费完之前不等新推理。
//
// 代价（面试必问）：
//   chunk 越长，延迟掩盖越好，但对扰动的响应越慢——
//   因为动作是基于"旧观测"算的。chunk 长度是延迟与响应性的权衡。
//   这个头文件提供可测量的实现，权衡曲线见 bench_async。

#include "rt/plugin.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

namespace rt {

inline constexpr std::size_t kMaxChunk = 64;

struct ActionChunk {
  Action actions[kMaxChunk]{};
  std::uint32_t len = 0;
  std::uint64_t obs_stamp_ns = 0;  // 这个 chunk 基于哪个时刻的观测
  std::uint64_t produced_ns = 0;   // 推理完成时刻
};

// 无锁单槽 "latest-wins" 交换。
//
// 为什么不用队列：旧的 chunk 没有价值。执行一个 500ms 前算出的动作，
// 比不执行更危险。所以语义是"覆盖"，不是"排队"。
// 这和 SPSC 队列的"不丢帧"语义正好相反——选哪个取决于数据是
// "事件流"（不能丢）还是 "状态快照"（只要最新的）。
//
// 实现用 seqlock：写者标记奇数->写->标记偶数，读者读后校验，
// 避免用 std::atomic<ActionChunk>（那会退化成一个锁）。
template <typename T>
class LatestSlot {
 public:
  void publish(const T& v) noexcept {
    const std::uint32_t s = seq_.load(std::memory_order_relaxed);
    seq_.store(s + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    buf_ = v;
    std::atomic_thread_fence(std::memory_order_release);
    seq_.store(s + 2, std::memory_order_release);
  }

  // 返回 false 表示自上次 consume 以来没有新值
  bool try_consume(T& out) noexcept {
    const std::uint32_t before = seq_.load(std::memory_order_acquire);
    if (before == consumed_) return false;   // 确实没有新数据
    if (before & 1u) return false;           // 正在写，本次放弃（下个周期再试）

    std::atomic_thread_fence(std::memory_order_acquire);
    out = buf_;
    std::atomic_thread_fence(std::memory_order_acquire);

    // 读后校验：若写者在读期间开始写，本次读到的是撕裂值，丢弃。
    // 注意这里不能把 consumed_ 往前推，否则会漏掉这个 chunk。
    if (seq_.load(std::memory_order_acquire) != before) return false;

    consumed_ = before;
    return true;
  }

 private:
  T buf_{};
  alignas(64) std::atomic<std::uint32_t> seq_{0};
  std::uint32_t consumed_ = 0;
};

struct AsyncPolicyConfig {
  std::uint32_t chunk_len = 10;  // 一次推理产出多少步动作
};

// 异步策略：后台线程持续推理，控制线程从 LatestSlot 取动作块
class AsyncPolicyRunner {
 public:
  AsyncPolicyRunner(Policy& policy, AsyncPolicyConfig cfg)
      : policy_(policy), cfg_(cfg) {}

  ~AsyncPolicyRunner() { stop(); }

  AsyncPolicyRunner(const AsyncPolicyRunner&) = delete;
  AsyncPolicyRunner& operator=(const AsyncPolicyRunner&) = delete;

  void start() {
    running_.store(true, std::memory_order_release);
    worker_ = std::thread([this] { loop(); });
  }

  void stop() {
    running_.store(false, std::memory_order_release);
    if (worker_.joinable()) worker_.join();
  }

  // 控制线程调用：把最新观测交给推理线程（覆盖式，不排队）
  void submit(const Observation& obs) noexcept {
    obs_slot_.publish(obs);
    has_new_.store(true, std::memory_order_release);
  }

  // 控制线程调用：取当前该执行的动作。
  // 返回 false 表示还没有可用动作（冷启动，或推理还没跟上）。
  bool next_action(Action& out) noexcept {
    if (cursor_ >= chunk_.len) {
      ActionChunk nc;
      if (!chunk_slot_.try_consume(nc)) return false;
      chunk_ = nc;
      cursor_ = 0;
    }
    if (cursor_ >= chunk_.len) return false;
    out = chunk_.actions[cursor_++];
    return true;
  }

  std::uint64_t inference_count() const noexcept {
    return inference_count_.load(std::memory_order_relaxed);
  }

  // 当前正在执行的动作基于多旧的观测——衡量"响应性"的核心指标。
  // 这个数字随 chunk 长度线性增长，是权衡曲线的横轴。
  std::uint64_t staleness_ns(std::uint64_t now_ns) const noexcept {
    return now_ns > chunk_.obs_stamp_ns ? now_ns - chunk_.obs_stamp_ns : 0;
  }

 private:
  void loop() {
    while (running_.load(std::memory_order_acquire)) {
      if (!has_new_.exchange(false, std::memory_order_acq_rel)) {
        std::this_thread::yield();
        continue;
      }
      Observation obs;
      if (!obs_slot_.try_consume(obs)) continue;

      ActionChunk c;
      c.len = cfg_.chunk_len;
      c.obs_stamp_ns = obs.stamp_ns;
      c.produced_ns = static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now().time_since_epoch())
              .count());

      // 真实 VLA 一次前向产出 H 步动作，推理成本与 H 几乎无关。
      policy_.infer_chunk(obs, c.actions, cfg_.chunk_len);
      for (std::uint32_t i = 0; i < cfg_.chunk_len; ++i) c.actions[i].seq = i;
      inference_count_.fetch_add(1, std::memory_order_relaxed);
      chunk_slot_.publish(c);
    }
  }

  Policy& policy_;
  AsyncPolicyConfig cfg_;
  LatestSlot<Observation> obs_slot_;
  LatestSlot<ActionChunk> chunk_slot_;
  ActionChunk chunk_{};
  std::uint32_t cursor_ = 0;

  std::atomic<bool> running_{false};
  std::atomic<bool> has_new_{false};
  std::atomic<std::uint64_t> inference_count_{0};
  std::thread worker_;
};

}  // namespace rt
