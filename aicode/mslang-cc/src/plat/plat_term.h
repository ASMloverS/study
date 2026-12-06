// 终端色彩能力一次性探测（T023，07 §3）：VT 可用且 stderr 是 TTY 且无 NO_COLOR → true
#ifndef INCLUDE_MS_PLAT_PLAT_TERM_H_
#define INCLUDE_MS_PLAT_PLAT_TERM_H_

#include <stdbool.h>

bool msPlatColorsEnabled(void);  // 进程级缓存（首次调用探测；线程安全——结果原子发布，并发首调各探测一次）

#endif  // INCLUDE_MS_PLAT_PLAT_TERM_H_
