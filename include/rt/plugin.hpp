// SPDX-License-Identifier: MIT
#pragma once
//
// rt/plugin.hpp — 传感器 / 策略 / 执行器 三件套抽象
//
// 为什么是这三个而不是更多：
//   任何机器人系统都能拆成 "读观测 -> 算动作 -> 写动作"。
//   拆得再细（感知、规划、控制）是算法的层次，不是运行时的层次。
//   运行时只需要保证这三段的时序契约，算法内部怎么组织是策略作者的事。
//
// 关键设计：所有接口都是 noexcept + 无分配 + 固定时间预算。
// 任何可能阻塞的操作（IO、推理、日志）都不允许出现在接口实现里。

#include <cstddef>
#include <cstdint>

namespace rt {

// 观测：一帧传感器数据。真实系统里图像走共享内存句柄，
// 这里用 POD 描述，保证在 SPSC 队列里可平凡拷贝。
struct Observation {
  std::uint64_t seq = 0;        // 单调递增帧号，用于检测丢帧
  std::uint64_t stamp_ns = 0;   // 采集时刻
  double joint_pos[8]{};        // 关节位置
  double joint_vel[8]{};        // 关节速度
  std::uint32_t image_handle = 0;  // 共享内存槽位号，0 表示无图
  std::uint8_t dof = 0;
};

// 动作：一帧控制指令
struct Action {
  std::uint64_t seq = 0;
  double joint_target[8]{};
  double gripper = 0.0;
  std::uint8_t dof = 0;
};

class Sensor {
 public:
  virtual ~Sensor() = default;
  // 非阻塞读取最新观测。返回 false 表示暂无新数据。
  virtual bool poll(Observation& out) noexcept = 0;
  virtual const char* name() const noexcept = 0;
};

class Policy {
 public:
  virtual ~Policy() = default;
  // 同步单步推理：给定观测，产出一步动作。
  virtual void infer(const Observation& obs, Action& out) noexcept = 0;

  // 批量推理：一次前向产出 n 步动作。
  // 这是真实 VLA 的形态（一次 forward 出 H 步 action chunk），
  // 推理成本与 n 几乎无关。默认实现退化成循环单步，
  // 真实策略应重写它以反映真实的成本模型。
  virtual void infer_chunk(const Observation& obs, Action* out, std::uint32_t n) noexcept {
    for (std::uint32_t i = 0; i < n; ++i) infer(obs, out[i]);
  }

  // 策略的最坏推理耗时估计，用于决定 chunk 长度和线程模型
  virtual std::uint64_t worst_case_ns() const noexcept = 0;
  virtual const char* name() const noexcept = 0;
};

class Actuator {
 public:
  virtual ~Actuator() = default;
  virtual void write(const Action& a) noexcept = 0;
  virtual const char* name() const noexcept = 0;
};

}  // namespace rt
