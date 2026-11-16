// 异常系统实现（T023）：实例形态（07 §4）+ raise/unwind 核心（Task 3）+ defer 执行（Task 7）
#include "vm/errors.h"

#include <stdio.h>
#include <string.h>

#include "compiler/chunk.h"
#include "gc/gc.h"
#include "obj/obj_class.h"
#include "obj/obj_list.h"
#include "obj/obj_string.h"
#include "obj/shape.h"
#include "vm/call.h"

// gc.c markRoots 尾接入：惰性构建中途亦安全（逐槽判空）；curExc 为 nil 时 gcMarkValue 自行跳过
void msErrorsMarkRoots(MsVM* vm) {
  for (int i = 0; i < MS_EXC__COUNT; i++) {
    if (vm->excClasses[i] != NULL) {
      gcMarkValue(vm, msValueObj(&vm->excClasses[i]->head));
    }
  }
  gcMarkValue(vm, vm->curExc);
  for (int32_t i = 0; i < vm->frameCount; i++) {  // 各帧 defer 调度表（NULL = 无）
    if (vm->frames[i].defers != NULL) {
      gcMarkValue(vm, msValueObj(&vm->frames[i].defers->head));
    }
  }
}

// ---- 实例形态（T023，07 §4） ----

// msg 字段读取：未声明/未置归一 nil；intern 失败 false（OOM——形态链 NULL 收口，调用方翻译）
static bool excMsgValue(MsVM* vm, const MsObjInstance* inst, MsValue* out) {
  *out = msValueNil();
  MsObjString* mn = msInternBytes(vm, "msg", 3);  // 永久代：命中纯哈希无分配
  if (mn == NULL) {
    return false;
  }
  (void)msShapeFieldGet(inst, mn, out);  // 未命中保持 nil
  return true;
}

// str 形态 "TypeName: msg"：part 先落栈 root（msg 形态构建是分配窗口）；末段 concat 源字节
// 先拷后分配（obj_string.c 契约）——mf 作 C 局部即安全；msg 形态按 depth+1 计入深度预算
// （msg 链超限截断归 instanceStrForm 入口闸，此处纯传递）
MsObjString* msExcStrForm(MsVM* vm, const MsObjInstance* inst, int32_t depth) {
  MsObjString* part = msObjStringConcat(vm, inst->klass->name, ": ", 2);  // name 经 inst 可达
  if (part == NULL || !msVmPush(vm, msValueObj(&part->head))) {
    return NULL;  // OOM；或 push 置 StackOverflow 槽——错误路径不恢复 stackTop（D10 纪律）
  }
  MsValue msg;
  MsObjString* mf =
      excMsgValue(vm, inst, &msg) ? msValueStrFormDepth(vm, &msg, depth + 1) : NULL;  // msg 经 inst 可达
  MsObjString* r = mf != NULL ? msObjStringConcat(vm, part, mf->bytes, (int32_t)mf->byteLen) : NULL;
  vm->stackTop--;  // 弹 part root
  return r;
}

// repr 形态 "TypeName(msgRepr)"：root/深度纪律同 msExcStrForm（msg 走 repr 形态：string 带引号转义）
MsObjString* msExcReprForm(MsVM* vm, const MsObjInstance* inst, int32_t depth) {
  MsObjString* part = msObjStringConcat(vm, inst->klass->name, "(", 1);  // name 经 inst 可达
  if (part == NULL || !msVmPush(vm, msValueObj(&part->head))) {
    return NULL;
  }
  MsValue msg;
  MsObjString* mf =
      excMsgValue(vm, inst, &msg) ? msValueReprFormDepth(vm, &msg, depth + 1) : NULL;
  MsObjString* mid = mf != NULL ? msObjStringConcat(vm, part, mf->bytes, (int32_t)mf->byteLen) : NULL;
  vm->stackTop--;  // 弹 part root
  return mid != NULL ? msObjStringConcat(vm, mid, ")", 1) : NULL;
}

// ---- raise/unwind 核心（T023 Task 3） ----

// trace 字段存在性：intern "trace"（永久代：首挂后命中纯哈希零分配）
bool msExcHasTrace(MsVM* vm, const MsObjInstance* inst) {
  MsObjString* tn = msInternBytes(vm, "trace", 5);
  MsValue v;
  return tn != NULL && msShapeFieldGet(inst, tn, &v);
}

