// T025 hit_rate: module 10 of 10 (func + class + const for cache-hit execution)
class Box10 {
    var v = 10

    func get() -> this.v
    static func make() -> Box10()
}

func tag10() -> "m10"

var const10 = 100 + 10
