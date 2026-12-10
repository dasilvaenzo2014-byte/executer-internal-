-- Isolates two separate questions that got tangled together in module_capability_probe:
-- (1) does require() on an UNTOUCHED module still hit the RobloxScript tier error
--     (tests the scope-depth fix cleanly, no bytecode injection involved at all)
-- (2) only if (1) succeeds, does our OWN bytecode injection (__gl_m) break the module
--     in some other way (a separate, unrelated bug to chase)
local lines = {}

local mods = getloadedmodules()
__gl_s(mods)
local chosen = __gl_f()
table.insert(lines, "chosen type=" .. tostring(typeof(chosen)) .. " value=" .. tostring(chosen))

if chosen then
    local ok, result = pcall(require, chosen)
    table.insert(lines, "require(untouched module) ok=" .. tostring(ok) .. " result=" .. tostring(result))
end

writefile("require_isolated_probe.txt", table.concat(lines, "\n"))
print("done: " .. table.concat(lines, " | "))
