local n = 6
local k = 4
local total
if n == 6 then
  total = n * 3 + 1 + k
else
  total = n * 3 + 1 + k
end
for i = 1, 4 do
  total = total + (n * 3 + 1 + k) + i * 2
end
print(total)
