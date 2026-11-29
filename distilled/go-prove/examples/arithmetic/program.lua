-- The entry function takes one argument. The run fixes it at 0, but prove sees an unknown value,
-- which is what keeps its limits unbounded.
local function main(n)
  local sum = (2 + 3) * 4 - 6
  -- Values whose result nothing reads. prove flows limits through them all the same.
  local unused_a = (n - 2) * 3 + n
  local unused_b = n // 2
  local unused_c = 2 - 6
  local unused_d = 2 - n
  local unused_e = 2 // (n - 2)
  print(sum)
end
main(0)
