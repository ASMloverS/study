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

// gc.c markRoots 尾接入：惰性构建中途亦安全（逐槽判空）；curExc 为 nil 时 gcMarkSlot 自行跳过
void msErrorsMarkRoots(MsVM* vm) {
  for (int i = 0; i < MS_EXC__COUNT; i++) {
    gcMarkObjField(vm, &vm->excClasses[i]);
  }
  gcMarkSlot(vm, &vm->curExc);
  for (int32_t i = 0; i < vm->frameCount; i++) {  // 各帧 defer 调度表（NULL = 无）
    gcMarkObjField(vm, &vm->frames[i].closure);  // T026 槽修正——栈 root 之外的同族裸指针字段
    gcMarkObjField(vm, &vm->frames[i].defers);
  }
}

// ---- 实例形态（T023，07 §4） ----

// msg 字段读取：未声明/未置归一 nil；intern 失败 false（OOM——形态链 NULL 收口，调用方翻译）
// T026 移动修正：inst 自栈 root——嵌套运行窗口（安全线由回边回收；分配点自身恒不回收）
// 窗口后经槽重取
static bool excMsgValue(MsVM* vm, const MsObjInstance* inst, MsValue* out) {
  *out = msValueNil();
  if (!msVmPush(vm, msValueObj((MsObj*)&inst->head))) {
    return false;  // StackOverflow 槽已置（错误路径不恢复 stackTop，D10 纪律）
  }
  MsObjString* mn = msInternBytes(vm, "msg", 3);  // 永久代：命中纯哈希无分配
  bool has = mn != NULL;
  if (has) {
    (void)msShapeFieldGet((const MsObjInstance*)vm->stack[vm->stackTop - 1].as.obj, mn, out);
  }
  vm->stackTop--;
  return has;
}

// 形态公共前缀（str/repr 同构）：inst 落栈 root；类名段 part 落栈 root；msg 字段值落栈 root 后
// 交形态递归——三者在构建窗口内均可移动（T026 移动修正）。成功时栈保持 [inst, part]（调用方收口），
// *outMsgForm = msg 形态（NULL = 无 msg 侧或 OOM，调用方按 instOk 终止）
static bool excFormPrefix(MsVM* vm, const MsObjInstance* inst, const char* sep, int32_t sepLen, int32_t depth,
                          bool strSide, MsObjString** outMsgForm) {
  *outMsgForm = NULL;
  if (!msVmPush(vm, msValueObj((MsObj*)&inst->head))) {
    return false;  // StackOverflow 槽已置
  }
  MsObjString* part = msObjStringConcat(vm, inst->klass->name, sep, sepLen);  // name 为 intern 串（perm）
  if (part == NULL || !msVmPush(vm, msValueObj(&part->head))) {
    vm->stackTop--;  // 弹 inst root
    return false;
  }
  MsValue msg;
  if (!excMsgValue(vm, (const MsObjInstance*)vm->stack[vm->stackTop - 2].as.obj, &msg)) {
    vm->stackTop -= 2;
    return false;
  }
  if (msVmPush(vm, msg)) {  // msg 落栈 root：形态递归是分配窗口
    *outMsgForm = strSide ? msValueStrFormDepth(vm, &vm->stack[vm->stackTop - 1], depth + 1)
                          : msValueReprFormDepth(vm, &vm->stack[vm->stackTop - 1], depth + 1);
    vm->stackTop--;
  }
  return true;
}

// str 形态 "TypeName: msg"；msg 形态按 depth+1 计入深度预算（msg 链超限截断归 instanceStrForm 入口闸）
MsObjString* msExcStrForm(MsVM* vm, const MsObjInstance* inst, int32_t depth) {
  MsObjString* mf = NULL;
  if (!excFormPrefix(vm, inst, ": ", 2, depth, true, &mf)) {
    return NULL;  // OOM / 槽已置
  }
  MsObjString* r = NULL;
  if (mf != NULL) {
    // concat 源字节先拷缓冲后分配（obj_string.c 契约）——part 经 root 槽重取作源；mf 刚返回未历窗口
    r = msObjStringConcat(vm, (MsObjString*)vm->stack[vm->stackTop - 1].as.obj, mf->bytes, (int32_t)mf->byteLen);
  }
  vm->stackTop -= 2;
  return r;
}

// repr 形态 "TypeName(msgRepr)"：root/深度纪律同 msExcStrForm（msg 走 repr 形态：string 带引号转义）
MsObjString* msExcReprForm(MsVM* vm, const MsObjInstance* inst, int32_t depth) {
  MsObjString* mf = NULL;
  if (!excFormPrefix(vm, inst, "(", 1, depth, false, &mf)) {
    return NULL;
  }
  MsObjString* mid = NULL;
  if (mf != NULL) {
    mid = msObjStringConcat(vm, (MsObjString*)vm->stack[vm->stackTop - 1].as.obj, mf->bytes, (int32_t)mf->byteLen);
  }
  vm->stackTop -= 2;
  return mid != NULL ? msObjStringConcat(vm, mid, ")", 1) : NULL;
}

