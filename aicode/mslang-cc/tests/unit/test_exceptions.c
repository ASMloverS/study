// T023：异常系统单测（Task 1）：内置异常类树构建 + builtin/脚本名查找 + GC 压力常驻
// Task 2：异常实例语义（构造 msg、str/repr 形态、.str()/.repr() 回退、优先序）
// Task 2 review：msg 链深度限幅回归 + 形态优先序/实参校验钉测
// Task 3：throw 编译 + raise/unwind + trace 挂载（uncaught 形态；catch 形态归 Task 5）
// Task 4：native 层错误宏收口——直写槽起源（bErr 等）同产真实异常（C 面 curExc 钉测）
// Task 5：compileTry（catch 段）+ MATCH_CATCH + excTemp/catchStack 纪律
// Task 6：finally 状态机（四入口/return 跨越/覆盖语义）+ 类型子句带绑定语法 + 加固钉测
// Task 7：defer（04 §7）——PUSH_DEFER 注册快照 + RETURN/unwind 帧出口 LIFO 执行 + bound 展开
// Task 8：生成器 try 记录与 defers 迁移——YIELD 挂起偏移化入协程、RESUME 逆序还原（跨挂起捕获/finally/defer）
// Task 9：resume 清 curExc 不变量回归——已捕获遗留不污染后续直写槽错误物化
#include "run_src_drive.h"  // 须首入：内含 _POSIX_C_SOURCE 与执行驱动（后续任务用例共用）

#include "obj/obj_class.h"
#include "obj/obj_list.h"
#include "obj/obj_string.h"
#include "obj/shape.h"
#include "test_harness.h"
#include "vm/errors.h"
#include "vm/vm.h"

TEST(excClassTree) {  // 19 类树：根名 Error + MRO 包含（父子链逐级、孙达根、无反向）
  MsVM vm;
  msVmInit(&vm);
  EXPECT(ctx, msExceptionsEnsure(&vm));
  MsObjClass* err = vm.excClasses[MS_EXC_ERROR];
  EXPECT(ctx, err != NULL);
  EXPECT_EQ(ctx, 5, (int)err->name->byteLen);  // bytes 为 FAM 无 NUL 终止：长度 + memcmp 断言
  EXPECT(ctx, memcmp("Error", err->name->bytes, 5) == 0);
  EXPECT(ctx, msClassMroContains(vm.excClasses[MS_EXC_VALUE_ERROR], err));
  EXPECT(ctx, msClassMroContains(vm.excClasses[MS_EXC_ZERO_DIV], vm.excClasses[MS_EXC_ARITH]));
  EXPECT(ctx, msClassMroContains(vm.excClasses[MS_EXC_ZERO_DIV], err));
  EXPECT(ctx, msClassMroContains(vm.excClasses[MS_EXC_FILE_NOT_FOUND], vm.excClasses[MS_EXC_IO]));
  EXPECT(ctx, !msClassMroContains(err, vm.excClasses[MS_EXC_VALUE_ERROR]));
  EXPECT_EQ(ctx, MS_EXC__COUNT, 19);
  msVmFree(&vm);
}

TEST(excBuiltinLookup) {  // builtin 回查：ValueError 命中类值；未知名不命中
  MsVM vm;
  msVmInit(&vm);
  MsValue v;
  EXPECT(ctx, msBuiltinLookup(&vm, "ValueError", 10, &v));
  EXPECT(ctx, msIsClass(&v));
  MsObjClass* c = (MsObjClass*)v.as.obj;  // bytes 为 FAM 无 NUL 终止：长度 + memcmp 断言
  EXPECT_EQ(ctx, 10, (int)c->name->byteLen);
  EXPECT(ctx, memcmp("ValueError", c->name->bytes, 10) == 0);
  EXPECT(ctx, !msBuiltinLookup(&vm, "NoSuchError", 11, &v));
  msVmFree(&vm);
}

TEST(excGlobalLookupRuns) {  // 端到端：LOAD_GLOBAL builtin 回查命中类值；极低堆压下常驻存活
  RunResult a = runSrc("print(type(ValueError))");
  EXPECT(ctx, a.compileOk);
  EXPECT(ctx, !a.hasError);
  EXPECT_STREQ(ctx, "class\n", a.out);
  free(a.out);
  RunResult b = runSrcGcStress("print(ValueError)");  // T026 语义迁移：GC 压强见 runSrcGcStress
  EXPECT(ctx, b.compileOk);
  EXPECT(ctx, !b.hasError);
  EXPECT_STREQ(ctx, "<class ValueError>\n", b.out);
  free(b.out);
}

