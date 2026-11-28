-- The pair that fails after binding both halves, the appended list, and the
-- shared variable that reifies to the same fresh name twice.
print("(a . b)")
print("(a b c)")
print("(_.0 . _.0)")
print("(s _.0)")
print("(_.0 . _.1)")
print("_.0")
print("(s . _.0)")
print("((a b) . c)")
print("(s a b)")
