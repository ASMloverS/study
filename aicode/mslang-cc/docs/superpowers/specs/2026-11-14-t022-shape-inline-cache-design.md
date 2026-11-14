# T022 Shape 与内联缓存 — 设计规格

- 日期: 2026-11-14
- 任务: docs/tasks/T022-shape-inline-cache.md（P5，依赖 T021）
- 分支: feature/t022-shape-ic（worktree .worktrees/t022-shape-ic）
- 状态: 已评审通过（用户确认三项决策：编译期 CMake 统计开关、VM 注册表承载 IC、MsObjList 溢出存储）
- 设计文档: docs/language/22-object-model.md §6 §9、21-bytecode.md §5

## 1. 决策记录

| 决策点 | 选择 | 备选（否决原因） |
|--------|------|------------------|
| MS_VM_STATS 形态 | 编译期 CMake 开关（默认 ON，全局 add_compile_definitions 保证 vm.h 条件字段跨 TU 一致）；运行时 env `MS_VM_STATS=1` 仅门控退出时 stderr 打印（避免污染普通运行输出） | 运行时开关（默认门禁无法观测统计，违背 DoD）；恒打印（stderr 噪声） |
| IC 槽运行时归宿 | VM 注册表：`{chunk 指针 → IC 块}` 小数组线性扫，块按 nIcSlots 惰性分配零初始化；markRoots 遍历标记；`MsFrame.ic` 缓存块基址（帧切换一次查找，非每指令） | MsObjFunction 承载（模块 main chunk 无函数对象；合成闭包破坏 CLOSURE 的 closure==NULL 错误判定）；Chunk 自持（非 GC 对象，缓存方法值可达性无解） |
| 溢出字段存储 | 复用 MsObjList（槽位 ≥8 惰性分配，index=slot-8；mark/free/push 零新代码） | 裸 MsValue* 数组（新 freeFn + 手写增长，重复造轮子） |
| PIC 键空间 | CALL_METHOD/GET_ATTR 实例接收者以 Shape 指针单键（每类独立转移树 ⇒ Shape 同一 ⇒ 类同一 ⇒ 字段命中与方法解析被 Shape 唯一决定）；类接收者 GET_ATTR 以 Class 指针为键 | Shape+Class 复合键（冗余）；Class 单键（同类不同 Shape 的字段遮蔽方法会错配） |
| icSlot u8 上限 | 0xFF 哨兵 = 不缓存（站点超 254 后走慢路径，语义不变；21-bc-03 有 300+ LOAD_GLOBAL 站点） | EXTENDED_ARG 扩展（复杂度不成比例） |
| .bc 快照影响 | 5 个既有 .bc 快照再生（LOAD_GLOBAL → LOAD_GLOBAL_IC 行文本 + icslots 计数行）——任务书要求的编译器行为变化（21 §4 示例本身即 LOAD_GLOBAL_IC）；语义 .out/.err 快照零变化才是 DoD 真门禁 | 保持旧指令发射（违背任务书） |

## 2. 组件设计

### 2.1 Shape 转移链（src/obj/shape.c/.h 升级，公开 API 不变）

```c
typedef struct MsShape {          // 新 GC 对象类型 MS_OBJ_SHAPE
  MsObj head;
  struct MsShape* parent;         // 转移链父（类种子为 NULL）
  MsObjMap* fields;               // intern 名 → 槽位（I64 值）
  int32_t count;                  // 字段数（含溢出）
  MsObjMap* transitions;          // intern 名 → 子 MsShape*（迁移表）
} MsShape;

typedef struct MsObjInstance {    // 内部布局替换；外部仅经 shape.h API 访问
  MsObj head;
  MsObjClass* klass;
  MsShape* shape;                 // 当前形态（类种子链上节点）
  MsValue inline_[8];             // SBO 内联槽（构造时置 nil）
  MsObjList* overflow;            // 槽位 ≥8 惰性分配；index = slot-8
} MsObjInstance;
```

