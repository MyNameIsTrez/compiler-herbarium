local a = 3
local b = 5
if a < b then
  print(b)
else
  print(a)
end
if 1 then
  print(1)
end
if true then
  print(13)
end
if "text" then
end
if 2.5 then
end
if false then
end
if nil then
end
local i = 0
while i < 3 do
  i = i + 1
end
print(i)
local sum = 0
for k = 1, 4 do
  sum = sum + k
end
print(sum)
for k = 3, 1, -1 do
  print(k)
end
for k = 3, 1 do
  print(k)
end
print(a < b)
local c = a < b
print(c)
print(b and c)
b = b or 7
print(b)
local q = b or 8
print(q)
print(nil or 5)
print(false or 6)
if a < b and b < 10 then
  print(11)
end
print(2 < b)
print(5 < b)
print(a > b)
local f2 = false
f2 = f2 or 8
print(f2)
print(a < b and b < 10 and b > 1)
print(a < b and b < 10 and b > 1 and b < 100)
local r = a < b and 5
print(r)
if a + 1 then
  print(12)
end
print((a < b) or 5)
print(a < 200000)
_ENV["flag"] = b and c
print(_ENV["flag"])
return print(14)