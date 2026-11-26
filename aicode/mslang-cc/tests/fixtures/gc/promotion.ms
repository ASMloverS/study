// 长期存活对象晋升 old：全局容器 + 闭包捕获（T026 任务书 §5.2）
// 闭包捕获循环变量（04 §4：循环变量每轮新建绑定——闭包捕获安全），100 个闭包各持独立闭合 upvalue
var keep = []
for i in range(2000) {
    keep.append([i, "v" + str(i)])
}
var fns = []
for i in range(100) {
    fns.append(func() { return i * 3 })
}
var total = 0
for f in fns {
    total = total + f()
}
print(len(keep))
print(total)
print(keep[0][1])
