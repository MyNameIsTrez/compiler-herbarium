local a = 1
local b = 2
local c = 3
local d = 4
local e = 5
local f = 6
local g = 7
local h = 8
local i = 9
local j = 10
local n = 0
local lim = 6
while n < lim do
  a = a + b
  b = b + c
  c = c + d
  d = d + e
  e = e + f
  f = f + g
  g = g + h
  h = h + i
  j = j + 1
  if n < 4 then
    a = a + n
  else
    j = 1.5 + j
  end
  i = j + i
  n = n + 1
end
print(a)
print(b)
print(c)
print(d)
print(e)
print(f)
print(g)
print(h)
print(i)
print(j)
print(n)