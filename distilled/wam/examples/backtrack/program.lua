-- An independent SLD solver for this example's clause set.  It shares no code
-- with main.c: it resolves the same clauses directly, and exists so that
-- expected.txt is produced by the real Lua: lua5.4 program.lua > expected.txt

local function V(name) return { v = name } end
local function I(n) return { i = n } end
local function A(text) return { a = text } end
local function S(f, ...) return { s = f, args = { ... } } end
local function C(head, body) return { head = head, body = body } end

local cps = {}

local function deref(t, s)
    while t.v and s[t] do
        t = s[t]
    end
    return t
end

local function extend(s)
    local copy = {}
    for k, v in pairs(s) do
        copy[k] = v
    end
    return copy
end

local function unify(a, b, s)
    a = deref(a, s)
    b = deref(b, s)
    if a == b then
        return s
    end
    if a.v then
        s = extend(s)
        s[a] = b
        return s
    end
    if b.v then
        s = extend(s)
        s[b] = a
        return s
    end
    if a.i and b.i then
        if a.i == b.i then return s end
        return nil
    end
    if a.a and b.a then
        if a.a == b.a then return s end
        return nil
    end
    if a.s and b.s then
        if a.s ~= b.s or #a.args ~= #b.args then return nil end
        for i = 1, #a.args do
            s = unify(a.args[i], b.args[i], s)
            if not s then return nil end
        end
        return s
    end
    return nil
end

local function freshen(t, map)
    if t.v then
        local fresh = map[t]
        if not fresh then
            fresh = { v = t.v }
            map[t] = fresh
        end
        return fresh
    end
    if t.s then
        local args = {}
        for i = 1, #t.args do
            args[i] = freshen(t.args[i], map)
        end
        return { s = t.s, args = args }
    end
    return t
end

local function render(t, s)
    t = deref(t, s)
    if t.v then return "_" end
    if t.i then return tostring(t.i) end
    if t.a then return t.a end
    local parts = {}
    for i = 1, #t.args do
        parts[i] = render(t.args[i], s)
    end
    return t.s .. "(" .. table.concat(parts, ",") .. ")"
end

local function evaluate(t, s)
    t = deref(t, s)
    if t.i then return t.i end
    if not t.s or #t.args ~= 2 then return nil end
    local a = evaluate(t.args[1], s)
    local b = evaluate(t.args[2], s)
    if a == nil or b == nil then return nil end
    if t.s == "+" then return a + b end
    if t.s == "-" then return a - b end
    if t.s == "*" then return a * b end
    return nil
end

local function pred_key(t)
    if t.a then return t.a .. "/0" end
    if t.s then return t.s .. "/" .. #t.args end
    return nil
end


local X = V("X")
local R = V("R")
local K = V("K")
local F = V("F")
local Extra = V("B")

local program = {
    C(S("colour", A("red")), {}),
    C(S("colour", A("green")), {}),
    C(S("colour", A("blue")), {}),
    C(S("same", X, X), {}),
    C(S("match", A("ok")), { S("same", S("f", A("a")), S("f", A("a"))) }),
    C(S("match", A("ok")), { S("same", S("f", A("a")), S("f", A("b"))) }),
    C(S("match", A("no")), {}),
    C(S("shape", A("one"), S("f", A("a"))), {}),
    C(S("shape", A("two"), S("f", A("b"))), {}),
    C(S("shape", A("three"), S("g", A("c"))), {}),
    C(S("kind", K), { S("shape", K, A("plain")) }),
    C(S("kind", A("none")), {}),
    C(S("wrapped", S("f", X, X)), {}),
    C(S("paint", S("f", A("red"))), {}),
    C(S("broken", X), { S("missing", X) }),
}

