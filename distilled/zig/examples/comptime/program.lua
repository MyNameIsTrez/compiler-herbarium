-- sumTo is run at compile time. The second call passes the same argument, so the
-- memoized result is reused instead of running the body again. The branch on the
-- result never analyzes its dead side, and the runtime loop is bounded by a
-- constant that the compiler computed.
local function sumTo(n)
  local acc = 0
  for i = 1, n - 1 do
    acc = acc + i
  end
  return acc
end
local total = sumTo(11)
local again = sumTo(11)
local five = sumTo(5)
print(total == again)
if total == 5 * 11 then
  print(total + 45)
else
  print(0)
end
local step = total - 45
local sum = 0
local i = step
while 0 < i do
  sum = sum + i - 1
  i = i - 1
end
print(total - 100)
print(sum)
print(five)