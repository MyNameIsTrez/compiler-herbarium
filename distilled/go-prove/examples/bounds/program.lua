local a = {10, 20, 30, 40, 50}
local sum = 0
for i = 0, #a - 1 do
  sum = sum + a[i + 1]
end
print(sum)
