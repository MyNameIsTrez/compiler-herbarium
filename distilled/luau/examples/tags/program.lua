-- show is declared as show(v: number) in Luau source, so the type-info table says the
-- parameter is a number.  The second call passes a string anyway: its CHECK_TAG fails and
-- the frame finishes in the bytecode interpreter.
local function show(v)
  print(v)
end

-- bump has no annotation, so its parameter is any and the addition needs a runtime check.
local function bump(v)
  return v + 1
end

-- twice is called from report's deoptimized frame, so the bytecode tier runs it.
local function twice(v)
  return v * 2
end

-- report is declared as report(n: number).  Its body is a loop, so a deoptimized frame
-- exercises the bytecode tier's arithmetic, branches and calls.
local function report(n)
  local acc = 0
  local i = 4
  local label = "total"
  local f = twice
  while i > 0 do
    acc = acc + i
    i = i - 1
  end
  print(label)
  print(f(acc))
  print(n)
end

show(7)
show("seven")
print(bump(41))
report(7)
report("seven")
