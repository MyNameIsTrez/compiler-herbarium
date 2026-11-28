local edges = {
  {0, 1}, {1, 2}, {0, 2}, {2, 3},
}

local seen = {}
local path = {}

local function add(x, y)
  local key = x .. "\t" .. y
  if not seen[key] then
    seen[key] = true
    path[#path + 1] = {x, y}
  end
end

for _, e in ipairs(edges) do
  add(e[1], e[2])
end

local i = 1
while i <= #path do
  local x = path[i][1]
  local y = path[i][2]
  for _, e in ipairs(edges) do
    if e[1] == y then
      add(x, e[2])
    end
  end
  i = i + 1
end

table.sort(path, function(p, q)
  if p[1] == q[1] then
    return p[2] < q[2]
  end
  return p[1] < q[1]
end)

for _, p in ipairs(path) do
  print(p[1] .. "\t" .. p[2])
end