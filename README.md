# rt-runtime

[![bench](https://github.com/xiying1996/rt-runtime/actions/workflows/bench.yml/badge.svg)](https://github.com/xiying1996/rt-runtime/actions/workflows/bench.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

**Real-time runtime for embodied policies.** Gets a VLA policy out of a Python
notebook and into a deterministic control loop on the robot.

> Status: M0/M1 done (SPSC queue, control-loop skeleton, async-inference
> simulation). Hardware integration is on the roadmap.

---

## The problem this solves

The model layer of embodied AI is already well served by open source —
[LeRobot](https://github.com/huggingface/lerobot),
[OpenPI](https://github.com/Physical-Intelligence/openpi), π0/π0.5 weights are
all available. What blocks deployment is not the model, it is **putting that
model inside a deterministic control loop**:

| Problem | Typical Python stack | What this does |
|---|---|---|
| Control-loop jitter | `time.sleep` is at the scheduler's mercy; p99 in the ms range | hybrid sleep + spin + RT priority |
| Inter-thread transport | GIL serialisation / DDS serialisation copies | lock-free SPSC ring, zero copy |
| Inference blocks control | synchronous call; one 30 ms forward pass drops 3 cycles | action chunking, async inference |
| Memory | GC pauses anywhere, including the control path | pre-allocated, no malloc on the control path |

### Headline numbers

Apple M2 Pro, 12 cores, clang 21, Release build. 500 Hz control loop:

| Tick method | p50 | p99 | max |
|---|---|---|---|
| Python `time.sleep` | 408 µs | 3648 µs | 6501 µs |
| C++ `sleep_until` (textbook) | 675 µs | 997 µs | 1116 µs |
| **C++ hybrid sleep + spin + RT priority** | **0.0 µs** | **0.2 µs** | **40 µs** |

**The takeaway: jitter comes from scheduling, not from the language.**
Rewriting Python in C++ barely helps (408 µs → 675 µs, i.e. worse). Raising
the thread to real-time scheduling gives three orders of magnitude.

### Same benchmark on Linux (GitHub Actions, ubuntu-latest)

The interesting part here is the last row: the CI container **does not grant
`SCHED_FIFO`** (`rt_prio: not-permitted`), yet the hybrid sleep+spin loop still
lands at 48 ns p50 — a **1269×** improvement over the naive loop. You do not
need a real-time kernel to benefit from this; the scheduling discipline carries
most of the gain on its own.

| Tick method | p50 | p99 | max | RT priority |
|---|---|---|---|---|
| C++ `sleep_until` (naive) | 60.9 µs | 65.7 µs | 222.7 µs | granted |
| C++ hybrid sleep + spin | **0.05 µs** | **0.07 µs** | 6.9 µs | granted |
| C++ hybrid sleep + spin + RT | **0.048 µs** | **0.066 µs** | 1.8 µs | **denied** |

Lock-free SPSC ring: **68–77 M msg/s** on M2 Pro (13–15 ns/msg with a 64-byte
payload), **16.8 M msg/s** on a shared GitHub runner (59.7 ns/msg), verified
race-free under TSan, 2 M messages with zero loss and zero reordering.

Full measurements, the action-chunking trade-off table (how observation
staleness grows with chunk length H), and every design decision with its
reasoning are in the Chinese sections below.

<details>
<summary>中文正文（点击展开）</summary>

## 为什么需要这个

具身智能的模型层已经开源得很好——[LeRobot](https://github.com/huggingface/lerobot)、[OpenPI](https://github.com/Physical-Intelligence/openpi)、π0/π0.5 的权重都拿得到。真正卡住落地的不是模型，是**把模型塞进一个确定性的控制环**：

| 问题 | Python 生态现状 | 本项目的做法 |
|---|---|---|
| 控制周期抖动 | `time.sleep` 受调度器摆布，p99 达毫秒级 | 混合睡眠 + 自旋 + 实时调度 |
| 线程间通信 | GIL 序列化 / DDS 序列化拷贝 | 无锁 SPSC 环形队列，零拷贝 |
| 推理阻塞控制 | 同步调用，一次 30ms 就丢 3 个周期 | action chunking 异步推理 |
| 内存 | GC 随时插入停顿 | 预分配，控制路径无 malloc |

---

## 实测数据

macOS / Apple M2 Pro / 12 核 / clang 21 / Release。每组 3 秒。

### 1. 控制环抖动（核心指标）

| 节拍方式 | 频率 | p50 | p99 | max |
|---|---|---|---|---|
| Python `time.sleep` | 500 Hz | 408 µs | 3648 µs | 6501 µs |
| C++ `sleep_until`（教科书做法） | 500 Hz | 675 µs | 997 µs | 1116 µs |
| C++ 混合睡眠 + 自旋 | 500 Hz | 174 µs | 273 µs | 406 µs |
| **C++ 混合 + 自旋 + RT 优先级** | 500 Hz | **0.0 µs** | **0.2 µs** | **40 µs** |
| C++ `sleep_until` | 1000 Hz | 343 µs | 741 µs | 8803 µs |
| C++ 混合 + 自旋 + RT 优先级 | 1000 Hz | 0.0 µs | 0.2 µs | 11 µs |

**结论**：抖动主要来自**调度**，而不是语言或代码。
把 Python 换成 C++ 几乎没用（408µs → 675µs，甚至更差）；把线程提成实时调度才有 3 个数量级的改善。

### 2. SPSC 队列

| 指标 | 值 |
|---|---|
| 吞吐 | **68~77 M msg/s**（13~15 ns/msg，含 64 字节 payload） |
| false sharing 对齐收益 | **1.23×** |
| TSan 并发校验 | 无数据竞争，200 万条消息零丢失、零乱序 |

### 3. action chunking 权衡

控制周期 10ms，单次推理 30ms，扰动在 1.5s 处施加阶跃，12 个相位平均：

| 配置 | 实际控制 Hz | 推理次数/3s | 平均观测陈旧度 | 跟踪 RMS |
|---|---|---|---|---|
| sync（每周期同步等） | 33.3 | 100 | 0 ms | 0.007 |
| H=1 | 33.0 | 99 | 30 ms | 0.070 |
| H=2 | 49.7 | 75 | 35 ms | 0.067 |
| H=4 | 66.3 | 50 | 45 ms | 0.064 |
| H=8 | 79.7 | 30 | 65 ms | 0.061 |
| H=10 | 83.0 | 25 | 75 ms | 0.060 |
| H=16 | 88.3 | 17 | 104 ms | 0.057 |
| H=32 | 93.7 | 9 | 182 ms | 0.060 |

**这张表就是选型依据**：
- 同步推理把控制频率锁死在 33Hz（= 1/30ms），无论控制环设计成多少 Hz。
- H 增大，控制频率逼近 100Hz、推理次数下降 11 倍（延迟被掩盖）。
- 代价是观测陈旧度线性上升：H=32 时执行的动作基于 182ms 前的观测。
- 选 H 的规则：**在「陈旧度 < 任务扰动容忍时间」约束下取最大 H**。任务不怕扰动（如静态抓取）可以取大，需要快速反应（如接抛）必须取小。

---

## 快速开始

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

./build/bench_ring            # 抖动 + 吞吐 + false sharing
./build/bench_async           # chunking 权衡
./build/bench_async --json    # 机器可读

cd build && ctest --output-on-failure   # 正确性 + 性质回归测试
```

Linux 上要拿到完整的实时数据，需要 rtprio 权限：

```bash
sudo sh -c 'echo "@$(id -gn) - rtprio 95" > /etc/security/limits.d/rt.conf'
```

---

## 设计决策（面试可讲的部分）

### 为什么用 SPSC 而不是 MPSC

机器人系统里每条数据通路天然是单生产者单消费者：相机线程 → 控制线程，控制线程 → 执行器线程。SPSC 不需要 CAS，只需 release/acquire 配对，比 MPSC 快一个数量级，而且**可证明正确**——没有 ABA，不需要 hazard pointer 或 epoch 回收。

### 为什么队列里不放 `shared_ptr`

`shared_ptr` 的引用计数是原子 RMW，每次拷贝都隐含一次跨核总线事务，会把无锁队列退化成锁竞争。队列里只放 POD 或裸指针 + 显式所有权协议。

### 为什么用绝对时间睡眠

```cpp
next += period;              // 绝对：误差不累积
sleep_until(next - slack);   // 提前醒
while (now() < next) {}      // 自旋到点
```

用相对 `sleep_for(period)` 会让每次的调度延迟**累加**，1 分钟后周期就漂了几十毫秒。

### 自旋窗口不能随便填（踩过的坑）

`spin_slack` 必须**大于 OS 定时器的最小睡眠粒度**。实测数据：

| slack | 500Hz 结果 |
|---|---|
| 300 µs | p50 = 110 µs（睡眠落在 ~500µs 粒度上，醒来已晚） |
| 500 µs | p50 = 0 µs |
| 1500 µs | 出现 24 秒级离群值（请求小于粒度被舍入） |

经验法则：`slack ∈ [2× 定时器粒度, 0.4× 周期]`。

### 为什么用离散事件仿真测 chunking，而不是真实线程

因为真实线程的结果**不可复现**。同一个 `bench_async` 在机器有负载时能从 3 秒漂到 900 秒，得到的不是"性质"而是"当时的运气"。

所以两件事分开测：
- **时序正确性** → `bench_ring` 用真实线程 + TSan 验证
- **算法权衡** → `bench_async` 用确定性仿真，结果逐字节可复现，能进 CI 做回归

`test/test_bench_async.py` 断言的是**性质**而非具体数值：推理次数随 H 单调不增、陈旧度随 H 单调不减、两次运行输出必须完全相同。最后一条保证没人往仿真里偷偷塞真实时间或随机数。

---

## 目录

```
include/rt/
  spsc_ring.hpp    无锁 SPSC 环形队列
  rt_clock.hpp     高精度计数器 + 延迟直方图
  rt_thread.hpp    实时调度 / 内存锁定
  plugin.hpp       Sensor / Policy / Actuator 抽象
  control_loop.hpp 控制环骨架
  async_policy.hpp 异步推理 + latest-wins 槽位
src/
  bench_ring.cpp   抖动 / 吞吐 / false sharing
  bench_async.cpp  chunking 权衡（离散事件仿真）
test/
  test_spsc.cpp    无锁不变量测试（可跑 TSan）
  test_bench_async.py  仿真性质回归
```

---

## Roadmap

- [x] **M0** SPSC 队列 + 抖动基准 + CI
- [x] **M1** 控制环框架 + 异步推理 + 性质测试
- [ ] **M2** 共享内存零拷贝图像传输（替代 DDS 序列化）
- [ ] **M3** ONNX Runtime / TensorRT 后端，C++ 侧策略推理
- [ ] **M4** 真实 VLA（π0.5）接入，验证仿真结论
- [ ] **M5** SO-101 实机闭环，发布 LeRobot 插件

---

## License

MIT

</details>
