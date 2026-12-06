// preempt.ms —— 两个热循环 G（各自只写己方计数）在时间片下都推进完成
var a = 0
var j = go func() {
    var b = 0
    for i in range(200000) {
        b += 1
    }
    return b
}()
for i in range(200000) {
    a += 1
}
print(a, await j)
