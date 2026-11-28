local n = 3
local q = n // 3
local r = 0
if n < 5 then
  r = n * 2
else
  r = q + 1
end
print(r + q)