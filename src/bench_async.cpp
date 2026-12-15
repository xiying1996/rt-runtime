// SPDX-License-Identifier: MIT
//
// bench_async.cpp — action chunking 的延迟 / 响应性权衡（离散事件仿真）
//
// 回答一个具体问题：
//   "策略一次推理要 30ms，控制环要 100Hz，chunk 长度 H 该选多少？"
//
// 为什么用离散事件仿真而不是实时线程：
//   实时线程版的结论会被机器负载、残留进程、调度噪声污染
//   （实测同一份代码，耗时能从 3 秒漂到 900 秒）。
//   仿真是确定性的：同样输入永远得到同样数字，能直接进 CI 做回归。
//   真实线程的时序正确性由 bench_ring 单独验证——两件事分开测，各自才可信。
//
// 建模：
//   - 被控对象：一阶惯性 pos' = (target - pos)/tau，tau = 50ms
//   - 名义参考：0.5Hz 正弦（策略可预判，不产生误差）
//   - 扰动：t=1.5s 对 pos 施加阶跃（策略不可预判）
//   - 策略：target = nominal - k*(pos_observed - nominal)
//   - 推理：一次前向固定 30ms，产出 H 步动作，基于发起时刻的观测
//
// 核心指标「扰动信息延迟」：
//   从扰动发生，到执行器首次执行"基于扰动后观测算出的动作"的时长。
//   它 = 当前 chunk 剩余步数 × 周期 + 推理耗时，随 H 线性增长。
//   这个量比"平均误差"有意义得多——它直接对应任务能容忍多大的外力干扰。
//
// 用法: ./bench_async [--json]
//
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kDt = 0.010;         // 控制周期 10ms = 100Hz
constexpr double kLatency = 0.030;    // 推理耗时 30ms
constexpr double kTau = 0.050;        // 对象时间常数 50ms
constexpr double kGain = 0.5;         // 修正增益
constexpr double kFreq = 0.5;         // 名义轨迹 0.5Hz
constexpr double kDisturbAmp = 0.5;   // 扰动幅度
constexpr double kDuration = 3.0;     // 仿真时长
constexpr double kEps = 1e-9;

double nominal(double t) { return std::sin(2.0 * kPi * kFreq * t); }

struct Result {
  std::string label;
  std::uint32_t chunk = 0;
  double control_hz = 0.0;
  std::uint64_t inferences = 0;
  double info_latency_ms = -1.0;  // 扰动信息延迟（相位敏感，仅参考）
  double mean_staleness_ms = 0.0; // 平均观测陈旧度（平滑、单调，主指标）
  double track_rms = 0.0;         // 无扰动时的名义跟踪 RMS（滞后代价）
  double post_rms = 0.0;          // 扰动后跟踪 RMS（抗扰能力）
};