local queries = {
    { S("same", S("f", A("a")), S("f", A("a"))), S("write", A("same")), A("nl") },
    { S("same", S("f", A("a")), S("f", A("b"))), S("write", A("different")), A("nl") },
    { S("match", R), S("write", R), A("nl") },
    { S("colour", X), S("write", X), A("nl") },
    { S("shape", K, F), S("write", K), A("nl") },
    { S("kind", K), S("write", K), A("nl") },
    { S("wrapped", S("f", A("a"), A("a"))), S("write", A("wrapped")), A("nl") },
    { S("wrapped", S("f", A("a"), A("b"))), S("write", A("wrapped")), A("nl") },
    { S("paint", S("f", X)), S("write", X), A("nl") },
    { S("wrapped", S("f", X, X)), S("write", X), A("nl") },
    { S("same", A("red"), I(1)), S("write", A("nope")), A("nl") },
    { S("broken", A("test")), S("write", A("no")), A("nl") },
    { S("same", X, Extra), S("write", X), A("nl") },
    { S("same", S("f", A("a")), A("red")) },
    { S("same", S("f", A("a")), S("g", A("a"))) },
    { S("wrapped", A("a")) },
    { S("colour", A("purple")) },
    { S("wrapped", S("g", S("g", A("a")))) },
    { S("paint", S("f", A("blue"))) },
    { S("write", S("f", A("a"), A("b"))), A("nl") },
    { S("colour", I(1)) },
}
local index = {}
for _, clause in ipairs(program) do
    local key = pred_key(clause.head)
    index[key] = index[key] or {}
    table.insert(index[key], clause)
end

local function try_clause(defs, first, args, goals, s, barrier)
    for k = first, #defs do
        local map = {}
        local head = freshen(defs[k].head, map)
        local s2 = unify(args, head, s)
        if s2 then
            if k < #defs then
                local rest = {}
                for i = 1, #goals do
                    rest[i] = goals[i]
                end
                cps[#cps + 1] = { goals = rest, s = s, defs = defs,
                                  next = k + 1, args = args, barrier = barrier }
            end
            for i = #defs[k].body, 1, -1 do
                table.insert(goals, 1, { t = freshen(defs[k].body[i], map), b = barrier })
            end
            return s2
        end
    end
    return nil
end

local function exec_goal(entry, goals, s)
    local g = deref(entry.t, s)
    local key = pred_key(g)
    if key == "!/0" then
        while #cps > entry.b do
            table.remove(cps)
        end
        return true, s
    end
    if key == "write/1" then
        io.write(render(g.args[1], s))
        return true, s
    end
    if key == "nl/0" then
        io.write("\n")
        return true, s
    end
    if key == "is/2" then
        local value = evaluate(g.args[2], s)
        if value == nil then return false end
        local s2 = unify(g.args[1], I(value), s)
        if not s2 then return false end
        return true, s2
    end
    if key == "</2" then
        local a = evaluate(g.args[1], s)
        local b = evaluate(g.args[2], s)
        if a == nil or b == nil or not (a < b) then return false end
        return true, s
    end
    local defs = index[key]
    if not defs then return false end
    local barrier = #cps
    local s2 = try_clause(defs, 1, g, goals, s, barrier)
    if s2 then return true, s2 end
    return false
end

local function backtrack()
    while #cps > 0 do
        local cp = table.remove(cps)
        local goals = {}
        for i = 1, #cp.goals do
            goals[i] = cp.goals[i]
        end
        local s2 = try_clause(cp.defs, cp.next, cp.args, goals, cp.s, cp.barrier)
        if s2 then
            return goals, s2
        end
    end
    return nil
end

local function run(query)
    local goals = {}
    for i = #query, 1, -1 do
        table.insert(goals, 1, { t = query[i], b = 0 })
    end
    local s = {}
    cps = {}
    while true do
        if #goals == 0 then
            local new_goals, new_s = backtrack()
            if not new_goals then return end
            goals, s = new_goals, new_s
        else
            local entry = table.remove(goals, 1)
            local ok, new_s = exec_goal(entry, goals, s)
            if ok then
                s = new_s
            else
                local new_goals, restored = backtrack()
                if not new_goals then return end
                goals, s = new_goals, restored
            end
        end
    end
end

for _, query in ipairs(queries) do
    run(query)
end
