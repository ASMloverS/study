class Multiplier {
    func __init__(k) { this.k = k }

    func __call__(x) -> x * this.k
}

var twice = Multiplier(2)
var triple = Multiplier(3)
print(twice(21))
print(triple(14))
print(callable(twice))
print(callable(Multiplier))

class Plain {
    func hi() -> "hi"
}

print(callable(Plain()))
