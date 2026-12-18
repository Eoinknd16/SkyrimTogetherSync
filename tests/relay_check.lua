local function deliver(id,channel,body)
  handler(id,"STRPM|v2|msg=foo|seq=1|channel="..channel.."|flags=0|part=1|parts=1|target=all|payload="..hexEncodeAscii(body))
end
local selectedChannel="togethersync.motion.v1"
local obj="|foo.esp|11|1|2|3|4|5|6"
deliver(1,selectedChannel,"1\n3"..obj)
assert(#packets==1 and packets[1][1]==2 and packets[1][2]:find("|senderName=player1",1,true))
deliver(2,selectedChannel,"2\n1"..obj)
assert(#packets==1)
local second="1|@|99|1|2|3|4|5|6"
deliver(2,selectedChannel,"3\n2"..obj.."\n"..second)
assert(#packets==2 and packets[2][2]:find("payload="..hexEncodeAscii("3\n"..second).."|",1,true))
deliver(1,"other","test")
assert(#packets==3 and packets[3][2]:find("payload=74657374",1,true))
print("Integrated relay routing passed")
