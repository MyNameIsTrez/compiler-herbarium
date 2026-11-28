-- Ravi would annotate sum and i as integer; lua5.4 cannot parse annotations, so the typed
-- source of this example is the builder in main.c and this file is the same program in Lua.
local sum = 0
for i = 1, 10 do
  sum = sum + i
end
print(sum)
