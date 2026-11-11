class Vector {
    func __init__(x, y) { this.x = x; this.y = y }
    func __repr__() -> "Vector(${this.x}, ${this.y})"
    func __add__(o) -> Vector(this.x + o.x, this.y + o.y)
    func __eq__(o) -> this.x == o.x && this.y == o.y
    func __hash__() -> this.x * 31 + this.y
}
var m = {}
m[Vector(1, 2)] = "a"
print(Vector(1, 2) + Vector(3, 4))     // Vector(4, 6)
print(m[Vector(1, 2)])                 // a
