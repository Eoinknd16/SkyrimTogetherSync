-- Append to motion.lua and execute with Lua 5.4.
local function send(id, now, body, parts)
  local hex = string.gsub("1\n" .. body, ".", function(c) return string.format("%02x", string.byte(c)) end)
  return tsMotion({payload=hex, parts=parts or "1", part="1"},id,now)
end
local ref = "|My Mod.esp|1AE|1|2|3|4|5|6"
local other = "|@|1234567890123456789|7|8|9|0|0|0"
assert(send(8,100,"1"..ref))
assert(not send(9,110,"1"..ref))
assert(send(9,120,"3"..ref))
assert(not send(8,130,"2"..ref))
assert(send(5,140,"3"..ref))
assert(send(9,150,"1"..ref.."\n1"..other)=="1\n1"..other)
assert(send(8,700,"1"..ref))
assert(not send(8,720,"1"..ref,"2"))
assert(not send(8,730,"4"..ref))
assert(not send(8,740,"1|foo|11|1"))
assert(send(8,4000,"1"..ref))
assert(tsCount==1)
print("Motion lease tests passed")
