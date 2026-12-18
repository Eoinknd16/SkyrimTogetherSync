-- Load this, the generated relay and relay_check.lua in one Lua chunk.
local packets, handler = {}, nil
GameServer = {get=function() return {
  GetTick=function() return 100 end,
  SendChatMessage=function(_,id,msg) packets[#packets+1]={id,msg} end
} end}
local function user(id)
  return {GetCharacter=function() return id end, GetConnectionId=function() return id end,
    GetId=function() return id end, GetUsername=function() return "player"..id end}
end
PlayerManager={get=function() return {GetAllPlayers=function() return {user(1),user(2)} end} end}
function addEventHandler(_,fn) handler=fn end
function cancelEvent() end
