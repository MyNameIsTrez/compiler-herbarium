-- The same value is written in many spellings, so the rules have to fire on e-classes that another
-- spelling already owns: the identity rules subsume back into x's class, congruence turns the
-- enodes built on the merged operands into GVN hits, reassociation folds the constants it creates,
-- and the twelve doublings at the end each union three representations of a class whose operand is
-- the union root the previous doubling made.
local function id(x)
  return x
end

local x = id(7)

-- Three identity rules, each subsuming its enode back into x.
local a = x + 0
local b = x * 1
local c = x - 0
print(a)
print(b)
print(c)

-- Congruence: a, b and c have merged into x, so these are all one class.
print(x << 3)
print(x * 8)
print(a * 8)
print(b * 8)
print(c * 8)

-- The same rules subsume a class whose root is already a union.
print((x * 8) * 1)
print((x * 8) + 0)
print((x * 8) - (x * 8))

-- x - x in two spellings, and a subsume feeding the next rule.
local d = x - x
print(d)
print(a - c)
print(x - d)
print(x + d)

-- Constant propagation on add, sub and mul.
print(2 + 3)
print(9 - 4)
print(2 * 3)
print(5)

-- Reassociation, with p shared by two of the chains.
local p = x + 2
print(p + 3)
print(p + 9)
local r = x + 4
print(r + 5)

-- x * 2 gets three representations.
print(x << 1)
print(x + x)
print(x * 2)
print(x * 2)
print((x * 2) * 4)
print(x * 16)
local six = x * 6
print(six)
print(six * 2)
print(x * (2 - 1))

-- Sixteen doublings, each one multiplying the union root the previous one produced.
local acc = x
for i = 1, 12 do
  acc = acc * 2
  acc = acc + 1
  print(acc)
end