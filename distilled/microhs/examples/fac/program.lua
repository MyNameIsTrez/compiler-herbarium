local function fact(n)
  local function go(k, acc)
    if k < 2 then
      return acc
    end
    return go(k - 1, acc * k)
  end
  return go(n, 1)
end
print(fact(6))
