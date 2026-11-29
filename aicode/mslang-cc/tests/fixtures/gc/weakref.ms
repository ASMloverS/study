// WeakRef：存活期 get() 为原对象；断强引用 + 强制 full 后 get() 为 nil（T027 §5.2）
var o = {"k": 1}
var w = WeakRef(o)
print(w.get() is o)
o = nil
for _ in range(1) { o = nil }  // 回边安全点：MS_FORCE_GC=1 强制 full（runtime.gc() 归 T036）
print(w.get())