- msObjClassNew 增播种空 Shape（D6 纪律：构造窗口经 VM 栈临时 root）；klass==NULL 的 C 直构实例分配私有种子。
- msShapeFieldSet miss → 查 transitions：命中即共享转移（inst->shape = child）；未命中建子 Shape（字段表 = 父表拷贝 + 新名→count；子构造期压栈 root，链入父 transitions 后弹出）。同序同名字段 ⇒ 同一子 Shape 指针。
- 实例化预填默认值沿 MRO 顺序走同一转移链 ⇒ 同类实例全量共享 Shape 链；基类字段形状被子类实例复用（共享 S_B2 再延伸）。
- 迁移触点：obj_class.c（构造/markChildren：klass、shape、inline 8 值、overflow）；其余 inst->fields 直访（shape.c/obj_class.c 两处）随内部实现替换，外部调用面（vm.c/class_ops.c/dunder.c）已全部经 shape.h API。

### 2.2 IC 模块（新增 src/vm/ic.c/.h）

```c
typedef enum { MS_IC_EMPTY, MS_IC_FIELD, MS_IC_METHOD, MS_IC_VALUE, MS_IC_GLOBAL } MsIcKind;
typedef struct MsIcEntry {
  MsObj* key;        // Shape*/Class*（GLOBAL: intern 名 MsObjString*）
  MsIcKind kind;
  ms_u16 idx;        // FIELD: 槽位
  MsValue val;       // METHOD/VALUE: 方法函数值/静态值
  void* gslot;       // GLOBAL: globals 槽指针
  ms_u64 gver;       // GLOBAL: 填充时 map 版本号
} MsIcEntry;
typedef struct MsIcSlot { MsIcEntry e[4]; ms_u8 used, next; bool mega; } MsIcSlot;
```

- 命中协议：key 指针相等 + kind 分派。FIELD → 内联/溢出槽现读（不缓存值）；METHOD → 缓存的方法函数值；VALUE → 缓存的静态值；GLOBAL → `gver == map->version && slot->key == key` 双重校验后现读槽值（MsObjMap 增再哈希版本号，唯一移动源；值永不缓存）。
- 4 路 PIC 环形替换：第 5 个不同键 → mega=true、清空条目，此后恒走慢路径不再填充。
- chunk 生命周期约定与常量池 strVm 缓存同款：注册表键为 chunk 指针，chunk 须存活至 msVmFree（现架构成立，文档注记）。

### 2.3 VM 接线（src/vm/vm.c）

- OP_LOAD_GLOBAL_IC（新 handler 替换 trap）：快路径如上；miss → intern + globals 查 → 命中填充；未命中回落 builtin 查（不缓存）→ 否则原错误措辞。OP_LOAD_GLOBAL 保留（C 直构字节码防御路径）。
- OP_GET_ATTR：实例接收者 → Shape 键探测（FIELD 直读 / METHOD 物化 bound（slab 池化）/ VALUE 现取）；类接收者 → Class 键探测（方法值按 06 §3 原样返回）；函数内省与 string/list 静态方法表路径不缓存。miss 落既有慢路径后填充。
- OP_CALL_METHOD：实例接收者 → Shape 键探测；FIELD 命中按槽值类型走既有三分支（native/脚本/TypeError）；METHOD 命中走 this 注入直调；类接收者 → Class 键；非实例非类不缓存。
- OP_GET_SUPER 维持 icSlot 占位不启用（任务书三处 IC 不含它）。
- markRoots 增遍历 icBlocks 标记全部条目 key+val；msVmFree 释放注册表；call.c/vm.c 帧装配处 msIcBlockFor 填 frame->ic。

### 2.4 slab 池（新增 src/obj/slab.c/.h）

