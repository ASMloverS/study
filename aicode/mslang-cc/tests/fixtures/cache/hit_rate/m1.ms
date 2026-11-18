// T025 hit_rate: module 1 of 10 (func + class + const for cache-hit execution)
class Box1 {
    var v = 1

    func get() -> this.v
    static func make() -> Box1()
}

func tag1() -> "m1"

var const1 = 100 + 1
