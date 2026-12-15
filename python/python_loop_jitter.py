#!/usr/bin/env python3
"""python_loop_jitter.py — 对照组：纯 Python 控制环的抖动

这是整个基准里最容易被质疑的一环，所以必须说清楚它测的是什么：

  * 它**不测模型推理**。测的是"一个 500Hz 空转控制环能有多准"。
  * 结论：Python 本身不是抖动的主要来源——CPython 的 sleep 精度和 C 差不多。
  * 真正的差距在**推理阶段**：GIL 让推理线程和控制线程互相阻塞，
    PyTorch 的 allocator 和 GC 会在任意时刻插入几十毫秒的停顿。
    那部分要接上真实模型才能测出来（见 README 的"下一步"）。

所以这个脚本的作用是**排除一个错误假设**：不要以为"换成 C++ 就好了"
是废话，要知道好在哪一段。诚实地量，才知道该优化什么。

用法: python3 python_loop_jitter.py
"""

import statistics
import time


def bench(hz: int, seconds: int) -> None:
    period = 1.0 / hz
    total = hz * seconds
    samples = []
    next_t = time.perf_counter() + period
    for _ in range(total):
        now = time.perf_counter()
        if next_t > now:
            time.sleep(next_t - now)
        now = time.perf_counter()
        late = (now - next_t) * 1e9
        samples.append(max(late, 0.0))
        next_t += period

    samples.sort()

    def pct(p):
        return samples[int(p * (len(samples) - 1))]

    print(
        f"[jitter/python] {hz:4d} Hz x {seconds}s  "
        f"p50={pct(0.50)/1000:7.1f}us  p99={pct(0.99)/1000:7.1f}us  "
        f"p99.9={pct(0.999)/1000:7.1f}us  max={samples[-1]/1000:7.1f}us"
    )


if __name__ == "__main__":
    print("== python control-loop jitter (no model inference) ==")
    bench(500, 3)
    bench(1000, 3)
