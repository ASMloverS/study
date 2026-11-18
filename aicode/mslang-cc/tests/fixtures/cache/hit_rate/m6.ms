// T025 hit_rate: module 6 of 10 (func + class + const for cache-hit execution)
class Box6 {
    var v = 6

    func get() -> this.v
    static func make() -> Box6()
}

func tag6() -> "m6"

var const6 = 100 + 6
