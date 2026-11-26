// 短命对象搅动：minor 回收主战场（T026 任务书 §5.2）
var sink = 0
for i in range(100000) {
    var l = [i, i + 1, i + 2]
    var m = {"k": i}
    sink = sink + l[1] + len(m)
}
print(sink)
