// 终端色彩探测实现（T023）：Windows 探测性置 VT 位后立即还原；POSIX 按 isatty(2)
#include "plat_term.h"

#include <stdlib.h>

#include "plat/plat_atomic.h"

// NO_COLOR 非空即显式关闭（07 §3）；NULL/空串视为未设置
static bool noColorSet(void) {
  const char* nc = getenv("NO_COLOR");
  return nc != NULL && nc[0] != '\0';
}

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// GetConsoleMode 成功即 stderr 为控制台（等价 isatty）；再探测性置 VT 位验证支持后还原原模式
static bool probeColors(void) {
  if (noColorSet()) {
    return false;
  }
  HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
  if (err == NULL || err == INVALID_HANDLE_VALUE) {
    return false;
  }
  DWORD mode = 0;
  if (!GetConsoleMode(err, &mode)) {
    return false;  // 重定向（管道/文件）：非 TTY
  }
  if ((mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0) {
    return true;  // 宿主终端已开启 VT（Windows Terminal 等）
  }
  if (!SetConsoleMode(err, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
    return false;  // 旧控制台不支持 VT：降级纯文本
  }
  (void)SetConsoleMode(err, mode);  // 探测即还原——不持久改动用户终端状态
  return true;
}

#else
#include <unistd.h>

static bool probeColors(void) {
  return !noColorSet() && isatty(2) != 0;
}
#endif

bool msPlatColorsEnabled(void) {
  // 进程级缓存: 0 = 未探测，1 = 关，2 = 开。首次调用可来自 worker 线程（T029：后台 G 的 traceback 钩子）——
  // 探测结果 release 写入、acquire 读取；并发首调时各线程各探测一次（幂等无害），读者不会见到撕裂的中间态
  static PlatAtomic cached = {0};
  const ms_i64 seen = platAtomicLoad(&cached, memory_order_acquire);
  if (seen != 0) {
    return seen == 2;
  }
  const ms_i64 result = probeColors() ? 2 : 1;
  platAtomicStore(&cached, result, memory_order_release);
  return result == 2;
}
