-- An independent oracle for the regex entry: a direct matcher over the parsed
-- pattern, not a compiler and not the engine under test.  It reports the
-- leftmost-longest match, the same choice the entry's Pike VM makes.
--
-- Subset: literals, '.', [..] with ranges and '^', (..), |, * + ? {n},
-- and the ^ and $ assertions.

local PATTERN =
    "((a|b|c|d|e|f|g|h|i|j|k|l|m|n|o|p|q|r|s|t|u|v|w|x|y|z|"
    .. "A|B|C|D|E|F|G|H|I|J|K|L|M|N|O|P|Q|R|S|T|U|V|W|X|Y|Z|"
    .. "0|1|2|3|4|5|6|7|8|9|!|#|%|&|'|,|-|/|:|;|<|=|>|_|~)*)@"
local HAYSTACKS = {
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#",
    "abcdefghijklmnopqrstuvwxyzABCDEF",
    "abc?def@gh",
}

local src
local pos

local function peek(off)
    local i = pos + (off or 0) + 1
    if i > #src then
        return nil
    end
    return src:sub(i, i)
end

local function parse_alt()

    local kids = { }

    kids[1] = parse_cat()
    while peek() == "|" do
        pos = pos + 1
        kids[#kids + 1] = parse_cat()
    end
    if #kids == 1 then
        return kids[1]
    end
    return { t = "alt", kids = kids }
end

local function parse_rep()

    local node = parse_atom()
    while true do
        local c = peek()
        if c == "*" then
            pos = pos + 1
            node = { t = "star", kid = node }
        elseif c == "+" then
            pos = pos + 1
            node = { t = "plus", kid = node }
        elseif c == "?" then
            pos = pos + 1
            node = { t = "quest", kid = node }
        elseif c == "{" then
            local n = 0
            pos = pos + 1
            while peek() and peek():match("%d") do
                n = n * 10 + tonumber(peek())
                pos = pos + 1
            end
            pos = pos + 1 -- the closing brace
            node = { t = "repeat", n = n, kid = node }
        else
            break
        end
    end
    return node
end

function parse_cat()

    local kids = { }
    while true do
        local c = peek()
        if c == nil or c == "|" or c == ")" then
            break
        end
        kids[#kids + 1] = parse_rep()
    end
    if #kids == 0 then
        return { t = "empty" }
    end
    if #kids == 1 then
        return kids[1]
    end
    return { t = "cat", kids = kids }
end

function parse_class()

    local node = { t = "class", neg = false, ranges = { } }
    if peek() == "^" then
        node.neg = true
        pos = pos + 1
    end
    while peek() ~= "]" do
        local lo = peek():byte()
        local hi = lo
        pos = pos + 1
        if peek() == "-" and peek(1) ~= "]" then
            pos = pos + 1
            hi = peek():byte()
            pos = pos + 1
        end
        node.ranges[#node.ranges + 1] = { lo, hi }
    end
    pos = pos + 1
    return node
end

function parse_atom()

    local c = peek()
    pos = pos + 1
    if c == "(" then
        local kid = parse_alt()
        if peek() == ")" then
            pos = pos + 1
        end
        return { t = "cap", kid = kid }
    elseif c == "[" then
        return parse_class()
    elseif c == "." then
        return { t = "any" }
    elseif c == "^" then
        return { t = "bos" }
    elseif c == "$" then
        return { t = "eos" }
    end
    return { t = "lit", c = c:byte() }
end

local hay, hlen

local function in_class(node, b)

    local hit = false
    for _, r in ipairs(node.ranges) do
        if r[1] <= b and b <= r[2] then
            hit = true
        end
    end
    if node.neg then
        return not hit
    end
    return hit
end

local function addall(dst, srcset)

    for p in pairs(srcset) do
        dst[p] = true
    end
end

local function match(node, s, out)

    local t = node.t
    if t == "lit" then
        if s < hlen and hay:byte(s + 1) == node.c then
            out[s + 1] = true
        end
    elseif t == "any" then
        if s < hlen then
            out[s + 1] = true
        end
    elseif t == "class" then
        if s < hlen and in_class(node, hay:byte(s + 1)) then
            out[s + 1] = true
        end
    elseif t == "bos" then
        if s == 0 then
            out[0] = true
        end
    elseif t == "eos" then
        if s == hlen then
            out[hlen] = true
        end
    elseif t == "empty" then
        out[s] = true
    elseif t == "cap" then
        match(node.kid, s, out)
    elseif t == "cat" then
        local cur = { [s] = true }
        for _, kid in ipairs(node.kids) do
            local nxt = { }
            for p in pairs(cur) do
                match(kid, p, nxt)
            end
            cur = nxt
        end
        addall(out, cur)
    elseif t == "alt" then
        for _, kid in ipairs(node.kids) do
            match(kid, s, out)
        end
    elseif t == "star" then
        addall(out, closure(node.kid, { [s] = true }))
    elseif t == "plus" then
        local one = { }
        match(node.kid, s, one)
        addall(out, closure(node.kid, one))
    elseif t == "quest" then
        out[s] = true
        match(node.kid, s, out)
    elseif t == "repeat" then
        local cur = { [s] = true }
        for _ = 1, node.n do
            local nxt = { }
            for p in pairs(cur) do
                match(node.kid, p, nxt)
            end
            cur = nxt
        end
        addall(out, cur)
    end
end

function closure(kid, seeds)

    local done = { }
    local res = { }
    local stack = { }
    for p in pairs(seeds) do
        res[p] = true
        stack[#stack + 1] = p
    end
    while #stack > 0 do
        local p = table.remove(stack)
        if not done[p] then
            done[p] = true
            local e = { }
            match(kid, p, e)
            for q in pairs(e) do
                if not res[q] then
                    res[q] = true
                    stack[#stack + 1] = q
                end
            end
        end
    end
    return res
end

src = PATTERN
pos = 0
local root = parse_alt()

for i, h in ipairs(HAYSTACKS) do
    hay = h
    hlen = #h
    local found = false
    for start = 0, hlen do
        local ends = { }
        match(root, start, ends)
        local best = -1
        for p in pairs(ends) do
            if p > best then
                best = p
            end
        end
        if best >= 0 then
            print(string.format("pattern %d %d %d", i - 1, start, best))
            found = true
            break
        end
    end
    if not found then
        print(string.format("pattern %d none", i - 1))
    end
end