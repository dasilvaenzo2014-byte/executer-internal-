-- Pure read, no write. Reports the raw value sitting at ScriptContext::RequireBypass
-- (Offsets.hpp 0xBC4) so we know its shape (bool? pointer? counter?) before anyone
-- considers touching it.
local result = __gl_dump_rb()
writefile("require_bypass_probe.txt", result)
print("require_bypass_probe.txt: " .. result)
