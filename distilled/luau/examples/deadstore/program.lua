-- The first assignment to x is overwritten before any read, so the dead store pass removes it.
local x = 2
x = 3
local y
if x < 5 then
  y = 10
else
  y = 20
end
-- tag is a constant string, so copying it folds into a constant in the IR.
local tag = "v"
local t2 = tag
print(x + y)
print(t2)
