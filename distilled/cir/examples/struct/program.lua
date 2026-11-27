local function sum_pair(p)
  return p.a + p.b
end

local function add_n(n, p)
  return n + p.a + p.b
end

local function first_x(q)
  return q.x
end

local function make_big(a, b, c)
  if a < b then
    return { a = a, b = b, c = c }
  else
    return { a = b, b = a, c = c }
  end
end

local function total(t)
  if t.a < t.b then
    return t.a + t.b + t.c
  else
    return t.a * t.b + t.c
  end
end

local function unused(t)
  return 3
end

local function bump(x)
  return x + 1
end

local function twice(y)
  return bump(y) + bump(y)
end

local p = { a = 3, b = 4 }
local s = sum_pair(p)
print(s)

print(add_n(10, p))

print(s == 7 and 42 or 43)
local code = s == 7 and 1 or 0
if code == 0 then
  print(10)
elseif code == 1 then
  print(11)
else
  print(12)
end

print(math.floor(first_x({ x = 2.0, y = 0.0 })))

local big
if s == 7 then
  big = make_big(1, 2, 3)
else
  big = make_big(3, 2, 1)
end
print(total(big))

print(unused({ a = 5, b = 6, c = 7 }))

print(twice(5))

if 2 == 2 then print(7) else print(8) end
if 2 < 1 then print(8) else print(9) end
print((2 < 3) and 5 or 6)
print((3 < 2) and 5 or 6)