// sync=true  : 每周期同步等推理（控制频率被锁死在 1/latency）
// sync=false : 异步 chunk，控制频率 = 1/dt
// disturb_at: 扰动时刻。单次扰动的结果对"扰动落在 chunk 的第几步"极其敏感，
//             所以外部会扫多个相位取平均，得到不依赖相位的稳健结论。
Result simulate(const std::string& label, std::uint32_t H, bool sync_mode, double disturb_at) {
  const int steps = static_cast<int>(kDuration / kDt);

  double pos = 0.0;
  double target = 0.0;

  bool have_chunk = false;
  double chunk_obs_t = 0.0;      // 该 chunk 基于哪个时刻的观测
  std::uint32_t chunk_cursor = 0;
  double chunk_correction = 0.0;

  bool inferring = false;
  double infer_start_t = 0.0;
  double infer_obs_pos = 0.0;

  std::uint64_t inferences = 0;
  std::uint64_t ticks = 0;
  double staleness_sum = 0.0;

  bool disturbed = false;
  bool got_fresh_action = false;
  bool recovered = false;
  double info_latency = -1.0;
  double recovery = -1.0;
  double pre_disturb_pos = 0.0;
  std::vector<double> post_errors;
  std::vector<double> track_errors;

  // 同步模式下控制周期被拉长到推理耗时
  const double effective_dt = sync_mode ? std::max(kDt, kLatency) : kDt;
  const int sync_steps = static_cast<int>(kDuration / effective_dt);

  auto do_tick = [&](double t, bool use_fresh) {
    // 执行一个控制周期
    if (have_chunk && chunk_cursor < H) {
      target = nominal(t) + chunk_correction;
      ++chunk_cursor;
      ++ticks;
      staleness_sum += (t - chunk_obs_t) * 1000.0;  // ms

      // 扰动信息延迟：首次执行"基于扰动后观测"的动作
      if (disturbed && !got_fresh_action && chunk_obs_t > disturb_at) {
        got_fresh_action = true;
        info_latency = t - disturb_at;
      }
    } else if (!have_chunk) {
      target = nominal(t);  // 冷启动：无修正
    }
    (void)use_fresh;

    // 对象积分
    const double alpha = std::min(1.0, effective_dt / kTau);
    pos += (target - pos) * alpha;

    // 名义跟踪误差：只统计扰动之前，纯净地反映"观测陈旧 -> 跟踪滞后"
    if (!disturbed && t > 0.3) {
      track_errors.push_back(std::abs(pos - nominal(t)));
    }

    // 扰动
    if (!disturbed && t >= disturb_at - kEps) {
      disturbed = true;
      pre_disturb_pos = pos;
      pos += kDisturbAmp;
    } else if (disturbed) {
      if (!recovered && std::abs(pos - pre_disturb_pos) < 0.1 * kDisturbAmp) {
        recovered = true;
        recovery = t - disturb_at;
      }
      if (t - disturb_at <= 0.5 + kEps) {
        post_errors.push_back(std::abs(pos - nominal(t)));
      }
    }
  };

  if (sync_mode) {
    // 同步：每步先等推理完成，再执行。观测在执行前一刻采集（新鲜）。
    for (int i = 0; i < sync_steps; ++i) {
      const double t = static_cast<double>(i) * effective_dt;
      ++inferences;
      chunk_obs_t = t;
      chunk_correction = -kGain * (pos - nominal(t));
      have_chunk = true;
      chunk_cursor = 0;
      do_tick(t, true);
    }
  } else {
    for (int i = 0; i < steps; ++i) {
      const double t = static_cast<double>(i) * kDt;

      // 1) 推理完成？产出新 chunk，基于发起时刻的观测
      if (inferring && t >= infer_start_t + kLatency - kEps) {
        inferring = false;
        ++inferences;
        chunk_obs_t = infer_start_t;
        chunk_correction = -kGain * (infer_obs_pos - nominal(infer_start_t));
        have_chunk = true;
        chunk_cursor = 0;
      }

      // 2) 执行
      do_tick(t, false);

      // 3) chunk 用完且无推理在飞 -> 发起新推理（不等待）
      if (!inferring && (!have_chunk || chunk_cursor >= H)) {
        inferring = true;
        infer_start_t = t;
        infer_obs_pos = pos;
      }
    }
  }

  Result r;
  r.label = label;
  r.chunk = H;
  r.inferences = inferences;
  r.control_hz = static_cast<double>(ticks) / kDuration;
  r.info_latency_ms = got_fresh_action ? info_latency * 1000.0 : -1.0;
  r.mean_staleness_ms = ticks ? staleness_sum / static_cast<double>(ticks) : 0.0;
  (void)recovered;
  (void)recovery;
  if (!track_errors.empty()) {
    double s = 0.0;
    for (double e : track_errors) s += e * e;
    r.track_rms = std::sqrt(s / static_cast<double>(track_errors.size()));
  }
  if (!post_errors.empty()) {
    double s = 0.0;
    for (double e : post_errors) s += e * e;
    r.post_rms = std::sqrt(s / static_cast<double>(post_errors.size()));
  }
  return r;
}

}  // namespace