- GcHeap 增 MS_SLAB_COUNT 个 free-list 头（池类：UPVALUE / BOUND_METHOD / ITER / STR_ITER / LIST_ITER——迭代器三壳尺寸分别建池，精确尺寸匹配）；free-list 节点即空闲块（next 复用块首字）。
- msSlabAlloc(vm, type, size)：命中弹出 → 重挂全堆链表 + bytes/count 记账 + msVmAllocGuard 同款守卫；未命中 malloc。分配触点切换：call.c 上值捕获、obj.c msObjBoundNew、obj_iter.c 三壳分配。
- sweep：白对象属池类 → msSlabRecycle（摘链、记账递减、入池）代替 free；gcHeapFree 遍历池头一并释放。池对象存活期与堆一致 ⇒ ASan 无悬垂。池类 {type, size} 为静态注册表（编译期常量尺寸）。

### 2.5 编译器与统计

- chunkAddIcSlot(c)：返回 0..254，耗尽返回 0xFF 哨兵（不消耗计数）。发射点：LOAD_GLOBAL→LOAD_GLOBAL_IC（compiler.c:543）、CALL_METHOD 两处（658/969）、GET_ATTR 两处（1000/1221）。反汇编文本格式不变（ic 操作数在布局表内打印，数值 0→n 属正当变化）。
- CMake option MS_VM_STATS 默认 ON：vm->stats（instrs / icHit / icMiss / icMega）+ GcHeap 池计数（alloc/recycle/malloc per pool）。计数点：dispatch 指令数、IC 探测结果、slab 分配路径。env 门控退出打印到 stderr：vm/ic/slab 三行。

## 3. 正确性论据（缓存失效不变式）

| 不变式 | 依据 |
|--------|------|
| Shape 不可变且只追加 | 转移链节点建成后 fields/transitions 仅读；实例加字段 = 指针迁移到子节点 |
| v1 无字段删除、类体完成后方法表稳定 | 任务书 §2 语义透明保证；动态修改方法表不提供（文档注记） |
| globals 唯一移动源 = 再哈希 | 无删除；put 覆盖原位换值不移动；版本号 + 槽键同一性双重校验兜底 |
| klass==NULL C 直构实例跳过 IC | 无类归属 ⇒ 无键；走慢路径 |

### Errata（2026-11-15，Task 1 评审确认）

- §2.1"基类字段形状被子类实例复用（共享 S_B2 再延伸）"不准确：实现为**每类独立空种子**，子类实例沿自身转移链重建基类字段前缀（同构不同链）。对 IC 键控反而更干净（Shape 同一 ⇒ 类同一 严格成立）；代价是每子类重复 O(前缀长度) 个 Shape 节点。
- 内存注记：每 Shape 全量拷贝父 fields map（O(1) 槽位查找的规格取舍），转移链整体保留 O(N²) 表项；常规类规模无虞，病态宽类（N=1000 字段）约 50 万表项随类存活——后续任务如遇宽类场景可考虑懒惰前缀共享（v1 不做）。

## 4. 测试策略

- C 单测 tests/unit/test_shape_ic.c：任务表 6 行全覆盖（Shape 共享/分叉、12 字段溢出、IC 命中计数、5 形态 megamorphic、CALL_METHOD vs GET_ATTR+CALL 语义等价）+ globals 再哈希失效 + slab 计数 + 转移后旧 IC 槽不命中错误槽位。
- fixtures tests/fixtures/ic/：polymorphic.ms（4 类多态循环正确性）、field_growth.ms（100 实例逐增至 12 字段全量验证）——golden 仅含语义输出；命中率断言在 C 单测读 vm->stats。
- 回归门禁：全部既有测试绿 + 5 个 .bc 快照按新指令再生（--update 后人工复核 diff 仅限预期两类行）。
- ASan：build/ 原地重配 MS_SANITIZERS=ON 跑 shape_ic + 冒烟 fixtures，再重配回默认（单可执行文件规则保持）。

## 5. 不做

- GET_SUPER IC、string/list 静态方法表缓存、NaN-boxing、方法表动态修改失效通知、实例化形状直达（预填仍走转移链逐字段）。
