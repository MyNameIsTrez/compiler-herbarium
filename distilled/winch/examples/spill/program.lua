local a = 1
local b = 2
local c = 3
local d = 4
local e = 5
local f = 6
local g = 7
local h = 8
local half = 1.5
local other = 2.5
local n = 0
print(a + ((b * c) + ((d * e) + (f * g))))
local function twice(v)
  return v * 2
end
local function show(v)
  print(v)
end
local function id(v)
  return twice(v)
end
show(id(a))
twice(a)
if half < other then
  n = n + 1
end
if half == other then
  n = n + 3
end
if a == b then
  n = n + 5
end
local t = 0
a, t = b + c, a
local u = 0
u = t
print(a * 10 + t + n + u)
