// T023 错误点映射：既有错误槽路径全部抛真实异常（除零/缺键/越界/迭代违约 → 四类内置）
// 注：迭代违约用 list（set 迭代无版本守卫——既有语义）
func d() { try { print(1 / 0) } catch e { print(e.str()) } }
func k() { var m = {}; try { print(m["x"]) } catch e { print(e.str()) } }
func i() { var l = [1]; try { print(l[5]) } catch e { print(e.str()) } }
func it() {
    var l = [1]
    var g = func(){ for x in l { l.append(9); yield x } }()
    next(g)
    try { next(g) } catch e { print(e.str()) }
}
d()
k()
i()
it()
