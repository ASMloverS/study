class V {
    func __init__(n) { this.n = n }

    func __repr__() -> "V(${this.n})"

    func __add__(o) -> V(this.n + (type(o) == "V" ? o.n : o))
}

var v = V(1)
print(v + V(2))
print(v + 3)
print(3 + v)
