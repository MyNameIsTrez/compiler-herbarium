local function id(x)
  return x
end
local a = id(1)
local b = 2
local c = 3
local d = 4
local n = 0
while n < 4 do
  a = a + b
  b = b + c
  c = c + d
  d = d + 1
  n = n + 1
end
print(a)
print(b)
print(c)
print(d)
