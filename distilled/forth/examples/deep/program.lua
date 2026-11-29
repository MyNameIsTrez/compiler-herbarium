local function sum(n)
  if n == 0 then
    return 0
  end
  return sum(n - 1) + n
end
print(sum(120))
