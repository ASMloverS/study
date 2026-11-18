// T025 hit_rate: module 2 of 10 (func + class + const for cache-hit execution)
class Box2 {
    var v = 2

    func get() -> this.v
    static func make() -> Box2()
}

func tag2() -> "m2"

var const2 = 100 + 2
