-- The same two-stage pipeline as the entry: a pointwise mid, then a 1x3 stencil. The entry's
-- dump shows this output computed once by the default nest and once by a nested, fused nest.
local function inval(x, y)
  return (3 * x + 5 * y) % 11
end

local function mid(x, y)
  return inval(x, y) * 2 + 1
end

for y = 1, 6 do
  local row = {}
  for x = 1, 6 do
    row[#row + 1] = (mid(x - 1, y) + mid(x, y) + mid(x + 1, y)) // 3
  end
  print(table.concat(row, " "))
end