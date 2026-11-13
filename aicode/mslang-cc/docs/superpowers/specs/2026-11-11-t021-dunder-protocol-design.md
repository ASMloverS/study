# T021 dunder 全协议 — 设计规格

- 日期: 2026-11-11
- 任务: docs/tasks/T021-dunder-protocol.md（P5，依赖 T020）
- 分支: feature/t021-dunder-protocol（worktree .worktrees/t021-dunder-protocol）
- 状态: 已评审通过（用户确认三项决策：协议面统一、全量 vm 化、按文档推导式）
- 设计文档: docs/language/06-classes.md §5 §7、03-expressions.md §6 §9、02-types.md §6 §7

## 1. 决策记录

| 决策点 | 选择 | 备选（否决原因） |
|--------|------|------------------|
| 「虚拟 dunder 表」落地程度 | 协议面统一：dunder.c 作唯一协议分派面（实例慢路径 + map/set/str/hash 钩子），语义路径统一；原生注册表机制留 T034 实际需要时再加 | 完整 per-type 原生注册表：内置快路径已存在，表在 T021 内几乎无调用者，属投机机制 |
| 容器递归 `__eq__` | 全量 vm 化：msDunderEqual 深相等族逐层 vm 化，[v1]==[v2]、v in list、list.index、map 值比较均走 `__eq__` | 仅顶层：与 02 §6「容器递归」相悖，v==w 真 而 [v]==[w] 假的不一致埋坑 |
| 推导比较混合类型边界 | 按文档推导式：`a>b ≡ b<a`（需右实例持 `__lt__`）、`a>=b ≡ !(a<b)`（用左实例）；混合类型不满足推导前提 → TypeError（同 Python） | 混合类型也推导：推导链不闭合（> 与 <= 互相定义），需人为规定优先级且与 Python 分歧 |
| map/set 协议接入架构 | dunder.c 独立 vm-ful 副本面：自带重启式探测（操作 MsObjMap 公开字段）；纯面 msObjMap*/msValueHash/msValueEqual 原样保留 | map API 全面 vm 化：波及 ~40 src + ~60 测试调用点，纯字符串键表被迫持 vm；实例 hash 缓存：偏离 Python 语义且 instantiation 付税 |
| dunder 名解析 | 每次慢路径 msInternBytes 查 intern 表（永久代，命中纯哈希），不预缓存 | VM 持 dunder 名表：慢路径本已昂贵（map 查找+方法调用），缓存收益可忽略；T022 IC 统一优化 |
| `MS_DEFM_DUNDER`（T020 预留位） | 不消费：dunder 方法即普通 methods 表项，按名经 msClassFindAttr 查找 | 单独 dunder 表：查找路径分裂，收益无 |
| `__delitem__` | v1 无 ms 语法触发点（del 仅 map.remove/xs.remove 形态），不在 VM 接线；文档标注供 T033 C API / 容器子类 | 强行接 del 语法：超出文档范围 |

## 2. 组件设计

### 2.1 协议分派层（新增 src/vm/dunder.c/.h）

公开内部接口（非 ms.h；T034+ stdlib 复用点——原生类运算符行为届时经本面注册）：

