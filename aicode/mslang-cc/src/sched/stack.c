// 可增长栈实现（T028）：字节预算 + ×2 复制迁移（开放 upvalue location 重定基）
#include "sched/stack.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#include "obj/obj_func.h"
#include "sched/sched.h"
#include "vm/errors.h"

size_t msStackMaxBytes(void) {
  const char* env = getenv("MS_STACK_MAX");
  if (env != NULL && env[0] > ' ') {  // 拒前导空白（strtoull 自行跳过，须前置拦截）；尾随垃圾由 *end 判定
    errno = 0;  // 溢出时 strtoull 饱和至 ULLONG_MAX 并置 ERANGE：须以 errno 识别，否则等同无上限预算
    char* end = NULL;
    unsigned long long v = strtoull(env, &end, 10);
    // 槽数上限 INT32_MAX/4：容量倍增（stackCap * 2）与 +need+余量 不得溢出 int32；超出视同非法回落缺省
    const size_t slotCeil = (size_t)(INT32_MAX / 4) * sizeof(MsValue);
    if (errno == 0 && end != env && *end == '\0' && env[0] != '-' && (size_t)v >= 2 * MS_STACK_START_BYTES &&
        (size_t)v <= slotCeil) {
      return (size_t)v;
    }
  }
  return MS_STACK_MAX_BYTES;
}

// 同 call.c callErr 模式：errMsg 先行 → msVmRaiseFromSlot 物化真实异常（try/catch 可捕获）
static void stackOverflow(MsVM* vm) {
  snprintf(vm->errMsg, sizeof(vm->errMsg), "StackOverflowError: goroutine stack exceeds %zu bytes",
           vm->g->stackMaxBytes);
  msVmRaiseFromSlot(vm, -1);
}

// 开放 upvalue 槽位下标快照（复制迁移前记录——跨缓冲指针相减为 UB，T018 注记）
typedef struct UpvIdx {
  int32_t* idx;
} UpvIdx;

static UpvIdx upvIndex(MsObjUpvalue* head, const MsValue* stack) {
  int32_t n = 0;
  for (MsObjUpvalue* u = head; u != NULL; u = u->next) {
    n++;
  }
  UpvIdx r = {malloc(sizeof(int32_t) * (size_t)(n > 0 ? n : 1))};
  MS_ASSERT(r.idx != NULL);
  int32_t i = 0;
  for (MsObjUpvalue* u = head; u != NULL; u = u->next) {
    r.idx[i++] = (int32_t)(u->location - stack);
  }
  return r;
}

static void upvRebase(MsObjUpvalue* head, UpvIdx ix, MsValue* stack) {
  int32_t i = 0;
  for (MsObjUpvalue* u = head; u != NULL; u = u->next) {
    u->location = stack + ix.idx[i++];
  }
  free(ix.idx);
}

// 活跃值栈复制迁移：realloc ×2 后重定基。帧 base / try 记录 / ip 皆为下标或 chunk 偏移——
// 栈内唯一内指针即 upvalue location（spec §1 裁决 3，不建 frame map）
static void stackRealloc(MsVM* vm, int32_t newCap) {
  UpvIdx ix = upvIndex(vm->openUpvalues, vm->stack);
  vm->stack = realloc(vm->stack, sizeof(MsValue) * (size_t)newCap);
  MS_ASSERT(vm->stack != NULL);  // Release 下 OOM 为设计上致命（同 MS_ARRAY_PUSH）
  vm->stackCap = newCap;
  upvRebase(vm->openUpvalues, ix, vm->stack);
}

static size_t ctxBytes(int32_t stackCap, int32_t frameCap) {
  return (size_t)stackCap * sizeof(MsValue) + (size_t)frameCap * sizeof(MsFrame);
}

bool msGStackMakeRoom(MsVM* vm, int32_t needSlots) {
  MS_ASSERT(vm->g != NULL);
  if (vm->stackTop + needSlots <= vm->stackCap) {
    return true;
  }
  int32_t newCap = vm->stackCap == 0 ? (int32_t)(MS_STACK_START_BYTES / sizeof(MsValue)) : vm->stackCap * 2;
  if (newCap < vm->stackTop + needSlots) {
    newCap = vm->stackTop + needSlots;
  }
  if (ctxBytes(newCap, vm->frameCap) <= vm->g->stackMaxBytes) {
    stackRealloc(vm, newCap);
    return true;
  }
  // 超预算：应急扩至栈顶 + headroom——raise 路径自身要压栈（inst/msg root），msVmPush 亦先落槽（root）后 raise。
  // 已有错误在身时其后每次触顶的 push 再按 need + 64 续扩（无摊销；仅错误路径且长度有界——接受）
  stackRealloc(vm, vm->stackTop + needSlots + MS_STACK_HEADROOM_SLOTS);
  return false;
}

bool msGStackRaiseOverflow(MsVM* vm) {
  const bool erroring = vm->hasError;  // 首个溢出 raise 后 false；已有错误在身（raise 路径压栈触顶）则放行
  if (!erroring) {
    stackOverflow(vm);
  }
  return erroring;
}

bool msGStackEnsure(MsVM* vm, int32_t needSlots) {
  return msGStackMakeRoom(vm, needSlots) || msGStackRaiseOverflow(vm);
}

bool msGFramePush(MsVM* vm, MsFrame frame) {
  MS_ASSERT(vm->g != NULL);
  if (vm->frameCount >= vm->frameCap) {
    int32_t newCap = vm->frameCap == 0 ? (int32_t)(MS_STACK_START_BYTES / sizeof(MsFrame)) : vm->frameCap * 2;
    if (ctxBytes(vm->stackCap, newCap) > vm->g->stackMaxBytes) {
      if (vm->hasError) {  // 已有错误在身：不覆盖待处理 errMsg（与值侧 erroring 放行对称）
        return false;
      }
      stackOverflow(vm);  // raise 路径不压帧；值栈侧由 msGStackEnsure 应急余量保障
      return false;
    }
    vm->frames = realloc(vm->frames, sizeof(MsFrame) * (size_t)newCap);
    MS_ASSERT(vm->frames != NULL);
    vm->frameCap = newCap;
  }
  vm->frames[vm->frameCount++] = frame;
  return true;
}

int32_t msGStackReserve(MsG* g, int32_t slots) {
  if (slots > (1 << 30)) {  // 调用方可控 slots：再倍增即溢出 int32（且必超任何预算）——直接判超预算
    return 0;
  }
  int32_t cap = (int32_t)(MS_STACK_START_BYTES / sizeof(MsValue));
  while (cap < slots) {
    cap *= 2;
  }
  if ((size_t)cap * sizeof(MsValue) > g->stackMaxBytes) {
    return 0;
  }
  if (g->ctx.stackCap >= cap) {
    return g->ctx.stackCap;
  }
  UpvIdx ix = upvIndex(g->ctx.openUpvalues, g->ctx.stack);
  MsValue* p = realloc(g->ctx.stack, sizeof(MsValue) * (size_t)cap);
  if (p == NULL) {
    free(ix.idx);
    return 0;
  }
  g->ctx.stack = p;
  g->ctx.stackCap = cap;
  upvRebase(g->ctx.openUpvalues, ix, g->ctx.stack);
  return cap;
}
