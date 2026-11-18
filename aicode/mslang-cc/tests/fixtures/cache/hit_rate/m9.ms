// T025 hit_rate: module 9 of 10 (func + class + const for cache-hit execution)
class Box9 {
    var v = 9

    func get() -> this.v
    static func make() -> Box9()
}

func tag9() -> "m9"

var const9 = 100 + 9
