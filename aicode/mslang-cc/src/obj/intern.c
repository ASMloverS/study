// intern 表（T013，22 §4）：开放寻址线性探测；命中复用既有指针，miss 建 PERMANENT 对象入表
#include "obj/obj_string.h"

#include <stdlib.h>
#include <string.h>

#include "common/common.h"
#include "gc/gc.h"
#include "gc/gc_old.h"

#define INTERN_INIT_CAP 256  // 初始容量（2^n；负载 > 75% 倍容再哈希）

void msInternInit(MsInternTable* t) {
  t->slots = NULL;  // 惰性建表：首 intern 时 calloc（未用 VM 零开销）
  t->cap = 0;
  t->count = 0;
}

void msInternFree(MsInternTable* t) {
  free(t->slots);  // 仅槽位数组；对象归堆 gcHeapFree 统一释放
  msInternInit(t);
}

// 探测落点：空槽或与 (hash, len, bytes) 全等的首个槽（线性步进 1）
static size_t internProbe(const MsInternTable* t, ms_u32 hash, const char* bytes, int32_t len) {
  MS_ASSERT(t->slots != NULL);
  size_t mask = t->cap - 1;
  size_t idx = hash & mask;
  while (t->slots[idx] != NULL) {
    MsObjString* s = t->slots[idx];
    if (s->hash == hash && s->byteLen == (ms_u32)len &&
        memcmp(s->bytes, bytes, (size_t)len) == 0) {
      break;
    }
    idx = (idx + 1) & mask;
  }
  return idx;
}

static void internInsert(MsInternTable* t, MsObjString* s) {
  size_t idx = internProbe(t, s->hash, s->bytes, (int32_t)s->byteLen);
  MS_ASSERT(t->slots[idx] == NULL);  // 调用方保证 miss 后插入；命中即去重已破
  t->slots[idx] = s;
  t->count++;
}

// 倍容再哈希：分配新槽位数组后重新探入全部既有对象（对象本体不动）
static void internGrow(MsInternTable* t) {
  MsObjString** oldSlots = t->slots;
  size_t oldCap = t->cap;
  t->cap = oldCap * 2;
  t->slots = calloc(t->cap, sizeof(*t->slots));
  MS_ASSERT(t->slots != NULL);
  t->count = 0;
  for (size_t i = 0; i < oldCap; i++) {
    if (oldSlots[i] != NULL) {
      internInsert(t, oldSlots[i]);
    }
  }
  free(oldSlots);
}

MsObjString* msInternBytes(MsVM* vm, const char* bytes, int32_t len) {
  if (len < 0) {
    return NULL;  // 与 msObjStringNew 同口径（防 size_t 回绕）
  }
  MsInternTable* t = vm->intern;
  if (t->slots != NULL) {  // 快路径预查（零分配）：命中免建临时对象
    // msFnv1a32 与 newString 内联 FNV-1a-32 同步（obj_string.c 头注）
    ms_u32 hash = msFnv1a32(bytes, (ms_u64)len);
    MsObjString* hit = t->slots[internProbe(t, hash, bytes, len)];
    if (hit != NULL) {
      return hit;
    }
  }
  // 消费式：New 的 memcpy 源为调用方缓冲（非 GC 管理，guard 收集无窗口）；新串直落永久块
  // （T026 intern 路由：表 ⊆ perm ⇒ ConstEntry.strObj/IC GLOBAL 键永不变址）
  MsObjString* s = msObjStringNewPerm(vm, bytes, len);
  return s == NULL ? NULL : msInternObj(vm, s);
}

// 消费式 intern（C1）：probe 命中既有等值串则返回之（s 未入表，无引用待回收）；
// miss 则入表——s 若非永久块对象（LOAD_CONST 的 young 串）先落永久副本再插表
// （T026：intern 表 ⊆ perm 不变式 ⇒ ConstEntry.strObj 裸指针永不变址）。
// GC 窗口：永久副本分配经 guard 可触发收集——源字节先拷 malloc 缓冲（s 可为调用方未扎根的
// young 串，收集后其内嵌 bytes 不可再读）；grow 仅 calloc 槽位数组再哈希（只搬指针）。
// 失败（OOM 槽已置 / 缓冲分配失败）返回 NULL
MsObjString* msInternObj(MsVM* vm, MsObjString* s) {
  MsInternTable* t = vm->intern;
  if (t->slots == NULL) {
    t->slots = calloc(INTERN_INIT_CAP, sizeof(*t->slots));
    MS_ASSERT(t->slots != NULL);
    t->cap = INTERN_INIT_CAP;
  }
  // s->hash 创建即定（newString）：与入表对象同源，无需重算
  size_t idx = internProbe(t, s->hash, s->bytes, (int32_t)s->byteLen);
  if (t->slots[idx] != NULL) {
    return t->slots[idx];  // 命中：s 弃用
  }
  if (!gcObjInBlocks(vm->heap->permBlocks, &s->head)) {
    size_t n = s->byteLen;
    char* buf = malloc(n + 1);  // +1：空串免 malloc(0) 返回 NULL 的歧义
    if (buf == NULL) {
      return NULL;
    }
    memcpy(buf, s->bytes, n);
    MsObjString* perm = msObjStringNewPerm(vm, buf, (int32_t)n);  // 永久副本（原 s 弃用交 GC）
    free(buf);
    if (perm == NULL) {
      return NULL;
    }
    s = perm;
  }
  t->slots[idx] = s;  // idx 即 probe 落点：两查之间仅 guard 收集（表槽全 perm 不动，落点必然仍空）
  t->count++;
  if (t->count * 4 > t->cap * 3) {  // 负载 > 75%
    internGrow(t);
  }
  return s;
}

// T026：intern 表 root 标记（gc.c markRoots 尾接入）——表 ⊆ perm（msInternObj 永久副本
// 路由）后为防御性双保险：perm 不动 ⇒ 标记为幂等 no-op，若未来路由漂移仍保有正确性
void msInternMarkRoots(MsVM* vm) {
  MsInternTable* t = vm->intern;
  for (size_t i = 0; i < t->cap; i++) {  // 表未建（slots=NULL 且 cap=0）零循环
    gcMarkObjField(vm, &t->slots[i]);  // NULL 槽直跳（开放寻址空洞）
  }
}
