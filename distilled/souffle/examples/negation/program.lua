local nodes = {"a", "b", "c", "d", "e", "f"}
local edges = {
  {"a", "b"}, {"b", "c"}, {"d", "e"},
}

local reach = {a = true}
local queue = {"a"}
local head = 1
while head <= #queue do
  local x = queue[head]
  head = head + 1
  for _, e in ipairs(edges) do
    if e[1] == x and not reach[e[2]] then
      reach[e[2]] = true
      queue[#queue + 1] = e[2]
    end
  end
end

local unreachable = {}
for _, n in ipairs(nodes) do
  if not reach[n] then
    unreachable[#unreachable + 1] = n
  end
end
table.sort(unreachable)
for _, n in ipairs(unreachable) do
  print(n)
end