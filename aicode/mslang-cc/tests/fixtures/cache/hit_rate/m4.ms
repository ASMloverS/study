// T025 hit_rate: module 4 of 10 (func + class + const for cache-hit execution)
class Box4 {
    var v = 4

    func get() -> this.v
    static func make() -> Box4()
}

func tag4() -> "m4"

var const4 = 100 + 4
