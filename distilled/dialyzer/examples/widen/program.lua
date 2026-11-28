local function len(t)
  if #t == 0 then
    return 0
  end
  local rest = {}
  for i = 2, #t do
    rest[#rest + 1] = t[i]
  end
  return 1 + len(rest)
end
print(len({}))
print(len({10, 20, 30}))
