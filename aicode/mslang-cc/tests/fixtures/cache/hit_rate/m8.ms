// T025 hit_rate: module 8 of 10 (func + class + const for cache-hit execution)
class Box8 {
    var v = 8

    func get() -> this.v
    static func make() -> Box8()
}

func tag8() -> "m8"

var const8 = 100 + 8