```c
// 三态：MISS=无该 dunder（调用方走自身兜底）/ OK=*out 已置 / ERR=错误槽已置
typedef enum { MS_DU_MISS = 0, MS_DU_OK, MS_DU_ERR } MsDuStatus;

// 运算符（03 §6 映射）：左实例查 MRO 调用；左无 dunder → MISS；左非实例右实例 → ERR TypeError
MsDuStatus msDunderBinary(MsVM*, MsBinOp op, const MsValue* a, const MsValue* b, MsValue* out);
MsDuStatus msDunderUnary(MsVM*, bool invert, const MsValue* a, MsValue* out);  // __neg__ / __invert__

// vm-ful 深相等（02 §6）：实例 __eq__（结果真值化；无则引用比较），容器递归；跨类型 false，永不出 TypeError
bool msDunderEqual(MsVM*, const MsValue* a, const MsValue* b, bool* out);
// 有序比较（§4 表推导）：不可比较 ERR TypeError
MsDuStatus msDunderOrder(MsVM*, MsCmpOp k, const MsValue* a, const MsValue* b, bool* out);

// hash（02 §7/06 §7）：实例须 __eq__+__hash__ 齐备，调 __hash__ 数值归一；缺一 UNHASHABLE
MsHashStatus msDunderHash(MsVM*, const MsValue* v, ms_u64* out);

// vm-ful map/set 面（探测实现于本模块，MsObjMap 公开字段直操作）
MsMapOp msDunderMapGet/Put/Remove(MsVM*, ...);
MsMapOp msDunderSetAdd/Has/Remove(MsVM*, MsObjSet*, const MsValue* v);

// 通用调用助手：len/contains/getitem/setitem/str/repr/iter/next/call 内部共用
MsDuStatus msDunderInvoke(MsVM*, const MsObjInstance*, const char* name, size_t len,
                          const MsValue* argv, int32_t argc, MsValue* out);
```

MsBinOp/MsCmpOp 为 vm.c 现有 BinArith 与比较种类的提格枚举（dunder.h 定义，vm.c 复用）。

### 2.2 VM 慢路径接入（src/vm/vm.c）

- `arithBinary` 数值 miss 后接 `msDunderBinary`；opcode 层内置快路径（list+list、set 集、string concat 等）不动——实例无快路径，直接落慢路径。
- `OP_COMPARE_EQ/NE` → `msDunderEqual`；`OP_IS` 不变（纯同一性）；`ORDERED_COMPARE_CASE` → `msDunderOrder`（错误措辞沿用现格式）。
- `OP_UNARY_NEG/INVERT` 实例分支 → `msDunderUnary`；`OP_UNARY_NOT` 不可重载（03 §6）不动。
- `OP_IN`：右实例 → `__contains__`；map/set 分支改 `msDunderMapGet`（实例探测键/槽键）。
- `OP_GET_INDEX`：obj 实例 → `__getitem__`；slice 操作数转 `(start, stop, step)` 3 元组（省略位 nil，step 省略补 1；负索引用户自理）。
- `OP_SET_INDEX`：实例 → `__setitem__`（slice 同转 tuple）；由先弹后算改 peek-末弹（调用窗口 root）。
- `OP_BUILD_MAP/BUILD_SET`、map/set 值源拷贝：put/add 改 vm-ful 面。
- `OP_CALL` 实例被调：MRO 查 `__call__` → 栈形 `[inst,a1..an] → [fn,inst,a1..an]`（复用 `__init__` 装配纪律）；无 → TypeError not callable。

### 2.3 深相等与形态（src/vm/value.c）

- 新增 vm-ful 深相等族 `msValueEqualVm`（list/tuple/map/set 逐元素递归 + 实例 `__eq__`），纯 `msValueEqual` 保留（OP_IS、C 内部字符串键表）；`listIndexOf`、map/set 探测、tuple/list 的 index/count 等 用户值路径切 vm-ful。
- `strFormDepth`/`reprFormDepth` 实例分支：`__str__`（仅 str 侧）/`__repr__`，返回值须 string 否则 TypeError；未定义回落默认形态 `<ClassName instance at 0x%p>`（补地址，超长类名沿用截断钳制）。插值 FORMAT_STRING 已走 msValueStrForm，一处改动全覆盖（03 §9 = str 规则）。
- 容器形态函数（seqForm/mapForm/setForm）改按下标重取 items/count（不跨元素调用持指针）——元素 `__repr__` 用户代码可变容器。

### 2.4 内置函数与迭代（src/vm/builtins.c、src/obj/obj_iter.c）

