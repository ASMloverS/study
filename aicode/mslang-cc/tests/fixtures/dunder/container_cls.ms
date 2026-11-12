class Stack {
    func __init__() { this.xs = [] }

    func __len__() -> len(this.xs)

    func __contains__(x) -> x in this.xs

    func __getitem__(i) -> this.xs[i]

    func __setitem__(i, v) { this.xs[i] = v }

    func push(v) { this.xs.append(v) }
}

var s = Stack()
s.push(1)
s.push(2)
s.push(3)
print(len(s))
print(2 in s)
print(9 in s)
print(s[0])
print(s[-1])
s[0] = 10
print(s[0])
