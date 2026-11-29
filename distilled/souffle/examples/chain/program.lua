local nodes = 32
local edges = {}
for i = 0, nodes - 2 do
  edges[#edges + 1] = {i, i + 1}
end

local seen = {}
local reach = {}

local function add(x, y)
  local key = x .. "\t" .. y
  if not seen[key] then
    seen[key] = true
    reach[#reach + 1] = {x, y}
    return true
  end
  return false
end

-- reach(x, y) :- edge(x, y).
for _, e in ipairs(edges) do
  add(e[1], e[2])
end

-- reach(x, z) :- reach(x, y), edge(y, z).
local changed = true
while changed do
  changed = false
  local known = #reach
  for i = 1, known do
    local x = reach[i][1]
    local y = reach[i][2]
    for _, e in ipairs(edges) do
      if e[1] == y and add(x, e[2]) then
        changed = true
      end
    end
  end
end

table.sort(reach, function(p, q)
  if p[1] == q[1] then
    return p[2] < q[2]
  end
  return p[1] < q[1]
end)

for _, p in ipairs(reach) do
  print(p[1] .. "\t" .. p[2])
end