// ---- raise/unwind 核心（T023 Task 3） ----

// trace 字段存在性（T026：inst 自栈 root——嵌套运行窗口安全线由回边回收；分配点恒不回收）
bool msExcHasTrace(MsVM* vm, const MsObjInstance* inst) {
  if (!msVmPush(vm, msValueObj((MsObj*)&inst->head))) {
    return false;  // push 槽已置；视同无 trace（attach 容忍失败）
  }
  MsObjString* tn = msInternBytes(vm, "trace", 5);  // 永久代：首挂后命中纯哈希零分配
  MsValue v;
  bool has = tn != NULL && msShapeFieldGet((const MsObjInstance*)vm->stack[vm->stackTop - 1].as.obj, tn, &v);
  vm->stackTop--;
  return has;
}

// trace 构建：frames 顶→底每帧 "file:line:fn"（模块帧 name=="main" → <module>）；T028：仅记最内 MS_EXC_TRACE_MAX_FRAMES
// 帧， 其余帧折为末尾单条省略条目； T026 移动修正：inst/trace 经各自 root 槽下标取用（串分配是 GC 窗口，二者均可移动）
bool msExcAttachTrace(MsVM* vm, MsObjInstance* inst) {
  if (!msVmPush(vm, msValueObj(&inst->head))) {
    return false;  // push 槽已置
  }
  const int32_t instSlot = vm->stackTop - 1;
  MsObjList* trace = msObjListNew(vm);
  bool ok = trace != NULL && msVmPush(vm, msValueObj(&trace->head));
  if (ok) {
    const int32_t traceSlot = vm->stackTop - 1;
    // T028：仅记最内 MS_EXC_TRACE_MAX_FRAMES 帧（逐帧建串成本随帧数线性），其余帧折为末尾一条省略条目——保序（最内在前）
    const int32_t innermost = vm->frameCount - 1;
    const int32_t omitted = innermost + 1 > MS_EXC_TRACE_MAX_FRAMES ? innermost + 1 - MS_EXC_TRACE_MAX_FRAMES : 0;
    for (int32_t i = innermost; i >= omitted; i--) {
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
      MsObjString* s = msObjStringNew(vm, buf, n);  // GC 窗口
      if (s == NULL || !msObjListPush(vm, (MsObjList*)vm->stack[traceSlot].as.obj, msValueObj(&s->head))) {
        ok = false;  // push 非 GC 点（obj_list.c）：s 刚建未历窗口
        break;
      }
    }
    if (ok && omitted > 0) {
      char buf[64];  // C 局部过分配窗口：inst/trace 已栈 root
      int n = snprintf(buf, sizeof(buf), "\xE2\x80\xA6 (+%d frames)", omitted);            // U+2026 HORIZONTAL ELLIPSIS
      MsObjString* s = n > 0 && n < (int)sizeof(buf) ? msObjStringNew(vm, buf, n) : NULL;  // GC 窗口
      if (s == NULL || !msObjListPush(vm, (MsObjList*)vm->stack[traceSlot].as.obj, msValueObj(&s->head))) {
        ok = false;
      }
    }
    if (ok) {
      MsObjString* tn = msInternBytes(vm, "trace", 5);
      MsValue tv = vm->stack[traceSlot];  // trace 仍在栈 root：fieldSet 是分配窗口
      ok = tn != NULL && msShapeFieldSet(vm, (MsObjInstance*)vm->stack[instSlot].as.obj, tn, &tv);
    }
  }
  vm->stackTop = instSlot;  // 弹 trace/inst root（trace 压入与否皆收口）
  return ok;
}