int main(int argc, char** argv) {
  bool json = false;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--json") == 0) json = true;
  }

  // 扫多个扰动相位取平均：单次扰动落在 chunk 的第几步是随机的，
  // 只测一个相位会得到"运气"而不是"性质"。
  constexpr double kDisturbBase = 1.5;
  constexpr int kPhases = 12;

  auto average = [&](const std::string& label, std::uint32_t H, bool sync_mode) {
    double lat_sum = 0, rms_sum = 0, track_sum = 0, stale_sum = 0;
    int lat_n = 0;
    double hz_sum = 0, inf_sum = 0;
    for (int p = 0; p < kPhases; ++p) {
      // 关键：相位必须覆盖**整个 chunk 周期** H*dt，
      // 否则只是在一个控制周期内抖动，测不到"扰动落在 chunk 第几步"的影响。
      const double span = std::max(1u, H) * kDt;
      const double at = kDisturbBase + static_cast<double>(p) * span / kPhases;
      const auto r = simulate(label, H, sync_mode, at);
      hz_sum += r.control_hz;
      inf_sum += static_cast<double>(r.inferences);
      if (r.info_latency_ms >= 0) {
        lat_sum += r.info_latency_ms;
        ++lat_n;
      }
      rms_sum += r.post_rms;
      track_sum += r.track_rms;
      stale_sum += r.mean_staleness_ms;
    }
    Result out;
    out.label = label;
    out.chunk = H;
    out.control_hz = hz_sum / kPhases;
    out.inferences = static_cast<std::uint64_t>(inf_sum / kPhases);
    out.info_latency_ms = lat_n ? lat_sum / lat_n : -1.0;
    out.post_rms = rms_sum / kPhases;
    out.track_rms = track_sum / kPhases;
    out.mean_staleness_ms = stale_sum / kPhases;
    return out;
  };

  std::vector<Result> rows;
  rows.push_back(average("sync", 1, true));
  for (std::uint32_t h : {1u, 2u, 4u, 8u, 10u, 16u, 32u}) {
    rows.push_back(average("H=" + std::to_string(h), h, false));
  }

  if (json) {
    for (const auto& r : rows) {
      std::printf("{\"config\":\"%s\",\"chunk\":%u,\"control_hz\":%.1f,\"inferences\":%llu,"
                  "\"staleness_ms\":%.1f,\"info_latency_ms\":%.1f,\"track_rms\":%.4f,"
                  "\"post_rms\":%.4f}\n",
                  r.label.c_str(), r.chunk, r.control_hz,
                  static_cast<unsigned long long>(r.inferences), r.mean_staleness_ms,
                  r.info_latency_ms, r.track_rms, r.post_rms);
    }
    return 0;
  }

  std::printf("== action chunking 权衡（离散事件仿真，确定性可复现）==\n");
  std::printf("控制周期 %.0f ms | 单次推理 %.0f ms | tau=%.0f ms | 扰动 %.1fs 阶跃 %.1f | %d 相位平均\n\n",
              kDt * 1000, kLatency * 1000, kTau * 1000, kDisturbBase, kDisturbAmp, kPhases);
  std::printf("%-8s %-6s %-11s %-9s %-12s %-13s %-10s\n", "配置", "H", "实际控制Hz",
              "推理次数", "平均陈旧度ms", "信息延迟ms", "跟踪RMS");
  std::printf("%s\n", std::string(80, '-').c_str());

  for (const auto& r : rows) {
    char lat[24];
    if (r.info_latency_ms < 0)
      std::snprintf(lat, sizeof(lat), "无");
    else
      std::snprintf(lat, sizeof(lat), "%.0f", r.info_latency_ms);
    std::printf("%-8s %-6u %-11.1f %-9llu %-12.1f %-13s %-10.4f\n", r.label.c_str(), r.chunk,
                r.control_hz, static_cast<unsigned long long>(r.inferences),
                r.mean_staleness_ms, lat, r.track_rms);
  }

  std::printf(
      "\n读法：\n"
      "  sync   每周期同步等推理 -> 控制频率锁死在 %.0f Hz\n"
      "  H=1    异步但 chunk 太短，推理跟不上，控制频率同样上不去\n"
      "  H 增大 控制频率逼近 100Hz、推理次数下降（延迟被掩盖）\n"
      "         代价：扰动信息延迟 随 H 增长 —— 动作基于越来越旧的观测\n"
      "  选型   在「信息延迟 < 任务扰动容忍时间」约束下取最大 H\n",
      1.0 / kLatency);
  return 0;
}