// trace 构建：frames 顶→底每帧 "file:line:fn"（模块帧 name=="main" → <module>）；inst/trace 全程栈 root
bool msExcAttachTrace(MsVM* vm, MsObjInstance* inst) {
  if (!msVmPush(vm, msValueObj(&inst->head))) {
    return false;  // push 槽已置
  }
  MsObjList* trace = msObjListNew(vm);
  bool ok = trace != NULL && msVmPush(vm, msValueObj(&trace->head));
  if (ok) {
    for (int32_t i = vm->frameCount - 1; i >= 0; i--) {
      const MsFrame* f = &vm->frames[i];
      const Chunk* c = f->chunk;
      int32_t line = chunkLineAt(c, f->ip > 0 ? f->ip - 1 : 0);  // ip 后退一字节 = 挂起指令偏移
      // 帧名：模块帧 name=="main" → <module>（chunk 名借用非 NUL 终止——%.*s 精长输出）
      const char* fn = c->name;
      int32_t fnLen = c->nameLen;
      if (c->nameLen == 4 && memcmp(c->name, "main", 4) == 0) {
        fn = "<module>";
        fnLen = 8;
      }
      char buf[512];  // C 局部过分配窗口：inst/trace 已栈 root
      int n = snprintf(buf, sizeof(buf), "%.*s:%d:%.*s",
                       c->fileLen > 0 ? c->fileLen : 9, c->fileLen > 0 ? c->file : "<unknown>",
                       line > 0 ? line : 0, fnLen, fn);
      if (n >= (int)sizeof(buf)) {
        n = (int)sizeof(buf) - 1;  // snprintf 返回欲写长度：截断防御（避免过读 buf）
      }
      MsObjString* s = msObjStringNew(vm, buf, n);
      if (s == NULL || !msObjListPush(vm, trace, msValueObj(&s->head))) {  // push 非 GC 点（obj_list.c）
        ok = false;
        break;
      }
    }
  }
  if (ok) {
    MsObjString* tn = msInternBytes(vm, "trace", 5);
    MsValue tv = trace != NULL ? msValueObj(&trace->head) : msValueNil();
    ok = tn != NULL && msShapeFieldSet(vm, inst, tn, &tv);  // trace 仍在栈 root：fieldSet 是分配窗口
  }
  if (trace != NULL) {
    vm->stackTop--;  // 弹 trace root（fieldSet 窗口之后——仅当当初压栈成功）
  }
  vm->stackTop--;  // 弹 inst root
  return ok;
}

// raise：置 curExc（GC root 接管）+ 首抛挂 trace + errMsg 兼容同步（str 形态）+ hasError。
// 重入安全：覆盖 curExc/errMsg 为最新值（defer 替换语义，Task 7）；不在此清 hasError
void msVmRaise(MsVM* vm, const MsValue* excValue) {
  vm->curExc = *excValue;
  if (msIsInstance(excValue)) {
    MsObjInstance* inst = (MsObjInstance*)excValue->as.obj;
    if (!msExcHasTrace(vm, inst)) {
      (void)msExcAttachTrace(vm, inst);  // 失败容忍：trace 缺席不影响 unwind
    }
  }
  MsObjString* s = msValueStrForm(vm, excValue);  // 兼容面：errMsg 同步 str 形态文本（fixtures .err 针）
  if (s != NULL) {
    snprintf(vm->errMsg, sizeof(vm->errMsg), "%.*s", (int)s->byteLen, s->bytes);
  }
  vm->hasError = true;
}

