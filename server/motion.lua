-- Optional TogetherSync section for STRPM relay v4. One short lease per
-- placed reference or shared drop. Server tick is in milliseconds.
local tsLeases, tsCount, tsSweep = {}, 0, 0
local function tsMotion(fields, sender, now)
  if fields.parts ~= "1" or fields.part ~= "1" or #fields.payload > 3000 or #fields.payload % 2 ~= 0 then return nil end
  local body = string.gsub(fields.payload, "%x%x", function(pair)
    return string.char(tonumber(pair,16))
  end)
  local seq, lines = string.match(body, "^(%d+)\n(.+)$")
  if not seq or #seq > 20 then return nil end
  if now < tsSweep or now - tsSweep >= 1000 then
    for key, lease in pairs(tsLeases) do
      if now >= lease.untilTick or now < tsSweep then
        tsLeases[key] = nil
        tsCount = tsCount - 1
      end
    end
    tsSweep = now
  end
  local selected = {seq}
  local count = 0
  for line in string.gmatch(lines, "[^\n]+") do
    count = count + 1
    if count > 12 then break end
    local rank, file, id, coords = string.match(line, "^([123])|([^|]+)|([%x]+)|(.+)$")
    if rank and #file <= 255 and #id <= 20 then
      local _, bars = string.gsub(coords, "|", "")
      local key = string.lower(file .. "|" .. id)
      local old = tsLeases[key]
      local priority = tonumber(rank)
      if bars == 5 and (old or tsCount < 4096) and
         (not old or old.untilTick <= now or old.sender == sender or
          priority > old.priority or (priority == old.priority and sender < old.sender)) then
        if not old then tsCount = tsCount + 1 end
        tsLeases[key] = {sender=sender, priority=priority, untilTick=now+450}
        selected[#selected+1] = line
      end
    end
  end
  if #selected == 1 then return nil end
  return table.concat(selected,"\n")
end
