// T027 WeakRef 单测（docs/tasks/T027-concurrent-mark.md §5.1；22 §8、23 §7）
#include "run_src_drive.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gc/gc.h"
#include "gc/gc_mark.h"
#include "gc/gc_young.h"
#include "gc/weakref.h"
#include "obj/obj_list.h"
#include "test_harness.h"

TEST(weakrefAliveWhileReferenced) {  // 存活期：get() 返回原对象（跨强制 full 仍非 nil）
  MsVM vm;
  msVmInit(&vm);
  gcSetGcThreadEnabled(vm.heap, false);
  MsObjList* target = msObjListNew(&vm);
  EXPECT(ctx, target != NULL);
  msVmPush(&vm, msValueObj(&target->head));  // 栈 [0]：强引用（root）
  target = (MsObjList*)vm.stack[0].as.obj;
  MsObjWeak* w = msObjWeakNew(&vm, &target->head);
  EXPECT(ctx, w != NULL);
  msVmPush(&vm, msValueObj(&w->head));  // 栈 [1]：weakref
  gcCollectAll(&vm);
  MsValue got = msObjWeakGet(w);
  EXPECT(ctx, got.as.obj == vm.stack[0].as.obj);  // 同一对象（跨 full GC）
  msVmFree(&vm);
}

TEST(weakrefClearedAfterMajor) {  // 强引用断除 + 强制 full：target 被回收，get() 为 nil（弱表不阻碍回收）
  MsVM vm;
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  gcSetGcThreadEnabled(h, false);
  MsObjList* target = msObjListNew(&vm);
  EXPECT(ctx, target != NULL);
  msVmPush(&vm, msValueObj(&target->head));
  gcMinor(&vm);
  gcMinor(&vm);  // 晋升 old（major 的回收对象）
  target = (MsObjList*)vm.stack[0].as.obj;
  EXPECT(ctx, !gcIsYoung(h, &target->head));
  MsObjWeak* w = msObjWeakNew(&vm, &target->head);
  EXPECT(ctx, w != NULL);
  msVmPush(&vm, msValueObj(&w->head));  // 栈：[target, weakref]
  vm.stack[0] = msValueNil();           // 断除强引用：target 仅被 weakref 弱引用
  gcCollectAll(&vm);
  MsValue got = msObjWeakGet(w);
  EXPECT(ctx, msIsNil(&got));                  // STW#2 清理：白 target → NULL
  EXPECT_EQ(ctx, 0, (long long)h->oldCount);   // 回收实证
  msVmFree(&vm);
}

TEST(weakrefYoungTargetFollowsMinor) {  // young target：minor 复制后跟随新址；target 死亡则置空（不待 major）
  MsVM vm;
  msVmInit(&vm);
  MsObjList* target = msObjListNew(&vm);
  EXPECT(ctx, target != NULL);
  MsObj* oldAddr = &target->head;
  MsObjWeak* w = msObjWeakNew(&vm, oldAddr);
  EXPECT(ctx, w != NULL);
  msVmPush(&vm, msValueObj(oldAddr));    // 栈 [0]：强引用
  msVmPush(&vm, msValueObj(&w->head));   // 栈 [1]：weakref
  gcMinor(&vm);                          // target 存活复制（age1 仍 young）
  MsObj* moved = vm.stack[0].as.obj;
  EXPECT(ctx, moved != oldAddr);
  EXPECT(ctx, w->target == moved && msObjWeakGet(w).as.obj == moved);
  vm.stack[0] = msValueNil();            // 断强引用
  gcMinor(&vm);                          // target 死亡
  MsValue dead = msObjWeakGet(w);
  EXPECT(ctx, w->target == NULL && msIsNil(&dead));
  msVmFree(&vm);
}

// MS_FORCE_GC=1 下执行脚本（逐 VM 生效：msVmInit 读取；跑后还原环境）
static RunResult runSrcForceGc(const char* src) {
#if defined(_MSC_VER)
  _putenv("MS_FORCE_GC=1");
#else
  setenv("MS_FORCE_GC", "1", 1);
#endif
  RunResult r = runSrc(src);
#if defined(_MSC_VER)
  _putenv("MS_FORCE_GC=");
#else
  unsetenv("MS_FORCE_GC");
#endif
  return r;
}

TEST(weakrefScript) {  // 任务书 §5.2：存活期 is 原对象；断强引用 + 强制 full 后 get() 为 nil
  RunResult r = runSrcForceGc("var o = {\"k\": 1}\n"
                              "var w = WeakRef(o)\n"
                              "print(w.get() is o)\n"
                              "o = nil\n"
                              "for _ in range(1) { o = nil }\n"  // 回边安全点：MS_FORCE_GC 强制 full
                              "print(w.get())\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "true\nnil\n", r.out);
  free(r.out);
}

TEST(weakrefArgErrors) {  // WeakRef(非对象) → TypeError；type(w) 为 "weakref"；不可 hash
  RunResult r = runSrc("var w = WeakRef(1)\n");
  EXPECT(ctx, r.compileOk && r.hasError);
  EXPECT(ctx, strstr(r.err, "TypeError") != NULL);
  free(r.out);
  r = runSrc("print(type(WeakRef([])))\n");
  EXPECT(ctx, r.compileOk && !r.hasError);
  EXPECT_STREQ(ctx, "weakref\n", r.out);
  free(r.out);
  r = runSrc("print(hash(WeakRef([])))\n");
  EXPECT(ctx, r.compileOk && r.hasError);
  EXPECT(ctx, strstr(r.err, "unhashable type: 'weakref'") != NULL);
  free(r.out);
}

int main(int argc, char** argv) {
  TestCtx ctx = {0};
  int only = argc > 1 ? atoi(argv[1]) : -1;
  typedef void (*TestFn)(TestCtx*);
  const TestFn tests[] = {
      weakrefAliveWhileReferenced,
      weakrefClearedAfterMajor,
      weakrefYoungTargetFollowsMinor,
      weakrefScript,
      weakrefArgErrors,
  };
  int total = (int)(sizeof(tests) / sizeof(tests[0]));
  for (int i = 0; i < total; i++) {
    if (only < 0 || only == i) {
      tests[i](&ctx);
    }
  }
  if (ctx.failures == 0) {
    printf("all tests passed\n");
  }
  return ctx.failures == 0 ? 0 : 1;
}
