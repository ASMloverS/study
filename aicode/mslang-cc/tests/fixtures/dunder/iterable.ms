class Countdown {
    func __init__(n) { this.n = n }

    func __iter__() -> this

    func __next__() {
        if this.n <= 0 {
            return nil
        }
        this.n = this.n - 1
        return this.n + 1
    }
}

for x in Countdown(5) {
    print(x)
}

var squares = [x * x for x in Countdown(4)]
print(squares)

var it = iter(Countdown(2))
print(next(it))
print(next(it))
print(next(it))