// 错误槽收口：errMsg 按 "TypeName: msg" 前缀解析分类 → 实例化（msg 注入同构造特化）→ msVmRaise。
// 幂等防御：hasError 已置（既有异常/直写槽）时仅同步行号不重复实例化——既有 curExc/errMsg 不被覆盖
void msVmRaiseFromSlot(MsVM* vm, int32_t errLine) {
  vm->errLine = errLine;  // 站点行号先行（幂等/OOM 兜底路径同样同步——旧 RUNTIME_ERROR 宏行为保持）
  if (vm->hasError) {
    return;
  }
  if (!msExceptionsEnsure(vm)) {
    vm->hasError = true;  // OOM 兜底（failOom 已置 errMsg）：旧路径直报
    return;
  }
  const char* colon = strchr(vm->errMsg, ':');
  MsExcKind kind = MS_EXC_ERROR;
  bool matched = false;  // 仅首段确为内置类名才剥前缀（防 "Error: Custom: x" 双重前缀）
  if (colon != NULL) {
    MsObjClass* k = msExcClassByName(vm, vm->errMsg, (int32_t)(colon - vm->errMsg));
    for (int i = 0; i < MS_EXC__COUNT; i++) {  // 名 → kind（excClasses 即名字表，树内小查）
      if (k == vm->excClasses[i]) {
        kind = (MsExcKind)i;
        matched = true;
        break;
      }
    }
  }
  MsObjInstance* inst = msObjInstanceNew(vm, vm->excClasses[kind]);  // klass 常驻 root
  if (inst == NULL) {
    vm->hasError = true;  // OOM：errMsg 保底旧路径
    return;
  }
  if (!msVmPush(vm, msValueObj(&inst->head))) {
    vm->hasError = true;  // push 槽已置
    return;
  }
  bool ok = false;
  MsObjString* mn = msInternBytes(vm, "msg", 3);
  if (mn != NULL) {
    const char* msgText = matched && colon[1] == ' ' ? colon + 2 : vm->errMsg;
    MsObjString* m = msObjStringNew(vm, msgText, (int32_t)strlen(msgText));
    if (m != NULL && msVmPush(vm, msValueObj(&m->head))) {
      // m 落栈 root：fieldSet 形状迁移是分配窗口（C 局部引用过窗即失根）
      MsValue mv = msValueObj(&m->head);
      ok = msShapeFieldSet(vm, inst, mn, &mv);
      vm->stackTop--;  // 弹 m root
    }
  }
  vm->stackTop--;  // 弹 inst root
  if (!ok) {
    vm->hasError = true;  // OOM：errMsg 保底旧路径
    return;
  }
  MsValue v = msValueObj(&inst->head);
  msVmRaise(vm, &v);
}

// 兜底物化（Task 4）：直接置槽来源（msVmPush 溢出、obj_* 残留直写等未 raise 路径）在 unwind
// 续行前构造真实异常——防 catch/finally 绑定 nil。幂等护栏放行条件：hasError 置位但 curExc 为 nil。
// 极端 OOM 下 raiseFromSlot 内部失败（hasError 复置、errMsg 更新）→ curExc 仍 nil 续走：可接受
//（resume 绑 nil 仅于堆彻底耗尽场景，errMsg 兜底直报语义不变）
static void materializeExcIfNeeded(MsVM* vm) {
  if (vm->hasError && msIsNil(&vm->curExc)) {
    vm->hasError = false;  // 临时清 hasError 借道 raiseFromSlot 分类/实例化（其护栏以 hasError 为准）
    msVmRaiseFromSlot(vm, vm->errLine);
  }
}

