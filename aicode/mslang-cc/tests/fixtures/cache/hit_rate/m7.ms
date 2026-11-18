// T025 hit_rate: module 7 of 10 (func + class + const for cache-hit execution)
class Box7 {
    var v = 7

    func get() -> this.v
    static func make() -> Box7()
}

func tag7() -> "m7"

var const7 = 100 + 7
