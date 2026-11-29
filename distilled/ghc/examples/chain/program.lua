local function build(n, acc)
  if n < 1 then
    return acc
  end
  return build(n - 1, acc + n)
end
print(build(24, 0))