- `str/repr`：实例路径（经 value.c 形态函数自动获得）；`hash`：实例走 `msDunderHash`（齐备规则）；`len`：实例 → `__len__`（返回须 I64）；`iter`：实例 → `__iter__` 调用；`next`：实例 → `__next__`（nil 即耗尽）；`callable`：实例 MRO 含 `__call__` 真；class → 真（T017 注释遗留一并补）。
- `msIterFromValue`：实例有 `__iter__` → 调用，返回值原样为迭代器（通常 return this）；`FOR_ITER`：实例迭代器 → 调 `__next__`。for/推导式/iter()/enumerate 等 全部经此两点。
  - Errata（Task 7 评审确认）：最终实现为三点接入——适配器/消费者（enumerate/zip/sum/set/sorted 等）经 `msIterNext`（obj_iter.c）第三分派点推进实例源 `__next__`，否则其源实例会被误投为迭代器壳。

## 3. 再入与 GC 纪律

1. 探测重启循环：快照 cap/usedCount；候选槽 key 与探测 key 拷贝压栈 root 后调 `__eq__`；返回后校验快照未变、槽仍 ACTIVE、槽 hash 未变——失守整体重启（不设上限，同 CPython）。
2. 非移动 GC：C 局部 MsValue 跨调用稳定；跨 `__eq__`/`__hash__` 调用不持 slots 槽指针（再哈希 realloc），一律下标重取。
3. 操作数 root：dunder 调用统一经 `msVmCallValue`（callee+argv 压栈即 root，call.c 契约）。
4. hash 时序：入表前先 `msDunderHash`；槽 hash 缓存（MsMapSlot.hash）与再哈希沿用——`__hash__` 每次 map 操作至多一次（同 CPython，无实例级缓存）。

## 4. 语义规则表

| 类别 | 规则 |
|------|------|
| 算术/位/一元 | 左实例有 dunder → 调用（结果原样）；无 → TypeError；左非实例右实例 → TypeError（无反射，`1+v`/`"a"+v` exit 1 + stderr） |
| `==`/`!=` | msDunderEqual 深相等；`__eq__` 结果真值化，`!=` 取反；跨类型 false；无 `__eq__` = 引用比较 |
| `<` | 左实例 `__lt__`；否则 TypeError |
| `>` | 左实例 `__gt__`，否则右实例 `__lt__(b,a)`，否则 TypeError |
| `>=` | 左实例 `__ge__`，否则 `!__lt__(a,b)`，否则 TypeError |
| `<=` | 左实例 `__le__`，否则 `!__lt__(b,a)`，否则 TypeError |
| 左数值×右实例（有序） | TypeError（数值侧永不调实例 dunder） |
| hash | `__eq__`+`__hash__` 齐备可哈希；缺一 TypeError unhashable；`__hash__` 返回须数值塔成员 |
| str/repr | `__str__`→`__repr__`→默认形态；返回非 string TypeError |
| 容器 | `__len__` 须返 I64；`__getitem__/__setitem__` slice 转 3 元组；`__delitem__` 不接线 |
| 迭代 | `__iter__` 返回迭代器；`__next__` nil 表耗尽 |
| 调用 | `instance(...)` → `__call__`；callable() 含 class |

## 5. 错误处理

- dunder 内用户错误：hasError 逐层 MS_DU_ERR 上抛，opcode 层 RUNTIME_ERROR 收口。
- `__hash__` 非数值 / `__str__`/`__repr__` 非 string / `__len__` 非 I64 → TypeError（措辞含 dunder 名）。
- OOM/StackOverflow 沿用既有槽位置位契约。

## 6. 测试策略

- C 单测 `tests/unit/test_dunder.c`：任务表 11 行全覆盖（C 直构 class/instance 验证三态 + 脚本源码跑 VM 验证 opcode 慢路径）。
- ms fixtures `tests/fixtures/dunder/`：vector / iterable / container_cls / call_callable / no_reflect（stderr+exit 1）/ derive_cmp / str_fallback / deep_eq。
- 回归门禁：161 既有测试全绿（纯面不动是关键论据）。

## 7. 不做

- 运算符反射（`__radd__` 族）、property/元类/装饰器、`__del__`（06 §8）
- 慢路径缓存 / IC（T022）；原生 dunder 注册表（T034）
- `__delitem__` VM 接线（v1 无 del 实例语法触发点）
