cmake_minimum_required(VERSION 3.16)

project(mslang C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

include(cmake/CompilerWarnings.cmake)

# 探测 computed goto：MSVC 从不支持 labels-as-values（cl 忽略 GCC 式 -std 参数，探测恒否），GCC/Clang 依探测结果定义 MS_USE_COMPUTED_GOTO（见 T011 dispatch 双路径）
include(CheckCSourceCompiles)
include(CMakePushCheckState)
cmake_push_check_state()
check_c_source_compiles("
int main(void) {
  static void* table[] = {&&label};
  goto* table[0];
label:
  return 0;
}
" MS_HAVE_COMPUTED_GOTO)
cmake_pop_check_state()
if(MS_HAVE_COMPUTED_GOTO)
  add_compile_definitions(MS_USE_COMPUTED_GOTO=1)
endif()

option(MS_SANITIZERS "Enable ASan+UBSan (GCC/Clang only)" OFF)
if(MS_SANITIZERS AND MSVC)
  message(FATAL_ERROR "MS_SANITIZERS requires GCC/Clang")
endif()
if(MS_SANITIZERS AND NOT MSVC)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=address,undefined -fno-sanitize-recover=all)
  if(WIN32)
    # Windows 上 GNU 前端 clang + MSVC ABI：默认动态 CRT 时链接缺 ucrtd 导入库，且 ucrtbased.dll 与静态 ASan 运行时的 malloc/free 导出冲突；
    # 静态 CRT 下驱动自动补齐 libcmt/libucrt 系且与 ASan 兼容（探测验证），故门禁固定静态 CRT
    set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded$<$<CONFIG:Debug>:Debug>)
    # ASan 红区放大解释器帧（-O0 下 msVmRunFrames 单帧约 78KB），32 层 C 重入守卫（MS_VM_MAX_CALL_DEPTH）
    # 约需 2.7MB 栈，超出 PE 默认 1MB 保留；仅门禁抬高栈保留至 8MB（非 ASan 构建不受影响）
    add_link_options(-Wl,/STACK:0x800000)
  endif()
endif()

option(MS_VM_STATS "Compile VM statistics counters (instr/IC/slab) and env-gated stderr report" ON)
if(MS_VM_STATS)
  add_compile_definitions(MS_VM_STATS=1)
endif()

add_library(ms_common STATIC src/common/common.c)
target_include_directories(ms_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)

