class Ver {
    func __init__(major, minor) { this.major = major; this.minor = minor }

    func __lt__(o) -> this.major < o.major || (this.major == o.major && this.minor < o.minor)

    func __eq__(o) -> this.major == o.major && this.minor == o.minor

    func __repr__() -> "${this.major}.${this.minor}"
}

var a = Ver(1, 2)
var b = Ver(1, 3)
var c = Ver(1, 2)
print(a < b)
print(b < a)
print(a > b)
print(a >= c)
print(a <= c)
print(a != b)
print(a != c)
