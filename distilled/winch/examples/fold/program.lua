local a = 6
local n = 0
if 2 * 3 + 4 < 10 then
  n = n + 1
else
  n = n + 2
end
if 7 - 3 == 4 then
  n = n + 10
end
if 1.5 < 4.0 then
  n = n + 100
end
if 1.5 == 4.0 then
  n = n + 7
end
n = 2 * a + n
local k = 0
while 1 < 2 do
  k = k + 1
  break
end
while 2 < 1 do
  k = k + 100
end
print(a + n + k)
