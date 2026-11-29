-- The same wide expression is written twice in each body: s below is the full term written out
-- again. The graph folds the second copy onto the first, so a and b are two reads of one node,
-- and every term reads the one t. The three loops differ only in t, so the constants are shared
-- across all of them.
local acc = (2 + 3) * 4
local i = 1
while i < 6 do
  local t = i + 1
  local a = ((2 * t + 3 * t) + (5 * t + 7 * t)) + ((11 * t + 13 * t) + (17 * t + 19 * t))
  local b = ((2 * t + 3 * t) + (5 * t + 7 * t)) + ((11 * t + 13 * t) + (17 * t + 19 * t))
  acc = acc + a + b
  i = i + 1
end
while i < 11 do
  local t = i + 2
  local a = ((2 * t + 3 * t) + (5 * t + 7 * t)) + ((11 * t + 13 * t) + (17 * t + 19 * t))
  local b = ((2 * t + 3 * t) + (5 * t + 7 * t)) + ((11 * t + 13 * t) + (17 * t + 19 * t))
  acc = acc + a + b
  i = i + 1
end
while i < 16 do
  local t = i + 3
  local a = ((2 * t + 3 * t) + (5 * t + 7 * t)) + ((11 * t + 13 * t) + (17 * t + 19 * t))
  local b = ((2 * t + 3 * t) + (5 * t + 7 * t)) + ((11 * t + 13 * t) + (17 * t + 19 * t))
  acc = acc + a + b
  i = i + 1
end
print(acc)