// unwind 主循环：自顶帧向 entry 搜索 try 记录（catch 匹配不弹记录、置 inCatch 相位——防自捕获循环；
// 记录弹出纪律：编译码 POP_TRY（try/catch 体尾）+ VM 于 inCatch 再抛与 finally 直入路径弹）。
// 本帧无可用记录：defers（Task 7 实装；失败替换 curExc 续搜）→ 闭合 upvalue → 弹帧；弹穿 entry = uncaught。
// 每轮顶先物化 nil-curExc（直写槽来源）——物化结果跨轮存活（curExc 非 nil 后不再触发）
void msVmUnwind(MsVM* vm, int32_t entry, bool* resumed, int32_t* outIp, int32_t* outStackTop) {
  *resumed = false;
  while (vm->frameCount >= entry) {
    materializeExcIfNeeded(vm);
    MsFrame* frame = &vm->frames[vm->frameCount - 1];
    while (vm->tryCount > 0 && vm->tryStack[vm->tryCount - 1].frameBase == frame->base) {
      MsTryRecord* rec = &vm->tryStack[vm->tryCount - 1];
      if (!rec->inCatch && rec->catchEntry != 0) {
        rec->inCatch = true;  // catch 相位：体内再抛不再自捕获（走下方 inCatch 分支）
        vm->stackTop = rec->savedStackTop;
        msVmPush(vm, vm->curExc);  // catch 入参：异常值预压（savedStackTop 基线之上）
        *outIp = rec->catchEntry;
        *outStackTop = vm->stackTop;
        *resumed = true;
        // 异常已交付栈面（catch 参数/excTemp 局部承接重抛）：curExc 清 nil 恢复"非 nil = 进行中"
        // 不变量——否则此前已捕获遗留的 curExc 会令后续直写槽错误（iterErr 等）物化被跳过、
        // 陈旧异常被再度分发（materializeExcIfNeeded 仅以 nil 判物化需求）
        vm->curExc = msValueNil();
        vm->hasError = false;
        return;
      }
      if (rec->inCatch || rec->catchEntry == 0) {
        if (rec->finallyEntry != 0) {  // 直入 finally（catchless 或 catch 相位再抛）
          vm->tryCount--;
          vm->stackTop = rec->savedStackTop;
          msVmPush(vm, vm->curExc);  // fin 体重抛源（unwind 态）
          vm->stack[frame->base + rec->stateSlot] = msValueInt(1);  // 状态槽 1 = unwind 态
          *outIp = rec->finallyEntry;
          *outStackTop = vm->stackTop;
          *resumed = true;
          vm->curExc = msValueNil();  // 同 catch 交付：重抛源在栈，curExc 复位不变量
          vm->hasError = false;
          return;
        }
        vm->tryCount--;  // catch 相位再抛且无 finally：弹出继续外搜
        continue;
      }
      break;  // 防御（catchEntry/finallyEntry 至少其一非 0——PUSH_TRY 保证）
    }
    // 本帧无可用记录：defers（LIFO 尽力，失败值替换）→ 闭合 upvalue → 弹帧
    MsValue lastErr = msValueNil();
    if (frame->defers != NULL && frame->defers->count > 0) {
      if (!msRunFrameDefers(vm, vm->frameCount - 1, &lastErr)) {
        vm->curExc = lastErr;  // defer 异常替换进行中的退出
        if (msIsNil(&lastErr)) {
          msVmRaiseFromSlot(vm, vm->errLine);  // OOM 兜底复建（curExc 仍 nil）
        } else {
          MsObjString* s = msValueStrForm(vm, &lastErr);
          if (s != NULL) {
            snprintf(vm->errMsg, sizeof(vm->errMsg), "%.*s", (int)s->byteLen, s->bytes);
          }
        }
        continue;  // 替换异常继续外搜（含本帧更外记录——同帧记录已在上循环耗尽）
      }
    }
    msVmCloseUpvalues(vm, &vm->stack[frame->base]);
    vm->frameCount--;
    if (vm->frameCount < entry) {
      break;
    }
  }
  *resumed = false;  // uncaught：hasError 保持，curExc 交上层（tools/ms.c 后续任务用）
}

// 帧出口 defer 执行（Task 7）：LIFO 逐记录调用（记录 = [callee, a1..argc, argc]，末位定界）。
// 尽力语义：任一 defer 失败不阻其余（07 §4）——调用前清 hasError 借道，失败值记 outLastErr；
// 返回 false = 存在失败，outLastErr = 最后失败值（OOM 兜底 nil 由调用方 raiseFromSlot 收口）。
// hasError 终了还原入口态：unwind 语境（true）续搜/未捕获出口语义不变；错误槽接管归调用方
//（OP_RETURN raise 路径重置；msVmUnwind 置 curExc 续搜——否则未捕获 defer 异常被静默吞没）。
bool msRunFrameDefers(MsVM* vm, int32_t frameIdx, MsValue* outLastErr) {
  MsObjList* ds = vm->frames[frameIdx].defers;  // 表经帧 root 标记（msErrorsMarkRoots）
  const bool entryErr = vm->hasError;
  *outLastErr = msValueNil();
  bool allOk = true;
  while (ds->count > 0) {
    int32_t argc = (int32_t)ds->items[ds->count - 1].as.i;  // 末位 argc
    int32_t start = ds->count - 2 - argc;                   // 本记录 callee 位
    vm->hasError = false;  // 清槽供调用（callee/argv 调用首压即栈 root，call.c 契约）
    MsValue r;
    if (!msVmCallValue(vm, &ds->items[start], &ds->items[start + 1], argc, &r)) {
      allOk = false;
      *outLastErr = vm->curExc;  // 最后失败值（raise 路径已置；OOM 兜底 nil 由调用方处理）
    }
    ds->count = start;  // 弹本记录（LIFO；count 前移槽复用安全）
  }
  vm->hasError = entryErr;
  return allOk;
}