TEST(excConstructAndMsg) {  // 构造特化：ValueError("boom") msg 直置；str()/str()/print 同形态
  RunResult r = runSrc("var e = ValueError(\"boom\")\nprint(e.msg)\nprint(e.str())\nprint(str(e))\nprint(e)\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "boom\nValueError: boom\nValueError: boom\nValueError: boom\n", r.out);
  free(r.out);
}

TEST(excConstructDefaultAndReject) {  // 零参构造 msg=nil；多参构造 ArgumentError
  RunResult r = runSrc("var e = KeyError()\nprint(e.msg)\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "nil\n", r.out);
  free(r.out);
  RunResult r2 = runSrc("var e = KeyError(1, 2)\n");
  EXPECT(ctx, r2.hasError);
  EXPECT(ctx, strstr(r2.err, "ArgumentError") != NULL);
  free(r2.out);
}

TEST(excReprForm) {  // repr 形态：TypeName(msgRepr)；msg nil → nil
  RunResult r = runSrc("print(repr(ValueError(\"boom\")))\nprint(repr(KeyError()))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "ValueError(\"boom\")\nKeyError(nil)\n", r.out);
  free(r.out);
}

TEST(excCustomSubclass) {  // 自定义 __init__ 走既有类调用路径；str 形态用类名 + msg
  RunResult r = runSrc(
      "class AppError : Error {\n"
      "    func __init__(msg, code) { this.msg = msg; this.code = code }\n"
      "}\n"
      "var e = AppError(\"db down\", 42)\n"
      "print(e.str())\nprint(e.code)\nprint(isinstance(e, Error))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "AppError: db down\n42\ntrue\n", r.out);
  free(r.out);
}

TEST(excSubclassStrPrecedence) {  // 自定义 __str__ 覆盖异常默认形态（06 §5 序：__str__ 优先）
  RunResult r = runSrc(
      "class W : Error { func __str__() { return \"W!\" } }\n"
      "print(W(\"m\").str())\nprint(str(W(\"m\")))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "W!\nW!\n", r.out);
  free(r.out);
}

TEST(excUserReprPrecedence) {  // repr 侧用户 __repr__ 优先于异常形态（06 §5 序对侧不回退）
  RunResult r = runSrc(
      "class W2 : Error { func __repr__() { return \"R!\" } }\n"
      "print(repr(W2(\"m\")))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "R!\n", r.out);
  free(r.out);
}

TEST(excNonStringMsg) {  // 非 string msg：str 形态按值转换
  RunResult r = runSrc("print(str(ValueError(42)))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "ValueError: 42\n", r.out);
  free(r.out);
}

TEST(excNestedMsgForm) {  // 一层嵌套 msg：内层异常自身走 str 形态（截断前基线）
  RunResult r = runSrc("print(str(ValueError(ValueError(\"x\"))))\n");
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "ValueError: ValueError: x\n", r.out);
  free(r.out);
}

TEST(excMethodFallbackArity) {  // .str() 回退实参数校验：拒绝多参
  RunResult r = runSrc("ValueError(\"b\").str(1)\n");
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "ArgumentError") != NULL);
  free(r.out);
}

TEST(excSelfMsgCycle) {  // msg 自引用：深度预算截断，不爆 C 栈（review I-1 回归）
  RunResult r = runSrc("var e = Error(\"x\")\ne.msg = e\nprint(e)\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT(ctx, strncmp(r.out, "Error: Error:", 13) == 0);
  EXPECT(ctx, strstr(r.out, "[...]") != NULL);
  EXPECT(ctx, strstr(r.out, "Error: [...]\n") != NULL);  // 末级截断形态收尾
  free(r.out);
}

TEST(excDeepMsgChain) {  // 5000 层嵌套 msg：截断标记，不爆 C 栈（review I-1 回归）
  RunResult r = runSrc("var e = Error(\"deep\")\nfor i in range(5000) { e = Error(e) }\nprint(e)\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT(ctx, strstr(r.out, "[...]") != NULL);
  free(r.out);
}

TEST(throwUncaught) {  // throw 实例：未捕获 → errMsg 即 str 形态、行号即抛出点、后续不执行
  RunResult r = runSrc("func f() {\n    throw ValueError(\"boom\")\n}\nf()\nprint(\"unreachable\")\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, r.hasError);
  EXPECT_STREQ(ctx, "", r.out);
  EXPECT(ctx, strstr(r.err, "ValueError: boom") != NULL);
  EXPECT_EQ(ctx, 2, r.errLine);
  free(r.out);
}

TEST(throwArbitraryValueUncaught) {  // throw 任意值（07 §1）：非实例照常传播（errMsg = 值形态）
  RunResult r = runSrc("throw 42\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "42") != NULL);
  free(r.out);
}

TEST(throwSyntaxGuard) {  // 裸 throw 在 catch 外 → 编译错（catchStack 归 Task 5）
  RunResult r = runSrc("throw\n");
  EXPECT(ctx, !r.compileOk);
  free(r.out);
}

TEST(throwTraceLines) {  // 嵌套抛出：errMsg/errLine 取抛出点（catch + e.trace 完整版归 Task 5 解封）
  RunResult r = runSrc("func inner() {\n    throw ValueError(\"x\")\n}\nfunc outer() { inner() }\nouter()\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "ValueError: x") != NULL);
  EXPECT_EQ(ctx, 2, r.errLine);  // 抛出点行（trace 首帧行）
  free(r.out);
}

TEST(throwTraceAttached) {  // C 面：uncaught 后 curExc 实例带 trace（list[string]，顶→底 file:line:fn）
  const char* src = "func inner() {\n    throw ValueError(\"x\")\n}\nfunc outer() { inner() }\nouter()\n";
  MsDiagSink diags = {0};
  AstArena arena;
  astArenaInit(&arena);
  Parser p;
  parserInit(&p, src, (int32_t)strlen(src), "trace_check.ms", &arena, &diags);  // 独立名：实钉 Chunk.file 回填
  AstNode* mod = parserParseModule(&p);
  EXPECT(ctx, mod != NULL);
  if (mod == NULL) {
    astArenaDestroy(&arena);
    return;
  }
  Binder b;
  binderInit(&b, &arena, "trace_check.ms", &diags);
  binderBind(&b, mod);
  binderDestroy(&b);
  Chunk c;
  EXPECT(ctx, compilerCompile(mod, &c, "trace_check.ms", &diags));
  MsVM vm;
  msVmInit(&vm);
  FILE* f = tmpfile();
  vm.out = f;
  msVmRun(&vm, &c);
  EXPECT(ctx, vm.hasError);
  EXPECT(ctx, msIsInstance(&vm.curExc));  // curExc 交上层（tools/ms.c 后续任务用）
  if (msIsInstance(&vm.curExc)) {
    MsObjInstance* inst = (MsObjInstance*)vm.curExc.as.obj;
    MsObjString* tn = msInternBytes(&vm, "trace", 5);
    MsValue tv;
    EXPECT(ctx, tn != NULL && msShapeFieldGet(inst, tn, &tv));
    EXPECT(ctx, msIsObj(&tv) && tv.as.obj->type == MS_OBJ_LIST);
    MsObjList* trace = (MsObjList*)tv.as.obj;
    EXPECT_EQ(ctx, 3, trace->count);  // inner + outer + 模块帧
    if (trace->count == 3) {
      MsObjString* first = (MsObjString*)trace->items[0].as.obj;
      EXPECT(ctx, (int)first->byteLen == 22 && memcmp(first->bytes, "trace_check.ms:2:inner", 22) == 0);
      MsObjString* last = (MsObjString*)trace->items[2].as.obj;
      EXPECT(ctx, (int)last->byteLen == 25 && memcmp(last->bytes, "trace_check.ms:5:<module>", 25) == 0);
    }
  }
  msVmFree(&vm);
  chunkFree(&c);
  fclose(f);
  astArenaDestroy(&arena);
}

TEST(errorUnwindResumeCatch) {  // C1 回归：RUNTIME_ERROR → unwind-resume 续跑（手工字节码驱动 catch）
  // PUSH_TRY(catch,0)（2 操作数：jump + stateSlot）/ 1 0 DIV（除零 → RUNTIME_ERROR 收口）→
  // catch: SWAP 后 print(异常) RETURN（resume 预压异常值为栈底实参；CALL 约定 [callee, a1..an] 故 SWAP 调序）。
  // 旧 bug（switch 形态宏尾 NEXT=break 绑 do-while 落穿处理体尾）会向截断栈压脏值 → 输出错乱
  Chunk c;
  chunkInit(&c, "main", 4);
  int32_t kOne = chunkAddConstInt(&c, 1);
  int32_t kZero = chunkAddConstInt(&c, 0);
  int32_t kPrint = chunkAddConstText(&c, CONST_STRING, "print", 5);
  chunkEmitOp(&c, OP_PUSH_TRY, 1);
  chunkEmitByte(&c, 8);  // catch 偏移（下方布局；stateSlot=0 随后）
  chunkEmitByte(&c, 0);  // stateSlot（finally 路径专用，Task 6；catch-only 恒 0）
  chunkEmitOp(&c, OP_LOAD_CONST, 1);
  chunkEmitByte(&c, (ms_u8)kOne);
  chunkEmitOp(&c, OP_LOAD_CONST, 1);
  chunkEmitByte(&c, (ms_u8)kZero);
  chunkEmitOp(&c, OP_BINARY_DIV, 1);  // 偏移 7：除零 → ArithmeticError
  chunkEmitOp(&c, OP_LOAD_GLOBAL, 1);  // 偏移 8：catch 体
  chunkEmitByte(&c, (ms_u8)kPrint);
  chunkEmitOp(&c, OP_SWAP, 1);  // [exc, print] → [print, exc]
  chunkEmitOp(&c, OP_CALL, 1);
  chunkEmitByte(&c, 1);  // argc = 1（实参 = resume 预压的异常值）
  chunkEmitByte(&c, 0);
  chunkEmitOp(&c, OP_LOAD_NIL, 1);
  chunkEmitOp(&c, OP_RETURN, 1);
  MsVM vm;
  msVmInit(&vm);
  FILE* f = tmpfile();
  vm.out = f;
  msVmRun(&vm, &c);
  EXPECT(ctx, !vm.hasError);
  long len = ftell(f);
  char* out = malloc((size_t)len + 1);
  fseek(f, 0, SEEK_SET);
  size_t got = fread(out, 1, (size_t)len, f);
  out[got] = '\0';
  EXPECT_STREQ(ctx, "ArithmeticError: division by zero\n", out);
  free(out);
  fclose(f);
  msVmFree(&vm);
  chunkFree(&c);
}

// C 面直驱（Task 4）：scan→…→run 后不拆 VM——curExc 归调用方断言；false = 编译失败（资源已清）
static bool runSrcKeepVm(const char* src, MsVM* vm, Chunk* c, AstArena* arena) {
  astArenaInit(arena);
  MsDiagSink diags = {0};
  Parser p;
  parserInit(&p, src, (int32_t)strlen(src), "native_exc.ms", arena, &diags);
  AstNode* mod = parserParseModule(&p);
  if (mod == NULL) {
    astArenaDestroy(arena);
    return false;
  }
  Binder b;
  binderInit(&b, arena, "native_exc.ms", &diags);
  binderBind(&b, mod);
  binderDestroy(&b);
  if (!compilerCompile(mod, c, "native_exc.ms", &diags)) {
    astArenaDestroy(arena);
    return false;
  }
  msVmInit(vm);
  FILE* f = tmpfile();
  vm->out = f;
  msVmRun(vm, c);
  return true;
}

static void runSrcKeepVmClean(MsVM* vm, Chunk* c, AstArena* arena) {
  fclose(vm->out);
  msVmFree(vm);
  chunkFree(c);
  astArenaDestroy(arena);
}

TEST(nativeErrorRaisesRealException) {  // 旧形态回归（无 try 编译）：errMsg 针 + 抛点行号保持
  RunResult r = runSrc("print(1 / 0)\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "ArithmeticError: division by zero") != NULL);
  EXPECT_EQ(ctx, 1, r.errLine);
  free(r.out);
}

TEST(nativeErrorMissingKeyText) {  // 缺键 KeyError 文案保持（fixture key_err 同针）
  RunResult r = runSrc("var m = {}\nprint(m[\"k\"])\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, r.hasError);
  EXPECT(ctx, strstr(r.err, "KeyError") != NULL);
  free(r.out);
}

TEST(nativeExcInstanceOpPath) {  // C 面：OP 路径（除零 RUNTIME_ERROR）→ curExc 真实例 + 类/msg 钉
  MsVM vm;
  Chunk c;
  AstArena arena;
  if (!runSrcKeepVm("print(1 / 0)\n", &vm, &c, &arena)) {
    EXPECT(ctx, false);  // 编译失败钉红
    return;
  }
  EXPECT(ctx, vm.hasError);
  EXPECT(ctx, msIsInstance(&vm.curExc));
  if (msIsInstance(&vm.curExc)) {
    MsObjInstance* inst = (MsObjInstance*)vm.curExc.as.obj;
    EXPECT(ctx, inst->klass == vm.excClasses[MS_EXC_ARITH]);  // 槽前缀 "ArithmeticError" 分类
    MsObjString* mn = msInternBytes(&vm, "msg", 3);
    MsValue mv;
    EXPECT(ctx, mn != NULL && msShapeFieldGet(inst, mn, &mv));
    EXPECT(ctx, msIsString(&mv) && ((const MsObjString*)mv.as.obj)->byteLen == 16 &&
                     memcmp(((const MsObjString*)mv.as.obj)->bytes, "division by zero", 16) == 0);
  }
  EXPECT(ctx, strstr(vm.errMsg, "ArithmeticError: division by zero") != NULL);
  EXPECT_EQ(ctx, 1, vm.errLine);
  runSrcKeepVmClean(&vm, &c, &arena);
}

TEST(nativeBerrRaisesRealException) {  // C 面：bErr 直写槽起源（range 类型错）→ 同产真实异常（Task 4 切换钉）
  MsVM vm;
  Chunk c;
  AstArena arena;
  if (!runSrcKeepVm("range(\"x\")\n", &vm, &c, &arena)) {
    EXPECT(ctx, false);  // 编译失败钉红
    return;
  }
  EXPECT(ctx, vm.hasError);
  EXPECT(ctx, msIsInstance(&vm.curExc));  // 切换前：直写槽不 raise，curExc nil → 本用例即红
  if (msIsInstance(&vm.curExc)) {
    MsObjInstance* inst = (MsObjInstance*)vm.curExc.as.obj;
    EXPECT(ctx, inst->klass == vm.excClasses[MS_EXC_TYPE_ERROR]);
    MsObjString* mn = msInternBytes(&vm, "msg", 3);
    MsValue mv;
    EXPECT(ctx, mn != NULL && msShapeFieldGet(inst, mn, &mv));
    EXPECT(ctx, msIsString(&mv) && ((const MsObjString*)mv.as.obj)->byteLen == 27 &&
                     memcmp(((const MsObjString*)mv.as.obj)->bytes, "range arguments must be int", 27) == 0);
  }
  EXPECT(ctx, strstr(vm.errMsg, "TypeError: range arguments must be int") != NULL);
  EXPECT_EQ(ctx, -1, vm.errLine);  // native 无行号语境：-1 保持
  runSrcKeepVmClean(&vm, &c, &arena);
}

// ---- Task 5：compileTry（catch 段）+ MATCH_CATCH + PUSH_TRY 真接线 ----

TEST(catchByType) {  // 类型子句链：逐类型 MATCH_CATCH 探测命中
  RunResult r = runSrc("try { throw TypeError(\"t\") } catch ValueError { print(\"v\") } catch TypeError { print(\"T\") }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "T\n", r.out);
  free(r.out);
}

TEST(catchMultiType) {  // 多类型子句：任一命中即入体
  RunResult r = runSrc("try { throw TypeError(\"x\") } catch ValueError, TypeError { print(\"vt\") }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "vt\n", r.out);
  free(r.out);
}

TEST(catchPropagate) {  // 跨帧抛出 + 裸子句绑定：e.msg 经 global 落盘可读
  RunResult r = runSrc("func inner() { throw ValueError(\"keep\") }\ntry { inner() } catch TypeError { print(\"t\") } catch e { print(e.msg) }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "keep\n", r.out);
  free(r.out);
}

TEST(catchSubclassMatch) {  // 子类异常命中基类子句（MRO 判定）
  RunResult r = runSrc("try { throw ZeroDivisionError(\"z\") } catch ArithmeticError { print(\"arith\") } catch e { print(\"bare\") }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "arith\n", r.out);
  free(r.out);
}

TEST(catchBindAndUnbound) {  // 未绑定类型子句不消费绑定名；裸子句绑定可读 msg
  RunResult r = runSrc("try { throw ValueError(\"m\") } catch ValueError { print(\"novar\") } catch e { print(\"bad\") }\ntry { throw KeyError(\"k\") } catch e { print(e.msg) }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "novar\nk\n", r.out);
  free(r.out);
}

TEST(catchUncaughtStillExits) {  // 链尾未中 → 重抛外搜 → uncaught：后续语句不执行
  RunResult r = runSrc("try { throw ValueError(\"x\") } catch TypeError { print(\"t\") }\nprint(\"after\")\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, r.hasError);
  EXPECT_STREQ(ctx, "", r.out);
  free(r.out);
}

TEST(throwTraceLinesCaught) {  // e.trace 捕获形态可读（Task 3 版解封）：首帧行 = 抛出点
  RunResult r = runSrc("func inner() {\n    throw ValueError(\"x\")\n}\nfunc outer() { inner() }\ntry { outer() } catch e { print(e.trace[0]) }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT(ctx, strstr(r.out, ":2:") != NULL);
  EXPECT(ctx, strstr(r.out, "inner") != NULL);
  free(r.out);
}

TEST(catchUserClassAndRethrowLine) {  // M2：链尾重抛保留原抛出行（errLine 不被重抛点覆盖）
  RunResult r = runSrc("func f() {\n    throw ValueError(\"x\")\n}\ntry {\n    try { f() } catch TypeError { print(\"no\") }\n} catch e2 { print(\"caught\") }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "caught\n", r.out);
  free(r.out);
}

TEST(setupCallArityCatchable) {  // E：setupCall ArgumentError（f() 缺参）可捕获
  RunResult r = runSrc("func f(a) { return a }\ntry { f() } catch ArgumentError { print(\"arity\") } catch e { print(\"other\") }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "arity\n", r.out);
  free(r.out);
}

TEST(returnInsideTry) {  // return 穿越 catch-only try：POP_TRY 先于 RETURN
  RunResult r = runSrc("func f() { try { return 42 } catch e { return 1 } }\nprint(f())\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "42\n", r.out);
  free(r.out);
}

TEST(breakAcrossTry) {  // break 穿越循环内 try：记录弹出 + 迭代器弹出
  RunResult r = runSrc("var n = 0\nfor i in range(5) {\n    try { n = n + 1; break } catch e { print(\"no\") }\n}\nprint(n)\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "1\n", r.out);
  free(r.out);
}

TEST(bareThrowReraise) {  // catch 体内裸 throw：excTemp 经 catchStack 重抛，外层再捕获
  RunResult r = runSrc("func f() {\n    throw ValueError(\"up\")\n}\ntry {\n    try { f() } catch ValueError { throw }\n} catch e { print(e.msg) }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "up\n", r.out);
  free(r.out);
}

TEST(catchUnderHeapPressure) {  // GC 压力（1B 阈值）：MATCH_CATCH 名解析 intern 窗口内异常值栈 root
  RunResult r = runSrcGcStress("func f() {\n    throw ValueError(\"x\")\n}\ntry { f() } catch ValueError, TypeError { print(\"vt\") } catch e { print(e.msg) }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "vt\n", r.out);
  free(r.out);
}

// ---- Task 6：finally 状态机 + 类型子句带绑定 ----

TEST(finallyRunsOnAllPaths) {  // 四入口全走 finally：正常尾/catch 命中/catch 未中再抛/跨帧 unwind
  RunResult a = runSrc("try { print(\"a\") } finally { print(\"f\") }\nprint(\"after\")\n");
  EXPECT(ctx, a.compileOk);
  EXPECT(ctx, !a.hasError);
  EXPECT_STREQ(ctx, "a\nf\nafter\n", a.out);
  free(a.out);
  RunResult b = runSrc("try { throw ValueError(\"x\") } catch e { print(\"c\") } finally { print(\"f\") }\n");
  EXPECT(ctx, b.compileOk);
  EXPECT(ctx, !b.hasError);
  EXPECT_STREQ(ctx, "c\nf\n", b.out);
  free(b.out);
  RunResult c = runSrc("try { throw ValueError(\"x\") } catch TypeError { print(\"t\") } finally { print(\"f\") }\n");
  EXPECT(ctx, c.compileOk);
  EXPECT(ctx, c.hasError);
  EXPECT_STREQ(ctx, "f\n", c.out);  // 再抛路径 finally 先行
  free(c.out);
  RunResult d = runSrc("func f() { try { throw ValueError(\"x\") } finally { print(\"f\") } }\ntry { f() } catch e { print(\"outer:\" + e.msg) }\n");
  EXPECT(ctx, d.compileOk);
  EXPECT(ctx, !d.hasError);
  EXPECT_STREQ(ctx, "f\nouter:x\n", d.out);
  free(d.out);
}

TEST(finallyOverridesReturn) {  // finally 体内 return 覆盖 try 体 return（retTemp 后写者胜）
  RunResult r = runSrc("func f() { try { return 1 } finally { return 2 } }\nprint(f())\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "2\n", r.out);
  free(r.out);
}

TEST(finallyOverridesThrow) {  // finally 体内 throw 替换进行中的异常（记录已弹 → 直达外层）
  RunResult r = runSrc("func f() { try { throw ValueError(\"a\") } finally { throw ValueError(\"b\") } }\ntry { f() } catch e { print(e.msg) }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "b\n", r.out);
  free(r.out);
}

TEST(rethrowInCatchRunsFinally) {  // catch 相位再抛 → VM 直入 finally（inCatch→finallyEntry 路径）
  RunResult r = runSrc("func f() { try { throw ValueError(\"a\") } catch e { throw ValueError(\"b\") } finally { print(\"f\") } }\ntry { f() } catch e2 { print(e2.msg) }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "f\nb\n", r.out);
  free(r.out);
}

TEST(returnThroughFinally) {  // 双层 finally return 链：内 → 外 → retTemp 返回原值
  RunResult r = runSrc("func f() { try { try { return \"deep\" } finally { print(\"in\") } } finally { print(\"out\") } }\nprint(f())\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "in\nout\ndeep\n", r.out);
  free(r.out);
}

TEST(reraisePreservesTrace) {  // 任务书 §5.1 RERAISE：裸 throw 重抛 trace 首帧仍为原抛出点
  RunResult r = runSrc("func inner() {\n    throw ValueError(\"x\")\n}\nfunc mid() { try { inner() } catch e { throw } }\ntry { mid() } catch e2 { print(e2.trace[0]) }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT(ctx, strstr(r.out, ":2:") != NULL);
  EXPECT(ctx, strstr(r.out, "inner") != NULL);
  free(r.out);
}

TEST(catchTypedWithBind) {  // Part 1 语法：类型子句带绑定（catch AppError e）
  RunResult r = runSrc("class AppError : Error { func __init__(m) { this.msg = m } }\nfunc fail() { throw AppError(\"app\") }\ntry { fail() } catch AppError e { print(\"t:\" + e.msg) } catch e { print(\"bare\") }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "t:app\n", r.out);
  free(r.out);
}

TEST(breakAcrossFinallyRejected) {  // break 穿越循环内 finally：编译期拒绝（状态机不支持回跳）
  RunResult r = runSrc("for i in range(3) { try { break } finally { print(\"f\") } }\n");
  EXPECT(ctx, !r.compileOk);
  free(r.out);
}

TEST(continueAcrossFinallyRejected) {  // continue 穿越循环内 finally：同 break 编译期拒绝
  RunResult r = runSrc("for i in range(3) { try { continue } finally { print(\"f\") } }\n");
  EXPECT(ctx, !r.compileOk);
  free(r.out);
}

TEST(finallyNestedTry) {  // finally 体内嵌套 try/return：外层 return 被内层 finally return 覆盖
  RunResult r = runSrc("func f() { try { return 0 } finally { try { return 1 } finally { print(\"inner\") } } }\nprint(f())\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "inner\n1\n", r.out);
  free(r.out);
}

TEST(excNameTableSync) {  // parser 19 名表 ↔ VM excClasses 同源钉（增类须两侧同步）
  MsVM vm;
  msVmInit(&vm);
  EXPECT(ctx, msExceptionsEnsure(&vm));
  for (int i = 0; i < MS_EXC__COUNT; i++) {
    MsObjClass* k = vm.excClasses[i];
    EXPECT(ctx, k != NULL);
    if (k != NULL) {
      EXPECT(ctx, msIsBuiltinExcName(k->name->bytes, (int32_t)k->name->byteLen));
    }
  }
  msVmFree(&vm);
}

TEST(pushTryExtWidened) {  // catch 目标 >255 字节：EXT 宽操作数物化后 unwind 命中（源级垫长）
  char src[8192];
  int len = snprintf(src, sizeof(src), "try {\n    var x = 0\n");
  for (int i = 0; i < 300 && len < (int)sizeof(src) - 96; i++) {
    len += snprintf(src + len, sizeof(src) - (size_t)len, "    x = x + 1\n");
  }
  snprintf(src + len, sizeof(src) - (size_t)len, "    throw ValueError(\"far\")\n} catch e { print(e.msg) }\n");
  RunResult r = runSrc(src);
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "far\n", r.out);
  free(r.out);
}

TEST(pushTryExtWidenedFinally) {  // 宽 catch 目标 + finally（stateSlot 非零）：finishChunk 跳转走查尾随字节回归
  char src[8192];
  int len = snprintf(src, sizeof(src), "func f() {\n    var x = 0\n    try {\n");
  for (int i = 0; i < 300 && len < (int)sizeof(src) - 128; i++) {
    len += snprintf(src + len, sizeof(src) - (size_t)len, "        x = x + 1\n");
  }
  snprintf(src + len, sizeof(src) - (size_t)len,
           "        throw ValueError(\"far\")\n    } catch e { print(\"c:\" + e.msg) } finally { print(\"fin\") }\n}\nf()\n");
  RunResult r = runSrc(src);
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "c:far\nfin\n", r.out);
  free(r.out);
}

TEST(rethrowErrLinePreserved) {  // M2 直证：uncaught 链尾重抛 errLine 保持原 throw 行
  RunResult r = runSrc("func f() {\n    throw ValueError(\"x\")\n}\nfunc g() { try { f() } catch TypeError { print(\"no\") } }\ng()\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, r.hasError);
  EXPECT_EQ(ctx, 2, r.errLine);
  free(r.out);
}

TEST(finallyUnderHeapPressure) {  // GC 压力（1B 阈值）：finally 状态机纯栈操作（无分配窗口）钉
  RunResult a = runSrcGcStress("func f() {\n    throw ValueError(\"x\")\n}\ntry { f() } catch e { print(e.msg) } finally { print(\"fin\") }\n");
  EXPECT(ctx, a.compileOk);
  EXPECT(ctx, !a.hasError);
  EXPECT_STREQ(ctx, "x\nfin\n", a.out);
  free(a.out);
  RunResult b = runSrcGcStress("func g() { try { throw ValueError(\"y\") } finally { print(\"fin\") } }\ntry { g() } catch e { print(\"caught:\" + e.msg) }\n");
  EXPECT(ctx, b.compileOk);
  EXPECT(ctx, !b.hasError);
  EXPECT_STREQ(ctx, "fin\ncaught:y\n", b.out);  // VM 直入 L_fin_body：excTemp 存取 + state=1 重抛
  free(b.out);
}

TEST(deferLifo) {  // Task 7：注册序 LIFO——体尾执行后 c/b/a（04 §7）
  RunResult r = runSrc("func f() {\n    defer print(\"a\")\n    defer print(\"b\")\n    defer print(\"c\")\n    print(\"body\")\n}\nf()\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "body\nc\nb\na\n", r.out);
  free(r.out);
}

TEST(deferRunsBeforeCatch) {  // 07 §4 原例：unwind 帧销毁前 defer 先于外层 catch
  RunResult r = runSrc("func work() {\n    defer print(\"always\")\n    throw ValueError(\"boom\")\n}\ntry { work() } catch e { print(e.str()) }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "always\nValueError: boom\n", r.out);
  free(r.out);
}

TEST(deferExceptionChain) {  // defer 内再 throw：后续 defer 仍执行（尽力）；末次失败替换退出值
  RunResult r = runSrc("func f() {\n    defer print(\"d1\")\n    defer func() { throw ValueError(\"in-defer\") }()\n    defer print(\"d3\")\n}\ntry { f() } catch e { print(e.msg) }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "d3\nd1\nin-defer\n", r.out);
  free(r.out);
}

TEST(deferReplacesReturnValue) {  // defer 异常替换 return 值（04 §7：exit 值被替换）
  RunResult r = runSrc("func f() {\n    defer func() { throw ValueError(\"ov\") }()\n    return 1\n}\ntry { print(f()) } catch e { print(e.msg) }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "ov\n", r.out);
  free(r.out);
}

TEST(deferBeforeUpvalueClose) {  // 风险点：帧出口 defer 先于弹帧——闭包体读帧局部见终值；返出闭包续算
  RunResult r = runSrc("func mk() {\n    var x = 41\n    var g = func() { x = x + 1; return x }\n    g()\n    defer func() { print(\"x=\" + str(x)) }()\n    return g\n}\nvar h = mk()\nprint(h())\nprint(h())\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "x=42\n43\n44\n", r.out);
  free(r.out);
}

TEST(deferArgSnapshot) {  // 04 §7 快照：注册即求值（i 捕获 1，后继改写不影响）
  RunResult r = runSrc("func f() {\n    var i = 1\n    defer print(i)\n    i = 2\n    return i\n}\nvar r = f()\nprint(r)\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "1\n2\n", r.out);
  free(r.out);
}

TEST(deferMethodCall) {  // s.m(args)：GET_ATTR 物化 bound 快照——exit 调用置位后返回值落地
  RunResult r = runSrc("class H {\n    var closed = false\n    func close() { this.closed = true; print(\"closed\") }\n}\nfunc use() {\n    var h = H()\n    defer h.close()\n    print(\"using\")\n    return h\n}\nvar h2 = use()\nprint(h2.closed)\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "using\nclosed\ntrue\n", r.out);
  free(r.out);
}

TEST(deferNativeMethodBound) {  // native 方法 bound（list.append）：注册展开 [fn, recv, args…] 同对象快照
  RunResult r = runSrc("func f() {\n    var l = [1]\n    defer l.append(99)\n    l.append(2)\n    return l\n}\nvar r = f()\nprint(r)\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "[1, 2, 99]\n", r.out);
  free(r.out);
}

TEST(deferModuleLevelRejected) {  // 模块层 defer → 编译错（parser funcDepth + 编译 isModuleFrame 双拦）
  RunResult r = runSrc("defer print(\"x\")\n");
  EXPECT(ctx, !r.compileOk);
  free(r.out);
}

TEST(deferNonCallRejected) {  // 非调用形 defer → 编译错（parser 拦截）
  RunResult r = runSrc("func f() {\n    defer 1 + 1\n}\n");
  EXPECT(ctx, !r.compileOk);
  free(r.out);
}

TEST(deferWithArgsSnapshotOrder) {  // 多实参各自注册时快照（v 两读皆 "x"，v 后改 "z" 不影响）
  RunResult r = runSrc("func cat(a, b, c) { print(a + b + c) }\nfunc f() {\n    var v = \"x\"\n    defer cat(v, \"y\", v)\n    v = \"z\"\n}\nf()\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "xyx\n", r.out);
  free(r.out);
}

TEST(deferUnderHeapPressure) {  // GC 压力（1B 阈值）：defer 调度表经帧 root 标记常驻（Task 1 同款面）
  RunResult r = runSrcGcStress("func f() {\n    var s = \"payload\"\n    defer print(s)\n    return 0\n}\nf()\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "payload\n", r.out);
  free(r.out);
}

TEST(deferFinallyOrder) {  // defer 注册于 try 体：finally 先（try 出口）d 后（函数出口，04 §7）
  RunResult a = runSrc("func f() {\n    try { defer print(\"d\") } finally { print(\"fin\") }\n    print(\"tail\")\n}\nf()\n");
  EXPECT(ctx, a.compileOk);
  EXPECT(ctx, !a.hasError);
  EXPECT_STREQ(ctx, "fin\ntail\nd\n", a.out);
  free(a.out);
  RunResult b = runSrc("func g() {\n    try { defer print(\"d\"); throw ValueError(\"x\") } finally { print(\"fin\") }\n}\ntry { g() } catch e { print(\"c:\" + e.msg) }\n");
  EXPECT(ctx, b.compileOk);
  EXPECT(ctx, !b.hasError);
  EXPECT_STREQ(ctx, "fin\nd\nc:x\n", b.out);  // unwind：finally（try 出口）→ 帧出口 defer → 外层 catch
  free(b.out);
}

TEST(deferReturnValueRooted) {  // 回归（review High）：堆对象返回值在 defer 调用 GC 窗口内保持 root
  //（OP_RETURN peek 不先弹——pop 入 C 局部即脱离 root 面，1B 堆压下被扫成悬垂指针）
  RunResult r = runSrcGcStress(
      "func mk() { return \"p\" + \"q\" }\n"
      "func f() { defer mk(); return [1, 2] }\n"
      "var r = f()\nprint(r)\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "[1, 2]\n", r.out);
  free(r.out);
}

TEST(deferReturnValueUnderNestedGc) {
  // T026：嵌套运行窗口可移动对象——defer 回调窗口内 GC（churn 每次分配越 young 7/8 线）移动返回值
  // 对象：OP_RETURN 须在回调后经栈顶 root 槽重取返回值（旧实现回写入口 peek 的 C 副本 = 旧址：
  // 压测投毒下调用方读到毒值/倾印内存）。上例 defer 回调无回边，窗口内不触发 GC，未覆盖此路径
  RunResult r = runSrc(
      "func churn() {\n"
      "    var junk = \"\"\n"
      "    for k in range(600) {\n"
      "        junk = \"junk-\" + str(k)\n"
      "        junk = junk + \"-suffix-\" + str(k)\n"
      "        junk = junk + junk\n"
      "        junk = junk + junk\n"
      "    }\n"
      "    return len(junk)\n"
      "}\n"
      "class Box {\n"
      "    func __init__(v) { churn(); this.v = v }\n"
      "}\n"
      "func f() {\n"
      "    defer churn()\n"
      "    return [1, 2, 3]\n"
      "}\n"
      "func g() {\n"
      "    defer churn()\n"
      "    defer churn()\n"
      "    return \"ret\"\n"
      "}\n"
      "func h() {\n"
      "    defer churn()\n"
      "    return Box(7)\n"
      "}\n"
      "var b = f()\n"
      "print(b, g())\n"
      "print(h().v)\n"
      "func deep(n) {\n"
      "    if n == 0 {\n"
      "        return \"leaf\"\n"
      "    }\n"
      "    defer churn()\n"
      "    return deep(n - 1)\n"
      "}\n"
      "print(deep(12))\n"
      "func fail() {\n"
      "    defer churn()\n"
      "    throw Error(\"boom\")\n"
      "}\n"
      "try {\n"
      "    fail()\n"
      "} catch e {\n"
      "    print(\"caught\", e.msg)\n"
      "}");
  EXPECT(ctx, r.compileOk && !r.hasError);
  EXPECT_STREQ(ctx, "[1, 2, 3] ret\n7\nleaf\ncaught boom\n", r.out);
  free(r.out);
}

TEST(deferInLoopPerIteration) {  // 04 §7：defer 语句每次执行注册一条——循环 N 次 N 条，LIFO 出口
  RunResult r = runSrc("func f() {\n    for i in range(3) { defer print(i) }\n    print(\"body\")\n}\nf()\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "body\n2\n1\n0\n", r.out);
  free(r.out);
}

TEST(deferSuperMethod) {  // M-1：super.m() defer——GET_SUPER 物化基类 bound 快照，帧出口执行
  RunResult r = runSrc(
      "class Base {\n"
      "    func close() { print(\"base-closed\") }\n"
      "}\n"
      "class Sub : Base {\n"
      "    func work() {\n"
      "        defer super.close()\n"
      "        print(\"work\")\n"
      "    }\n"
      "}\n"
      "Sub().work()\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "work\nbase-closed\n", r.out);
  free(r.out);
}

TEST(deferSpreadRejected) {  // M-2：defer f(*xs) → 编译错（快照无展开时机语义，compileDefer 拦截）
  RunResult r = runSrc("func t(a) {}\nfunc f() {\n    var xs = [1]\n    defer t(*xs)\n}\nf()\n");
  EXPECT(ctx, !r.compileOk);
  free(r.out);
}

TEST(generatorTryAcrossYield) {  // Task 8：try 记录跨挂起/恢复存活——恢复后 throw 由挂起前 catch 捕获
  RunResult r = runSrc(
      "func g() {\n"
      "    try {\n"
      "        yield 1\n"
      "        throw ValueError(\"after\")\n"
      "    } catch e { yield \"c:\" + e.msg }\n"
      "}\n"
      "var it = g()\nprint(next(it))\nprint(next(it))\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "1\nc:after\n", r.out);
  free(r.out);
}

TEST(generatorDeferOnExhaust) {  // Task 7 钉：末次恢复片内注册（defer 后即耗尽）——无跨挂起迁移参与
  RunResult r = runSrc(
      "func g() {\n    yield 1\n    yield 2\n    defer print(\"d\")\n}\n"
      "var it = g()\nprint(next(it))\nprint(next(it))\nprint(next(it))\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "1\n2\nd\nnil\n", r.out);
  free(r.out);
}

TEST(generatorDeferAcrossYield) {  // Task 8：defer 先注册、跨挂起存活（迁移）、耗尽时执行（T017 耗尽 next → nil）
  RunResult r = runSrc(
      "func g() {\n    defer print(\"dd\")\n    yield 1\n    yield 2\n}\n"
      "var it = g()\nprint(next(it))\nprint(next(it))\nprint(next(it))\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "1\n2\ndd\nnil\n", r.out);
  free(r.out);
}

TEST(generatorFinallyAcrossYield) {  // Task 8：finally 跨挂起——恢复后未捕获异常 unwind 时 finally 先跑再外抛
  RunResult r = runSrc(
      "func g() {\n    try {\n        yield 1\n        throw ValueError(\"x\")\n    } finally { print(\"fin\") }\n}\n"
      "var it = g()\nprint(next(it))\ntry { print(next(it)) } catch e { print(\"caught:\" + e.msg) }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "1\nfin\ncaught:x\n", r.out);
  free(r.out);
}

TEST(generatorUncaughtThroughYield) {  // Task 8：恢复后未捕获异常 → 终止协程 + 穿透 next 外抛（记录已随 unwind 消费）
  RunResult r = runSrc(
      "func g() {\n    try { yield 1; throw ValueError(\"boom\") } catch TypeError { yield 9 }\n}\n"
      "var it = g()\nprint(next(it))\ntry { next(it) } catch e { print(\"out:\" + e.msg) }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "1\nout:boom\n", r.out);
  free(r.out);
}

TEST(generatorRethrowInCatchAcrossYield) {  // Task 8：inCatch 相位跨挂起——恢复后重抛直入 finally（不自捕获）
  RunResult r = runSrc(
      "func g() {\n    try {\n        throw ValueError(\"first\")\n    } catch e {\n"
      "        yield \"in-catch:\" + e.msg\n        throw ValueError(\"rethrow\")\n"
      "    } finally { print(\"fin\") }\n}\n"
      "var it = g()\nprint(next(it))\ntry { next(it) } catch e { print(\"out:\" + e.msg) }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "in-catch:first\nfin\nout:rethrow\n", r.out);
  free(r.out);
}

TEST(generatorDeferAcrossYieldHeapPressure) {  // GC 压力（1B 阈值）：挂起期 defer 表经协程 markChildren 常驻
  RunResult r = runSrcGcStress(
      "func g() {\n    defer print(\"dd\")\n    yield 1\n    yield 2\n}\n"
      "var it = g()\nprint(next(it))\nprint(next(it))\nprint(next(it))\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "1\n2\ndd\nnil\n", r.out);
  free(r.out);
}

TEST(catchThenDirectSlotErrorFresh) {  // Task 9：已捕获遗留 curExc 不污染后续直写槽错误
  //（resume 清 curExc 恢复"非 nil = 进行中"不变量——否则 iterErr 直写槽物化被跳过，陈旧异常被分发）
  RunResult r = runSrc(
      "func d() { try { throw ValueError(\"v\") } catch e { print(\"first:\" + e.msg) } }\n"
      "func it() {\n    var l = [1]\n    var g = func(){ for x in l { l.append(9); yield x } }()\n    next(g)\n    try { next(g) } catch e { print(\"second:\" + e.str()) }\n}\n"
      "d()\nit()\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "first:v\nsecond:IteratorError: list modified during iteration\n", r.out);
  free(r.out);
}

TEST(finallyThenDirectSlotErrorFresh) {  // Task 9：finally 直入点 curExc 清除（catch 点的姊妹路径）
  // 形态：finally 体内触发直写槽错误（list 迭代中变更、体内未捕获）→ 外层 catch 须见
  // IteratorError（07 §3：finally 内异常覆盖进行中的退出）而非直入时遗留的陈旧 ValueError
  RunResult r = runSrc(
      "func f() {\n"
      "    try {\n"
      "        throw ValueError(\"v\")\n"
      "    } finally {\n"
      "        var l = [1]\n"
      "        var g = func(){ for x in l { l.append(9); yield x } }()\n"
      "        next(g)\n"
      "        next(g)\n"
      "    }\n"
      "}\n"
      "try { f() } catch e { print(\"out:\" + e.str()) }\n");
  EXPECT(ctx, r.compileOk);
  EXPECT(ctx, !r.hasError);
  EXPECT_STREQ(ctx, "out:IteratorError: list modified during iteration\n", r.out);
  free(r.out);
}

int main(int argc, char** argv) {
  TestCtx ctx = {0};
  int only = argc > 1 ? atoi(argv[1]) : -1;
  typedef void (*TestFn)(TestCtx*);
  const TestFn tests[] = {
      excClassTree,
      excBuiltinLookup,
      excGlobalLookupRuns,
      excConstructAndMsg,
      excConstructDefaultAndReject,
      excReprForm,
      excCustomSubclass,
      excSubclassStrPrecedence,
      excUserReprPrecedence,
      excNonStringMsg,
      excNestedMsgForm,
      excMethodFallbackArity,
      excSelfMsgCycle,
      excDeepMsgChain,
      throwUncaught,
      throwArbitraryValueUncaught,
      throwSyntaxGuard,
      throwTraceLines,
      throwTraceAttached,
      errorUnwindResumeCatch,
      nativeErrorRaisesRealException,
      nativeErrorMissingKeyText,
      nativeExcInstanceOpPath,
      nativeBerrRaisesRealException,
      catchByType,
      catchMultiType,
      catchPropagate,
      catchSubclassMatch,
      catchBindAndUnbound,
      catchUncaughtStillExits,
      throwTraceLinesCaught,
      catchUserClassAndRethrowLine,
      setupCallArityCatchable,
      returnInsideTry,
      breakAcrossTry,
      bareThrowReraise,
      catchUnderHeapPressure,
      finallyRunsOnAllPaths,
      finallyOverridesReturn,
      finallyOverridesThrow,
      rethrowInCatchRunsFinally,
      returnThroughFinally,
      reraisePreservesTrace,
      catchTypedWithBind,
      breakAcrossFinallyRejected,
      continueAcrossFinallyRejected,
      finallyNestedTry,
      excNameTableSync,
      pushTryExtWidened,
      pushTryExtWidenedFinally,
      rethrowErrLinePreserved,
      finallyUnderHeapPressure,
      deferLifo,
      deferRunsBeforeCatch,
      deferExceptionChain,
      deferReplacesReturnValue,
      deferBeforeUpvalueClose,
      deferArgSnapshot,
      deferMethodCall,
      deferNativeMethodBound,
      deferModuleLevelRejected,
      deferNonCallRejected,
      deferWithArgsSnapshotOrder,
      deferUnderHeapPressure,
      deferFinallyOrder,
      deferReturnValueRooted,
      deferReturnValueUnderNestedGc,
      deferInLoopPerIteration,
      deferSuperMethod,
      deferSpreadRejected,
      generatorTryAcrossYield,
      generatorDeferOnExhaust,
      generatorDeferAcrossYield,
      generatorFinallyAcrossYield,
      generatorUncaughtThroughYield,
      generatorRethrowInCatchAcrossYield,
      generatorDeferAcrossYieldHeapPressure,
      catchThenDirectSlotErrorFresh,
      finallyThenDirectSlotErrorFresh,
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
