local function sum_to(n, start, step)
  local sum = start
  local i = 0
  local cond = i < n
  while cond do
    local old = sum
    sum = old + step
    sum = i + sum
    sum = sum + i
    i = i + 1
    cond = i < n
  end
  return sum
end
print(sum_to(4, 0, 1))
print(sum_to(3, 0.0, 1.5))
print(sum_to(4, 0.0, 1.0))
