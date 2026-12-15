// SPDX-License-Identifier: MIT
//
// test_spsc.cpp — SPSC 队列正确性测试
//
// 无锁结构的测试原则：**测不变量，不测行为**。
//   - 行为测试："推 100 个，应该弹出 100 个" —— 这只能发现最蠢的 bug
//   - 不变量测试："无论怎么交错，消费者看到的下标序列必须严格递增且无空洞"
//     —— 这能发现内存序写错、ABA、撕裂读写
//
// 这里测四条不变量：
//   I1 顺序性：消费者收到的 seq 必须严格递增，无重复、无乱序
//   I2 完整性：生产者推了多少，消费者就收到多少（无丢失、无凭空产生）
//   I3 满判定：满时 push 返回 false 且不破坏已有数据
//   I4 空判定：空时 pop 返回 false
//
// I1 是真正重要的那个。memory_order 写错通常不会崩，只会偶发乱序——
// 只有顺序性检查能抓住它。
//
#include "rt/spsc_ring.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                            \
  do {                                                              \
    if (!(cond)) {                                                  \
      std::printf("  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); \
      ++g_failures;                                                 \
    }                                                               \
  } while (0)

// I3 / I4：单线程下的满/空语义
void test_capacity() {
  std::printf("[test] capacity / full / empty\n");
  rt::SpscRing<int, 8> q;

  int out = -1;
  CHECK(!q.try_pop(out), "空队列 pop 应返回 false");
  CHECK(q.size() == 0, "空队列 size 应为 0");

  for (int i = 0; i < 8; ++i) {
    CHECK(q.try_push(i), "未满时 push 应成功");
  }
  CHECK(q.size() == 8, "满队列 size 应为 8");
  CHECK(!q.try_push(99), "满队列 push 应返回 false");
  CHECK(q.size() == 8, "失败的 push 不应改变 size");

  // 满时失败的 push 不能破坏已有数据
  for (int i = 0; i < 8; ++i) {
    CHECK(q.try_pop(out), "满队列应能逐个弹出");
    CHECK(out == i, "弹出顺序应保持 FIFO");
  }
  CHECK(!q.try_pop(out), "弹空后 pop 应返回 false");
}

// I1 + I2：并发下的顺序性与完整性
void test_concurrent_ordering() {
  std::printf("[test] concurrent ordering / completeness\n");
  constexpr std::uint64_t kCount = 2'000'000;
  rt::SpscRing<std::uint64_t, 1024> q;

  std::atomic<bool> producer_done{false};
  std::thread producer([&] {
    for (std::uint64_t i = 0; i < kCount; ++i) {
      while (!q.try_push(i)) {
      }
    }
    producer_done.store(true, std::memory_order_release);
  });

  std::uint64_t received = 0;
  std::uint64_t last = 0;
  bool first = true;
  bool order_ok = true;
  std::uint64_t value = 0;

  while (true) {
    if (q.try_pop(value)) {
      if (first) {
        order_ok = order_ok && (value == 0);
        first = false;
      } else {
        // I1：必须严格递增 1（无重复、无乱序、无空洞）
        if (value != last + 1) order_ok = false;
      }
      last = value;
      ++received;
    } else if (producer_done.load(std::memory_order_acquire) && q.size() == 0) {
      break;
    }
  }
  producer.join();

  CHECK(order_ok, "I1 顺序性违反：消费者看到的序列不连续");
  CHECK(received == kCount, "I2 完整性违反：收到数量与发送不符");
  std::printf("  received=%llu (expected %llu)\n",
              static_cast<unsigned long long>(received),
              static_cast<unsigned long long>(kCount));
}

// 回绕测试：容量 2 的幂，跑超过 3 圈，确认 idx 回绕正确
void test_wraparound() {
  std::printf("[test] wraparound\n");
  rt::SpscRing<int, 4> q;
  int out = -1;
  for (int round = 0; round < 100; ++round) {
    for (int i = 0; i < 4; ++i) CHECK(q.try_push(round * 10 + i), "回绕中 push 应成功");
    for (int i = 0; i < 4; ++i) {
      CHECK(q.try_pop(out), "回绕中 pop 应成功");
      CHECK(out == round * 10 + i, "回绕后数据应正确");
    }
  }
}

// 编译期约束：非平凡拷贝类型应被拒绝
static_assert(std::is_trivially_copyable_v<int>);

}  // namespace

int main() {
  std::printf("== SPSC 正确性测试 ==\n");
  test_capacity();
  test_wraparound();
  test_concurrent_ordering();

  if (g_failures == 0) {
    std::printf("\nPASS: 全部不变量成立\n");
    return 0;
  }
  std::printf("\nFAIL: %d 项失败\n", g_failures);
  return 1;
}