add_library(ms_plat STATIC src/plat/plat_thread.c src/plat/plat_time.c src/plat/plat_term.c)  # plat_term：T023 色彩探测
target_include_directories(ms_plat PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(ms_plat PUBLIC ms_common)

# 语言模块占位：空编译单元建库，后续任务按目录向库内追加源文件（见 docs/language/20-architecture.md §4）
foreach(mod IN ITEMS scanner parser binder compiler vm obj gc sched reactor module ms_api stdlib)
  add_library(ms_${mod} STATIC src/${mod}/${mod}.c)
  target_include_directories(ms_${mod} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(ms_${mod} PUBLIC ms_common)
endforeach()

# scanner：占位循环之外追加 T003 起的实际源文件（后续任务按目录继续 target_sources）
target_sources(ms_scanner PRIVATE src/scanner/token.c)

# T009：binder 名称解析/常量折叠；ast 规范化 dump
target_sources(ms_parser PRIVATE src/parser/ast_dump.c)
target_sources(ms_binder PRIVATE src/binder/binder.c)
target_link_libraries(ms_binder PUBLIC ms_parser)

# T010：指令集/Chunk/编译器基础；compiler 消费标注 AST（ast.h）
target_sources(ms_compiler PRIVATE src/compiler/chunk.c src/compiler/compiler.c src/compiler/disasm.c)
# T025：.msc chunk 序列化（21 §7）
target_sources(ms_compiler PRIVATE src/compiler/serialize.c)
target_link_libraries(ms_compiler PUBLIC ms_parser)

# T011/T017：VM 值助手/Tier0 内置全集；vm 消费 chunk（chunk.h/行号表/指令元数据）
target_sources(ms_vm PRIVATE src/vm/value.c src/vm/builtins.c)
target_link_libraries(ms_vm PUBLIC ms_compiler)

# T012：对象头/分配器 + 过渡 GC；obj 分配经 guard（gc）、vm 持有 heap 生命周期
target_link_libraries(ms_obj PRIVATE ms_gc)
target_link_libraries(ms_vm PRIVATE ms_gc)
# T013：vm 持有 intern 表（intern.c 归 ms_obj）；静态库 PRIVATE 依赖仍传递至链接消费者
target_link_libraries(ms_vm PRIVATE ms_obj)
# T024：vm 持有模块注册表生命周期 + dispatch 调用加载器（module.c 归 ms_module）；PUBLIC 传递至单测链接面
target_link_libraries(ms_vm PUBLIC ms_module)

# T013：string 对象核心（FNV-1a 哈希 + UTF-8 扫描；rune/slice/iter/intern 归后续任务）
target_sources(ms_obj PRIVATE src/obj/obj_string.c)
# T013：intern 表（Task 4；开放寻址线性探测 + PERMANENT 代）
target_sources(ms_obj PRIVATE src/obj/intern.c)
# T013：最小 MsObjList 桥（Task 7；split/join 数据面，完整容器归 T014）
target_sources(ms_obj PRIVATE src/obj/obj_list.c)
# T015：tuple 对象（FAM 定长不可变序列 + 惰性 hash 缓存）
target_sources(ms_obj PRIVATE src/obj/obj_tuple.c)
# T015：map 对象（开放寻址 + 墓碑 + 插入序 seq 链 + 数值塔 hash）
target_sources(ms_obj PRIVATE src/obj/obj_map.c)
# T015：set 对象（map 特例占位值 + 集合运算族）
target_sources(ms_obj PRIVATE src/obj/obj_set.c)
target_sources(ms_obj PRIVATE src/obj/obj_iter.c)  # T017：泛化迭代器（MsObjIter 构造/推进/收集）
target_sources(ms_obj PRIVATE src/obj/obj_bigint.c)  # T016：bigint 对象（FAM limb）
# T018：function/closure/upvalue 对象（默认参 FAM + 开放链节点 + 闭包 upvalue 数组）
target_sources(ms_obj PRIVATE src/obj/obj_func.c)
# T019：协程对象（生成器挂起帧：栈快照 + upvalue 重联表）
target_sources(ms_obj PRIVATE src/obj/obj_coroutine.c)
# T020：类对象族 + 实例字段表（Shape 基础版）
target_sources(ms_obj PRIVATE src/obj/obj_class.c src/obj/shape.c)
# T022：slab 对象池（free-list；gc sweep 回收）
target_sources(ms_obj PRIVATE src/obj/slab.c)
# T026：old/perm bump block 分配器（128KB 块链 + 大对象独立块，23-gc §1）
target_sources(ms_gc PRIVATE src/gc/gc_old.c)
# T026：card marking 记忆集（区间注册表 + 卡置位，23-gc §5）
target_sources(ms_gc PRIVATE src/gc/card_table.c)
# T026：young 双半空间 Cheney minor GC（复制/晋升/槽修正/粘性卡，23-gc §3）
target_sources(ms_gc PRIVATE src/gc/gc_young.c)
target_link_libraries(ms_gc PUBLIC ms_plat)  # T027：GC 线程/互斥/单调时钟（gc_mark.c）
target_sources(ms_gc PRIVATE src/gc/gc_stats.c)  # T027：统计埋点（STW 样本环/分位）
target_sources(ms_gc PRIVATE src/gc/gc_mark.c)   # T027：GC 锁与并发基础设施
target_sources(ms_gc PRIVATE src/gc/gc_sweep.c)  # T027：块清扫 / free-list / finalize
target_sources(ms_gc PRIVATE src/gc/weakref.c)  # T027：WeakRef（弱表走查/清理）
target_sources(ms_gc PRIVATE src/gc/handles.c)  # T027：Handle 注册表（C API 稳定根槽）
# T028：调度器骨架（G/M/runq/窃取）与可增长栈。以下 target_link_libraries 构成刻意的静态库循环依赖
# （ms_sched ↔ ms_vm 现即存在；ms_sched ↔ ms_gc 自 Task 5 msSchedMarkRoots 起），符号在最终链接统一解析
target_sources(ms_sched PRIVATE src/sched/stack.c src/sched/worker.c)
target_sources(ms_sched PRIVATE src/sched/future.c)  # T029：Future 对象
target_sources(ms_vm PRIVATE src/vm/spawn.c)  # T029：go 入口 thunk
target_link_libraries(ms_sched PUBLIC ms_vm ms_gc ms_obj ms_plat)
target_link_libraries(ms_vm PUBLIC ms_sched)
target_link_libraries(ms_gc PUBLIC ms_sched)
# T013：string 实例方法表（Task 8；charLen/compareTo 首批，机制 D5 供容器复用）
target_sources(ms_vm PRIVATE src/vm/str_methods.c)
# T018：帧切换调用装配 + upvalue 开放链（Task 2）
target_sources(ms_vm PRIVATE src/vm/call.c)
# T019：生成器挂起/恢复驱动（协程执行面）
target_sources(ms_vm PRIVATE src/vm/generator.c)
# T020：类运行时操作（MRO 线性化/属性查找/实例化公共面）
target_sources(ms_vm PRIVATE src/vm/class_ops.c)
# T021：dunder 协议分派面（慢路径 + hash/eq/形态/迭代/调用协议）
target_sources(ms_vm PRIVATE src/vm/dunder.c)
# T022：内联缓存（注册表 + PIC）
target_sources(ms_vm PRIVATE src/vm/ic.c)
target_sources(ms_vm PRIVATE src/vm/list_methods.c)
target_sources(ms_vm PRIVATE src/vm/iter_methods.c)  # T017：iterator 实例方法表（10 §4）
target_sources(ms_vm PRIVATE src/vm/weakref_methods.c)  # T027：WeakRef.get()
# T015：map/set/tuple 实例方法表（10 §4）
target_sources(ms_vm PRIVATE src/vm/map_methods.c)
target_sources(ms_vm PRIVATE src/vm/set_methods.c)
target_sources(ms_vm PRIVATE src/vm/tuple_methods.c)
# T016：int/bigint 实例方法表（10 §4）
target_sources(ms_vm PRIVATE src/vm/num_methods.c)
# T023：异常系统公共面 + 内置异常类树（07 §2）
target_sources(ms_vm PRIVATE src/vm/errors.c)
target_sources(ms_vm PRIVATE src/vm/exceptions_data.c)
# T024：内置标准库注册表占位（math：pi/e/tau；完整 C 模块归 T034+）
target_sources(ms_module PRIVATE src/module/builtin_libs.c)

# T006：parser 逐 token 拉取，依赖 scanner
target_link_libraries(ms_parser PUBLIC ms_scanner)

# T004：Unicode 类别表再生成（生成物已入库；改脚本/升 Python 后手动构建本目标）
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  add_custom_target(gen_unicode_table
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_unicode_table.py
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    COMMENT "regenerate src/scanner/unicode_table.h"
    VERBATIM)
endif()

add_executable(ms tools/ms.c)
target_link_libraries(
  ms PRIVATE ms_common ms_plat ms_scanner ms_parser ms_binder ms_compiler ms_vm ms_obj ms_gc ms_sched
  ms_reactor ms_module ms_ms_api ms_stdlib
)

enable_testing()
include(cmake/Tests.cmake)
add_subdirectory(tests)