// raise：置 curExc（GC root 接管）+ 首抛挂 trace + errMsg 兼容同步（str 形态）+ hasError。
// 重入安全：覆盖 curExc/errMsg 为最新值（defer 替换语义，Task 7）；不在此清 hasError。
// T026：curExc 槽即异常值的 root 居所——后续取用一律读该槽（excValue 可为调用方 C 局部，跨窗即旧址）
void msVmRaise(MsVM* vm, const MsValue* excValue) {
  vm->curExc = *excValue;
  if (msIsInstance(&vm->curExc)) {
    if (!msExcHasTrace(vm, (const MsObjInstance*)vm->curExc.as.obj)) {
      (void)msExcAttachTrace(vm, (MsObjInstance*)vm->curExc.as.obj);  // 失败容忍：trace 缺席不影响 unwind
    }
  }
  MsObjString* s = msValueStrForm(vm, &vm->curExc);  // 兼容面：errMsg 同步 str 形态文本（fixtures .err 针）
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
  const int32_t instSlot = vm->stackTop - 1;  // 实例 root 槽下标（跨扩容稳定）
  bool ok = false;
  MsObjString* mn = msInternBytes(vm, "msg", 3);
  if (mn != NULL) {
    const char* msgText = matched && colon[1] == ' ' ? colon + 2 : vm->errMsg;
    MsObjString* m = msObjStringNew(vm, msgText, (int32_t)strlen(msgText));  // GC 窗口：实例可已移动
    if (m != NULL && msVmPush(vm, msValueObj(&m->head))) {
      // m 即栈 root 槽（fieldSet 入口先取值再压自建 root 组）；inst 经 root 槽重取——fieldSet
      // 形状迁移是分配窗口，旧址写入即 msg 丢失
      ok = msShapeFieldSet(vm, (MsObjInstance*)vm->stack[instSlot].as.obj, mn, &vm->stack[vm->stackTop - 1]);
      vm->stackTop--;  // 弹 m root
    }
  }
  MsValue v = vm->stack[instSlot];  // fieldSet 窗口后实例现址
  vm->stackTop = instSlot;          // 弹 inst root
  if (!ok) {
    vm->hasError = true;  // OOM：errMsg 保底旧路径
    return;
  }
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
          // T026：curExc 槽即该值的 root 居所（C 局部 lastErr 跨形态窗口即旧址）
          MsObjString* s = msValueStrForm(vm, &vm->curExc);
          if (s != NULL) {
            snprintf(vm->errMsg, sizeof(vm->errMsg), "%.*s", (int)s->byteLen, s->bytes);
          }
        }
        continue;  // 替换异常继续外搜（含本帧更外记录——同帧记录已在上循环耗尽）
      }
    }
    // defer 回调（嵌套执行）可扩 frames（realloc 搬移）：上方 frame 指针即旧址——重取后再闭合/弹帧
    frame = &vm->frames[vm->frameCount - 1];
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
    // T026：调用窗口可移动 defers 表——经帧 root 槽（msErrorsMarkRoots）重取后再弹记录
    //（旧址写即活表记录未弹，本 defer 将被重复执行）
    ds = vm->frames[frameIdx].defers;
    ds->count = start;  // 弹本记录（LIFO；count 前移槽复用安全）
  }
  vm->hasError = entryErr;
  return allOk;
}

// ---- T029：uncaught traceback 的 VM 层缺省形态 ----

// trace 项 "file:line:fn" 自右解析：末冒号定 fn，其前段末冒号定 line（file 自身可含冒号）
static bool parseTraceEntry(const char* text, int32_t len, const char** fileOut, int32_t* fileLenOut, int32_t* lineOut,
                            const char** fnOut, int32_t* fnLenOut) {
  int32_t fnColon = -1;
  for (int32_t i = 0; i < len; i++) {
    if (text[i] == ':') {
      fnColon = i;
    }
  }
  int32_t lineColon = -1;
  for (int32_t i = 0; i < fnColon; i++) {
    if (text[i] == ':') {
      lineColon = i;
    }
  }
  if (fnColon < 0 || lineColon < 0) {
    return false;
  }
  int32_t line = 0;
  for (int32_t i = lineColon + 1; i < fnColon; i++) {
    if (text[i] < '0' || text[i] > '9') {
      return false;
    }
    line = line * 10 + (text[i] - '0');
  }
  if (lineColon + 1 == fnColon) {
    return false;  // 行号空段
  }
  *fileOut = text;
  *fileLenOut = lineColon;
  *lineOut = line;
  *fnOut = text + fnColon + 1;
  *fnLenOut = len - fnColon - 1;
  return true;
}

void msVmPrintUncaught(MsVM* vm, FILE* out) {
  fprintf(out, "%s\n", vm->errMsg);
  if (!msIsInstance(&vm->curExc)) {
    return;  // trace 缺席（attach OOM / 未物化）：仅错误文本
  }
  MsObjString* tn = msInternBytes(vm, "trace", 5);  // 附挂时已 intern：命中纯哈希零分配
  MsValue tv;
  if (tn == NULL || !msShapeFieldGet((const MsObjInstance*)vm->curExc.as.obj, tn, &tv) || !msIsList(&tv)) {
    return;
  }
  const MsObjList* trace = (const MsObjList*)tv.as.obj;  // 经 curExc（root 槽）可达；下方无分配窗口
  fprintf(out, "Traceback (most recent call last):\n");
  for (int32_t i = 0; i < trace->count; i++) {
    const MsValue* item = &trace->items[i];
    if (!msIsString(item)) {
      continue;
    }
    const MsObjString* es = (const MsObjString*)item->as.obj;
    const char* file;
    const char* fn;
    int32_t fileLen;
    int32_t fnLen;
    int32_t line;
    if (parseTraceEntry(es->bytes, (int32_t)es->byteLen, &file, &fileLen, &line, &fn, &fnLen)) {
      fprintf(out, "  at %.*s (%.*s:%d)\n", fnLen, fn, fileLen, file, line);
    } else if (es->byteLen >= 6 && memcmp(es->bytes, "\xE2\x80\xA6 (+", 6) == 0) {
      fprintf(out, "  %.*s\n", (int)es->byteLen, es->bytes);  // T028 trace 封顶的省略条目
    }
  }
}
