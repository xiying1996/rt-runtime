// SPDX-License-Identifier: MIT
//
// bench_ring.cpp — SPSC 队列吞吐 + 控制环抖动基准
//
// 这个文件是"起手式"的核心产出：它把"为什么 Python 控制环不行"
// 从一句断言变成一组可复现的数字。
//
// 用法:
//   ./bench_ring                 # 全部基准
//   ./bench_ring --json          # 机器可读，给 CI 画图
//
#include "rt/rt_clock.hpp"
#include "rt/rt_thread.hpp"
#include "rt/spsc_ring.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace {

using clk = std::chrono::steady_clock;
using ns = std::chrono::nanoseconds;

struct Sample {
  std::uint64_t seq;
  std::uint64_t stamp_ns;
  double value[8];
};

// 精确分位数：把样本收集起来排序。基准里样本量小（几千个），内存无所谓。
// 生产环境的控制环里不能用这个（会分配），用 rt::LatencyHistogram。
struct Percentiles {
  double p50, p99, p999, max;
  double mean;
};

Percentiles summarize(std::vector<std::uint64_t>& v) {
  if (v.empty()) return {0, 0, 0, 0, 0};
  std::sort(v.begin(), v.end());
  auto at = [&](double p) {
    std::size_t i = static_cast<std::size_t>(p * static_cast<double>(v.size() - 1));
    return static_cast<double>(v[i]);
  };
  double sum = 0;
  for (auto x : v) sum += static_cast<double>(x);
  return {at(0.50), at(0.99), at(0.999), static_cast<double>(v.back()),
          sum / static_cast<double>(v.size())};
}

// ---------------------------------------------------------------
// 1. 吞吐基准：生产者狂推，消费者狂拉，测每秒消息数
// ---------------------------------------------------------------
void bench_throughput(bool json) {
  rt::SpscRing<Sample, 4096> q;
  constexpr std::uint64_t kCount = 5'000'000;
  std::atomic<bool> done{false};

  const auto t0 = clk::now();
  std::thread producer([&] {
    for (std::uint64_t i = 0; i < kCount; ++i) {
      Sample s{};
      s.seq = i;
      while (!q.try_push(s)) {
      }  // 忙等：真实控制环里也是这么干的
    }
    done.store(true, std::memory_order_release);
  });

  Sample out{};
  while (!done.load(std::memory_order_acquire) || q.size() > 0) {
    while (q.try_pop(out)) {
    }
  }
  producer.join();
  const auto t1 = clk::now();

  const double sec = std::chrono::duration<double>(t1 - t0).count();
  const double mps = static_cast<double>(kCount) / sec / 1e6;
  const double ns_per_msg = sec * 1e9 / static_cast<double>(kCount);

  if (json) {
    std::printf("{\"bench\":\"throughput\",\"messages\":%llu,\"seconds\":%.6f,"
                "\"mps\":%.3f,\"ns_per_msg\":%.2f}\n",
                static_cast<unsigned long long>(kCount), sec, mps, ns_per_msg);
  } else {
    std::printf("[throughput] %llu msgs in %.3f s  =>  %.2f M msg/s  (%.2f ns/msg)\n",
                static_cast<unsigned long long>(kCount), sec, mps, ns_per_msg);
  }
}

