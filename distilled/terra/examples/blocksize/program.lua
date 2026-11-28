local function blocked(size)
  local sum = 0
  local bi = 0
  while bi < 8 do
    local bj = 0
    while bj < 8 do
      local i = bi
      while i < bi + size do
        local j = bj
        while j < bj + size do
          sum = sum + i * 8 + j
          j = j + 1
        end
        i = i + 1
      end
      bj = bj + size
    end
    bi = bi + size
  end
  return sum
end
print(blocked(4))
print(blocked(2))
