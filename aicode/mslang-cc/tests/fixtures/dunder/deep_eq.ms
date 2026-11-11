class P {
    func __init__(x) { this.x = x }

    func __eq__(o) -> not (o is nil) && this.x == o.x
}

print([P(1), [P(2)]] == [P(1), [P(2)]])
print({1: P(1)} == {1: P(1)})
print((P(1), P(2)) == (P(1), P(2)))
print([P(1)] == [P(2)])
print(P(1) == 1)
