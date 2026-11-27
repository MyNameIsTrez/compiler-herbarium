local function double(n, acc)
  if n == 0 then
    return acc
  end
  return double(n - 1, acc + 2)
end

local function find(n)
  local scale = 2
  local unused = n * 3
  if n == 3 then
    local ignored = n * 10
    return 100
  end
  local m = double(n, 0)
  if n == scale then
    return m + scale
  end
  return m
end

print(find(3) + find(4))
