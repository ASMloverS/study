#ifndef INCLUDE_MS_PLAT_PLAT_THREAD_H_
#define INCLUDE_MS_PLAT_PLAT_THREAD_H_

#include <stdbool.h>

#include "common/common.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

typedef struct PlatThread PlatThread;
typedef void (*PlatThreadFn)(void* arg);

// 生命周期约定：create → join 恰一次 → destroy；重复 join 或未 join 即 destroy 为 UB
bool platThreadCreate(PlatThread** t, PlatThreadFn fn, void* arg);
void platThreadJoin(PlatThread* t);
void platThreadDestroy(PlatThread* t);
void platThreadYield(void);  // 让出处理器一次（GC 线程步间退让；无就绪线程时立即返回）

int32_t platCpuCount(void);           // 逻辑处理器数（探测失败返回 1）
void platThreadSleepMs(uint32_t ms);  // 休眠（单测等待线程就位；timers 归 T032）

typedef struct PlatMutex {
#if defined(_WIN32)
  SRWLOCK lock;
#else
  pthread_mutex_t mutex;
#endif
} PlatMutex;

bool platMutexInit(PlatMutex* m);
void platMutexDestroy(PlatMutex* m);
void platMutexLock(PlatMutex* m);
bool platMutexTryLock(PlatMutex* m);  // 非阻塞尝试加锁，立即返回成功与否
void platMutexUnlock(PlatMutex* m);

typedef struct PlatCond {
#if defined(_WIN32)
  CONDITION_VARIABLE cond;
#else
  pthread_cond_t cond;
#endif
} PlatCond;

bool platCondInit(PlatCond* c);
void platCondDestroy(PlatCond* c);
void platCondWait(PlatCond* c, PlatMutex* m);  // 存在虚假唤醒，调用方必须以谓词循环包裹
bool platCondTimedWait(PlatCond* c, PlatMutex* m, uint32_t ms);  // 限时等待（false = 超时）；虚假唤醒同上
void platCondSignal(PlatCond* c);
void platCondBroadcast(PlatCond* c);

ms_u64 platThreadId(void);  // 调用线程标识，恒非 0（仅作相等比较：GC 锁重入判定）

#endif
