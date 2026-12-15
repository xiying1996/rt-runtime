// SPDX-License-Identifier: MIT
#pragma once
//
// rt/rt_thread.hpp — 实时线程设置
//
// 控制环的抖动有三个来源，按影响从大到小：
//   1. 调度延迟 —— 线程被抢占/没被及时唤醒      <- 占 90%
//   2. 定时器粒度 —— sleep 的实际精度
//   3. 代码本身 —— 缓存、分支、内存分配
//
// 绝大多数人只优化第 3 项，然后困惑为什么 p99 还是几毫秒。
// 这个头文件处理第 1 项：把线程提到实时调度策略。

#include <pthread.h>

#include <cerrno>
#include <cstdio>
#if defined(__linux__)
#include <sys/mman.h>
#endif

namespace rt {

enum class RtResult { kOk, kNotPermitted, kUnsupported, kFailed };

inline const char* to_string(RtResult r) {
  switch (r) {
    case RtResult::kOk: return "ok";
    case RtResult::kNotPermitted: return "not-permitted";
    case RtResult::kUnsupported: return "unsupported";
    case RtResult::kFailed: return "failed";
  }
  return "?";
}

// 把当前线程设为实时调度（Linux: SCHED_FIFO / macOS: SCHED_FIFO）
//
// 注意 Linux 上需要 CAP_SYS_NICE 或 root，或设置
//   /etc/security/limits.d/rt.conf:  @yourgroup - rtprio 95
// macOS 上普通用户即可设置，但主线程已有特殊处理，子线程更可靠。
inline RtResult promote_current_thread_to_rt(int priority = 80) {
#if defined(__APPLE__) || defined(__linux__)
  sched_param param{};
  param.sched_priority = priority;
  const int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
  if (rc == 0) return RtResult::kOk;
  if (rc == EPERM || rc == EACCES) return RtResult::kNotPermitted;
  if (rc == EINVAL) return RtResult::kUnsupported;
  return RtResult::kFailed;
#else
  (void)priority;
  return RtResult::kUnsupported;
#endif
}

// 锁住内存，避免控制环路径上的缺页中断（Linux 需要 CAP_IPC_LOCK）
inline bool lock_memory() {
#if defined(__linux__)
  return mlockall(MCL_CURRENT | MCL_FUTURE) == 0;
#else
  return false;  // macOS 无对应语义
#endif
}

}  // namespace rt
