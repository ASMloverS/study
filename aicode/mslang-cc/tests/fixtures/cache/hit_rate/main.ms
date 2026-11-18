// T025 hit_rate: >=9 of 10 module cache hits on second run (DoD >90%)
from "m1" import { Box1, tag1, const1 }
from "m2" import { tag2 }
from "m3" import { tag3 }
from "m4" import { tag4 }
from "m5" import { tag5, const5 }
from "m6" import { tag6 }
from "m7" import { tag7 }
from "m8" import { tag8 }
from "m9" import { tag9 }
from "m10" import { Box10, tag10 }
print(tag1(), tag2(), tag3(), tag4(), tag5())
print(tag6(), tag7(), tag8(), tag9(), tag10())
print(Box1().get(), Box10.make().get())
print(const1 + const5)