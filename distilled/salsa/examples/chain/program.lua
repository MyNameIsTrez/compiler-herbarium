local root = 1
local leaf = 100
local step1 = root + 1
local step2 = (step1 + 1) * 2
local step3 = step2 + 3
local step4 = step3 - 4
local side = leaf * 2 + step1
root = 5
step1 = root + 1
step2 = (step1 + 1) * 2
step3 = step2 + 3
step4 = step3 - 4
side = leaf * 2 + step1
print(step4 + side)