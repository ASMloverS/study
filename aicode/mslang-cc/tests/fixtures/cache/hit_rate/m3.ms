// T025 hit_rate: module 3 of 10 (func + class + const for cache-hit execution)
class Box3 {
    var v = 3

    func get() -> this.v
    static func make() -> Box3()
}

func tag3() -> "m3"

var const3 = 100 + 3
