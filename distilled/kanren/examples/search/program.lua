-- The first query enumerates every split of (a b c d e f g); the second keeps
-- the members of (1 .. 40) that are greater than 32.
local items = { "a", "b", "c", "d", "e", "f", "g" }

local function list(t)
  return "(" .. table.concat(t, " ") .. ")"
end

for i = 0, #items do
  local prefix = {}
  local suffix = {}
  for j = 1, i do
    prefix[j] = items[j]
  end
  for j = i + 1, #items do
    suffix[#suffix + 1] = items[j]
  end
  print("(" .. list(prefix) .. " " .. list(suffix) .. ")")
end

for n = 33, 40 do
  print(n)
end
