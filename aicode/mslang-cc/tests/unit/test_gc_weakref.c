// T027 WeakRef 单测（docs/tasks/T027-concurrent-mark.md §5.1；22 §8、23 §7）
#include "run_src_drive.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gc/gc.h"
#include "gc/gc_mark.h"
#include "gc/gc_old.h"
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

TEST(weakrefConcurrentMajor) {  // 真线程下的弱表清理：MARKING 期建的弱引用在 STW#2 清理；浮动垃圾留到下一周期；
  MsVM vm;                      // get() 的返回值落栈即保活目标（复活）；SWEEPING 期建弱引用无悬垂
  msVmInit(&vm);
  GcHeap* h = vm.heap;
  gcConcurrentEnsure(&vm);
  gcSetGcThreadHold(&vm, true);  // STW#1 起只有 mutator 推进（确定性）；放行后 GC 线程并发标记
  MsObjList* live = msObjListNew(&vm);  // 栈 [0]：old，强引用保持
  MsObjList* dead = msObjListNew(&vm);  // 栈 [1]：old，稍后断强引用
  MsObjList* res = msObjListNew(&vm);   // 栈 [2]：old，断强引用后经 get() 复活
  EXPECT(ctx, live != NULL && dead != NULL && res != NULL);
  msVmPush(&vm, msValueObj(&live->head));
  msVmPush(&vm, msValueObj(&dead->head));
  msVmPush(&vm, msValueObj(&res->head));
  gcMinor(&vm);
  gcMinor(&vm);  // 三者晋升 old：major 的判定对象（young 目标被 weakClear 显式排除，测不到强引用语义）
  live = (MsObjList*)vm.stack[0].as.obj;
  dead = (MsObjList*)vm.stack[1].as.obj;
  res = (MsObjList*)vm.stack[2].as.obj;
  EXPECT(ctx, !gcIsYoung(h, &live->head) && !gcIsYoung(h, &dead->head) && !gcIsYoung(h, &res->head));
  vm.stack[1] = msValueNil();
  vm.stack[2] = msValueNil();
  // 断强引用须先于 STW#1：STW#1 已置色的对象本周期即浮动垃圾，造不出"STW#2 时的白色 old target"。此后到 msObjWeakNew 之间
  //  dead/res 仅由 C 局部持有——该窗口无回收点（STW#1 不清扫；STW#2 先清弱表后清扫），故安全
  gcMajorStart(&vm);
  MsObjWeak* wLive = msObjWeakNew(&vm, &live->head);  // MARKING 期诞生：黑
  MsObjWeak* wDead = msObjWeakNew(&vm, &dead->head);
  MsObjWeak* wRes = msObjWeakNew(&vm, &res->head);
  EXPECT(ctx, wLive != NULL && wDead != NULL && wRes != NULL);
  EXPECT(ctx, (wLive->head.flags & MS_OBJ_MARK) != 0);
  msVmPush(&vm, msValueObj(&wLive->head));  // 弱引用节点入栈为 root：下一周期 weakClear 仍会处理它们
  msVmPush(&vm, msValueObj(&wDead->head));  // 栈 [4]
  msVmPush(&vm, msValueObj(&wRes->head));   // 栈 [5]
  msVmPush(&vm, msObjWeakGet(wRes));  // 经 get() 复活：栈 [6] 是此刻唯一的强引用（STW#2 栈重扫置色，不清）
  MsObjList* flt = msObjListNew(&vm);  // 浮动候选：MARKING 期晋升 → 黑 → 建弱引用 → 断强引用
  msVmPush(&vm, msValueObj(&flt->head));  // 栈 [7]
  gcMinor(&vm);
  gcMinor(&vm);
  flt = (MsObjList*)vm.stack[7].as.obj;
  EXPECT(ctx, !gcIsYoung(h, &flt->head) && (flt->head.flags & MS_OBJ_MARK) != 0);  // 晋升副本诞生即黑
  MsObjWeak* wFlt = msObjWeakNew(&vm, &flt->head);
  msVmPush(&vm, msValueObj(&wFlt->head));  // 栈 [8]
  vm.stack[7] = msValueNil();
  MsObjList* yLive = msObjListNew(&vm);  // 存活的 young 目标：minor 跟随新址；major 不触碰
  msVmPush(&vm, msValueObj(&yLive->head));  // 栈 [9]
  MsObjWeak* wYoung = msObjWeakNew(&vm, &yLive->head);
  msVmPush(&vm, msValueObj(&wYoung->head));  // 栈 [10]
  gcMinor(&vm);  // yLive 复制（age1 仍 young）
  EXPECT(ctx, wYoung->target == vm.stack[9].as.obj && wYoung->target != &yLive->head);
  gcSetGcThreadHold(&vm, false);  // 放行：GC 线程并发标记
  for (int i = 0; i < 200; i++) { (void)gcOldAlloc(&vm, 80); }  // 分配风暴制造并发标记窗口
  gcMajorFinishMark(&vm);  // 同步 STW#2 → weakClear
  EXPECT(ctx, wLive->target == &live->head);                                   // 强引用保持：不清
  EXPECT(ctx, wDead->target == NULL);                                          // 白 target：清
  EXPECT(ctx, wRes->target != NULL && wRes->target == vm.stack[6].as.obj);     // 复活：栈重扫置色，不清
  EXPECT(ctx, wFlt->target != NULL);                                           // 浮动垃圾：诞生即黑，本周期不清
  EXPECT(ctx, wYoung->target == vm.stack[9].as.obj);                           // young 目标：major 不触碰
  MsObjWeak* wSweep = msObjWeakNew(&vm, &live->head);  // SWEEPING 期建弱引用（分配窗口）
  gcMajorFinish(&vm);
  EXPECT(ctx, msObjWeakGet(wSweep).as.obj == &live->head);
  EXPECT(ctx, gcSlotRefValid(&vm, &vm.stack[6]) && !(vm.stack[6].as.obj->flags & MS_OBJ_FREE));  // 复活对象未被回收
  gcSetGcThreadHold(&vm, true);
  gcMajorStart(&vm);
  gcMajorFinishMark(&vm);  // 下一周期：浮动垃圾此刻才被判定不可达
  EXPECT(ctx, wFlt->target == NULL);
  EXPECT(ctx, wRes->target != NULL && wDead->target == NULL);  // 复活者仍活；已清者不复活
  gcMajorFinish(&vm);
  gcSetGcThreadHold(&vm, false);
  msVmFree(&vm);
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
      weakrefConcurrentMajor,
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
