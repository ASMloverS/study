class Dog {
    func speak() -> "woof"
}

class Cat {
    func speak() -> "meow"
}

class Cow {
    func speak() -> "moo"
}

class Owl {
    func speak() -> "hoot"
}

var animals = [Dog(), Cat(), Cow(), Owl()]
var sounds = []
for i in range(20) {
    var a = animals[i % 4]
    sounds.append(a.speak())
}
print(sounds[0])
print(sounds[1])
print(sounds[2])
print(sounds[3])
print(len(sounds))
