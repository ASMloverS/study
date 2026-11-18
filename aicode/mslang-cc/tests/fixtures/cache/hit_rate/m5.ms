// T025 hit_rate: module 5 of 10 (func + class + const for cache-hit execution)
class Box5 {
    var v = 5

    func get() -> this.v
    static func make() -> Box5()
}

func tag5() -> "m5"

var const5 = 100 + 5
