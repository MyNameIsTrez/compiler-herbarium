-- The entry has no assignment, so the conventional loop example is the same
-- sum written with a tail-recursive helper.
local function sum(i, acc)
  if i < 11 then
    return sum(i + 1, acc + i)
  end
  return acc
end

print(sum(1, 0))
