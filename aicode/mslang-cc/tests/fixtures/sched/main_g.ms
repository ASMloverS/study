// main_g.ms —— 主 G 在调度器骨架上的语义抽样（闭包 / 类 / 生成器 / 异常 / 容器）
func counter() {
    var n = 0
    return func() {
        n += 1
        return n
    }
}
var c = counter()
print(c(), c())

class Point {
    var x, y

    func __init__(x, y) {
        this.x = x
        this.y = y
    }

    func sum() -> this.x + this.y
}
print(Point(2, 3).sum())

func* nums(n) {
    for i in range(n) {
        yield i
    }
}
var g = nums(3)
print(next(g), next(g), next(g))

try {
    throw ValueError("boom")
} catch e {
    print(e.str())
}

var m = {"a": 1, "b": 2}
print(m["a"] + m["b"])
