-- A 3x3 box filter over an 8x8 output. The input area the filter needs is one pixel larger
-- than the output in each direction, which is what the bounds stage of the entry prints.
local function inval(x, y)
  return (7 * x + 3 * y + 50) % 10
end

for y = 0, 7 do
  local row = {}
  for x = 0, 7 do
    local sum = 0
    for dy = -1, 1 do
      for dx = -1, 1 do
        sum = sum + inval(x + dx, y + dy)
      end
    end
    row[#row + 1] = sum // 9
  end
  print(table.concat(row, " "))
end