// ---------------------------------------------------------------
// 2. 控制环抖动
//
//    两种节拍方式对照：
//      naive : sleep_until(next)          —— 教科书做法，误差不可控
//      hybrid: sleep_until(next - slack) + 自旋  —— 真实机器人控制环做法
//
//    为什么要 hybrid：
//      OS 的睡眠粒度受 timer coalescing 和 tick 影响，通常 0.5~10ms。
//      要求 1ms 周期的控制环用纯睡眠必然抖动。工业界标准做法是
//      "睡到还差 200us，然后自旋烧 CPU 等"，用 CPU 换确定性。
//      代价是每个控制线程占满一个核——这正是实时系统要专门划核的原因。
// ---------------------------------------------------------------
void bench_jitter(int hz, int seconds, bool hybrid, bool rt_prio, bool json) {
  const auto period = ns(1'000'000'000LL / hz);
  const auto slack = ns(500'000);  // 必须 > OS 定时器粒度，否则睡过头
  const auto total = static_cast<std::uint64_t>(hz) * static_cast<std::uint64_t>(seconds);

  std::vector<std::uint64_t> samples;
  samples.reserve(total);
  rt::RtResult prio_result = rt::RtResult::kOk;

  // 优先级必须在线程内部设置（pthread_setschedparam 作用于当前线程）
  std::thread worker([&] {
    if (rt_prio) prio_result = rt::promote_current_thread_to_rt(80);
    auto next = clk::now() + period;
    for (std::uint64_t i = 0; i < total; ++i) {
      if (hybrid) {
        if (next - slack > clk::now()) std::this_thread::sleep_until(next - slack);
        while (clk::now() < next) {  // 自旋到点
        }
      } else {
        std::this_thread::sleep_until(next);
      }
      const auto now = clk::now();
      const auto late = std::chrono::duration_cast<ns>(now - next).count();
      samples.push_back(late > 0 ? static_cast<std::uint64_t>(late) : 0);
      next += period;
    }
  });
  worker.join();

  const auto s = summarize(samples);
  const char* mode = hybrid ? "hybrid" : "naive";
  const char* prio = rt_prio ? "+rt" : "";
  const char* label = hybrid ? (rt_prio ? "hybrid+rt" : "hybrid") : (rt_prio ? "naive+rt" : "naive");

  if (json) {
    std::printf("{\"bench\":\"jitter\",\"mode\":\"%s\",\"hz\":%d,\"samples\":%zu,"
                "\"p50_ns\":%.0f,\"p99_ns\":%.0f,\"p999_ns\":%.0f,\"max_ns\":%.0f,"
                "\"rt_prio\":\"%s\"}\n",
                label, hz, samples.size(), s.p50, s.p99, s.p999, s.max,
                rt::to_string(prio_result));
  } else {
    std::printf("[jitter/%-9s] %4d Hz x %ds  p50=%8.1fus  p99=%8.1fus  "
                "p99.9=%8.1fus  max=%8.1fus%s\n",
                label, hz, seconds, s.p50 / 1000.0, s.p99 / 1000.0, s.p999 / 1000.0,
                s.max / 1000.0, (rt_prio && prio_result != rt::RtResult::kOk) ? "  (prio FAILED)" : "");
  }
  (void)mode;
  (void)prio;
}

// ---------------------------------------------------------------
// 3. false sharing 对照：idx 是否对齐到独立 cache line 的差异
// ---------------------------------------------------------------
void bench_false_sharing(bool json) {
  constexpr std::uint64_t kIters = 20'000'000;

  struct Packed {
    std::atomic<std::uint64_t> w{0};
    std::atomic<std::uint64_t> r{0};
  };
  struct alignas(64) Aligned {
    std::atomic<std::uint64_t> w{0};
    alignas(64) std::atomic<std::uint64_t> r{0};
  };

  auto run = [&](auto& ring) {
    std::atomic<bool> go{false};
    const auto t0 = clk::now();
    std::thread th([&] {
      while (!go.load(std::memory_order_acquire)) {
      }
      for (std::uint64_t i = 0; i < kIters; ++i) ring.w.store(i, std::memory_order_release);
    });
    go.store(true, std::memory_order_release);
    std::uint64_t sink = 0;
    for (std::uint64_t i = 0; i < kIters; ++i) {
      sink += ring.r.load(std::memory_order_acquire);
      ring.r.store(i, std::memory_order_release);
    }
    th.join();
    (void)sink;
    return std::chrono::duration<double>(clk::now() - t0).count();
  };

  Packed packed;
  Aligned aligned;
  const double t_packed = run(packed);
  const double t_aligned = run(aligned);

  if (json) {
    std::printf("{\"bench\":\"false_sharing\",\"packed_s\":%.4f,\"aligned_s\":%.4f,"
                "\"speedup\":%.2f}\n",
                t_packed, t_aligned, t_packed / t_aligned);
  } else {
    std::printf("[false-sharing] packed=%.3f s  aligned=%.3f s  =>  %.2fx\n", t_packed,
                t_aligned, t_packed / t_aligned);
  }
}

}  // namespace

int main(int argc, char** argv) {
  bool json = false;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--json") == 0) json = true;
  }

  const auto cal = rt::calibrate_counter();
  if (!json) {
    std::printf("== rt-runtime bench ==\n");
    std::printf("hw counter: %llu, ns/tick=%.4f, calibrated=%s\n\n",
                static_cast<unsigned long long>(rt::hw_counter()), cal.ns_per_tick,
                cal.valid ? "yes" : "no");
  }

  bench_throughput(json);
  bench_false_sharing(json);

  // 同一周期下 naive vs hybrid 的对照，是整份基准里最有说服力的一组数
  bench_jitter(500, 3, false, false, json);
  bench_jitter(500, 3, true, false, json);
  bench_jitter(500, 3, true, true, json);
  bench_jitter(1000, 3, false, false, json);
  bench_jitter(1000, 3, true, false, json);
  bench_jitter(1000, 3, true, true, json);
  return 0;
}
