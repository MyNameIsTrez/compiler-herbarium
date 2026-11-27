local function build(n)
  local head = nil
  local len = 0
  local garbage
  for i = 0, n - 1 do
    garbage = { value = i, next = nil }
    head = { value = i, next = head }
    len = len + 1
  end
  return head, len
end

local function sum(list)
  local total = 0
  while list do
    total = total + list.value
    list = list.next
  end
  return total
end

local list, count = build(6)
print(sum(list))
print(count)
