-- Ravi would annotate the locals as integer or number; lua5.4 cannot parse annotations, so
-- the typed source of this example is the builder in main.c and this file is the same program
-- in Lua. It shows one + on typed integers, one on typed numbers, and the generic fallback
-- when an operand is any.
local function f(n)
  local nn = nil
  local a = n + 1
  local b = a + 2
  local h = n / 2
  local g = h + 1.0
  local z = 0.0
  local j = a / 2
  local k = h * 2.0
  local m = k - 1.0
  local p = h + n
  local c = n * 2
  local r = n - 1
  local t = h * n
  local ss = h - 1
  local w = p
  local d = ss
  if nn then
  end
  if n then
  end
  if n < 0 then
    print(1)
  end
  if n < 3 then
    b = b + 1
  end
  if m < 4.0 then
    b = b + 1
  end
  for x = 1.0, 3.0 do
    b = b + 1
  end
  for y = 1, 2.5 do
    b = b + 1
  end
  print(a)
  print(m)
  print(p)
  print(r)
  print(t)
  print(z)
  print(j)
  print(c)
  print(n < 3)
  print(n < 0)
  print(n < 6)
  print(n + 1.0)
  print(nn)
  print(t + a)
  print(a - 1)
  print(a * 3)
  print(h / 2.0)
  print(ss)
  return b
end

local function nop()
  return
end

print(f(5))
nop()
print("a")
print("a")
print("b")
print()