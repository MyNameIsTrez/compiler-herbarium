local a, b, c

a = function(n)
  if n < 1 then
    return 1
  end
  return b(n - 1)
end

b = function(n)
  if n < 1 then
    return 2
  end
  return c(n - 1)
end

c = function(n)
  if n < 1 then
    return 3
  end
  return a(n - 1)
end

print(a(3))
