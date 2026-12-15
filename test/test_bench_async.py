#!/usr/bin/env python3
"""test_bench_async.py — 对仿真结果做性质断言（property test）

不硬编码具体数字（那会让每次微调都失败），而是断言**必须成立的性质**：

  1. 推理次数随 H 单调不增        —— chunk 越长，重规划越少
  2. 控制频率随 H 单调不减        —— 延迟掩盖有效
  3. 平均观测陈旧度随 H 单调不减  —— 代价真实存在（这是主指标）
  4. H=32 的陈旧度 > 3x H=1       —— 代价是可测量的量级，不是噪声
  5. 仿真结果完全确定性            —— 跑两次输出必须逐字节相同

第 5 条是最重要的：它是"这个基准可信"的前提。
如果哪天有人往仿真里塞了真实时间或随机数，这个测试会立刻炸。

用法: python3 test/test_bench_async.py
"""

import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BIN = ROOT / "build" / "bench_async"


def run() -> list[dict]:
    if not BIN.exists():
        sys.exit(f"找不到 {BIN}，先 cmake --build build")
    out = subprocess.run([str(BIN), "--json"], capture_output=True, text=True, check=True)
    return [json.loads(line) for line in out.stdout.splitlines() if line.strip()]


def main() -> int:
    rows = run()
    async_rows = [r for r in rows if r["config"] != "sync"]
    failures: list[str] = []

    def check(cond: bool, msg: str) -> None:
        if not cond:
            failures.append(msg)

    # 1. 推理次数单调不增
    infs = [r["inferences"] for r in async_rows]
    check(
        all(a >= b for a, b in zip(infs, infs[1:])),
        f"推理次数应随 H 单调不增，实际 {infs}",
    )

    # 2. 控制频率单调不减
    hzs = [r["control_hz"] for r in async_rows]
    check(
        all(a <= b + 1e-6 for a, b in zip(hzs, hzs[1:])),
        f"控制频率应随 H 单调不减，实际 {hzs}",
    )

    # 3. 平均陈旧度单调不减（平滑指标，不受 chunk 相位影响）
    lats = [r["staleness_ms"] for r in async_rows]
    check(
        all(a <= b + 1.0 for a, b in zip(lats, lats[1:])),
        f"平均陈旧度应随 H 单调不减，实际 {lats}",
    )

    # 4. 代价量级显著
    check(
        lats[-1] > 3 * lats[0],
        f"H=32 的陈旧度({lats[-1]:.0f}ms)应显著大于 H=1({lats[0]:.0f}ms)",
    )

    # 5. 确定性
    a = subprocess.run([str(BIN), "--json"], capture_output=True, text=True, check=True).stdout
    b = subprocess.run([str(BIN), "--json"], capture_output=True, text=True, check=True).stdout
    check(a == b, "仿真结果不确定：两次运行输出不同（是否引入了真实时间或随机数？）")

    # 6. sync 基线：控制频率必须被推理锁死
    sync = next(r for r in rows if r["config"] == "sync")
    check(
        sync["control_hz"] < 40,
        f"sync 控制频率应被 30ms 推理锁死在 ~33Hz，实际 {sync['control_hz']:.1f}",
    )

    if failures:
        print("FAIL")
        for f in failures:
            print("  -", f)
        return 1

    print("PASS: 所有性质断言通过")
    print(f"  推理次数   {infs}")
    print(f"  控制频率   {[round(h, 1) for h in hzs]}")
    print(f"  平均陈旧度 {[round(l, 0) for l in lats]}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
