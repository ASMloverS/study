// 分代 + major 混合压力（T027 §5.2）：全局容器长期持有晋升对象，循环中确定性"断链"
// 制造 old 垃圾；.env 压低 pacer 下限 → Debug 时限内触发多轮并发 major
// T028：GC 线程首次调度在 E-core 上可延迟数十 ms（共享 vCPU 的 CI 更长），只有该线程能置 markIdle，故余量须达秒级；原 6000 次规模余量仅 1 轮
var keep = []
var sink = 0
for i in range(60000) {
    keep.append({"id": i, "tag": "t" + str(i % 13), "items": [i, i * 2]})
    if i % 3 == 0 {
        sink = sink + len(keep)
    }
    if i % 7 == 5 && len(keep) > 2 {
        keep[(i * 5) % len(keep)] = nil
    }
    if i % 4 == 0 {
        keep.append("s" + str(i % 5))
    }
}
var filled = 0
var total = 0
for v in keep {
    if v is nil { continue }
    filled = filled + 1
    if type(v) == "string" {
        total = total + len(v)
    } else {
        total = total + v["id"] + len(v["items"])
    }
}
print(filled)
print(total)
print(sink)
