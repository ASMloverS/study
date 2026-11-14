class Box {
    func noop() -> 0
}

func fill(b) {
    b.f0 = 0
    b.f1 = 1
    b.f2 = 2
    b.f3 = 3
    b.f4 = 4
    b.f5 = 5
    b.f6 = 6
    b.f7 = 7
    b.f8 = 8
    b.f9 = 9
    b.f10 = 10
    b.f11 = 11
}

var boxes = []
for i in range(100) {
    var b = Box()
    fill(b)
    boxes.append(b)
}

var total = 0
for i in range(100) {
    var b = boxes[i]
    total = total + b.f0 + b.f1 + b.f2 + b.f3 + b.f4 + b.f5 + b.f6 + b.f7 + b.f8 + b.f9 + b.f10 + b.f11
}
print(total)
print(boxes[0].f11)
print(boxes[99].f8)
