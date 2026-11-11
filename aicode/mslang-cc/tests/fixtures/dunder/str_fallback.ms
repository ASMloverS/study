class Point {
    var x, y

    func __init__(x, y) {
        this.x = x
        this.y = y
    }

    func __repr__() -> "Point(${this.x}, ${this.y})"
}

class Bare {
    func __init__() {}
}

print(str(Point(1, 2)))
print(repr(Point(3, 4)))
var b = Bare()
print(str(b) != "Bare()")
