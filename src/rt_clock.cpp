// SPDX-License-Identifier: MIT
#include "rt/rt_clock.hpp"

#include <chrono>
#include <thread>

namespace rt {

CounterCalibration calibrate_counter() {
  CounterCalibration cal;
  if (hw_counter() == 0) return cal;

  // 用两次 steady_clock 夹逼，取中间一段，抵消调用开销
  using clk = std::chrono::steady_clock;
  const auto t0 = clk::now();
  const auto c0 = hw_counter();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  const auto c1 = hw_counter();
  const auto t1 = clk::now();

  const double ns = static_cast<double>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
  const double ticks = static_cast<double>(c1 - c0);
  if (ticks <= 0.0 || ns <= 0.0) return cal;

  cal.ns_per_tick = ns / ticks;
  cal.valid = true;
  return cal;
}

}  // namespace rt
