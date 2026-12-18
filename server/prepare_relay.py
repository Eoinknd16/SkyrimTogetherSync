"""Generate a separate relay file from a user-installed STRPM v4 main.lua."""
from pathlib import Path
import argparse

def prepare(source):
    start = 'addEventHandler("onChatMessage", function(entityId, message)'
    insert = '  local relayEnvelope ='
    for marker in (start, insert, 'local function replacePayload(', 'local function hexEncodeAscii(',
                   'local senderConnectionId = player:GetConnectionId()', 'Chat relay v4 loaded'):
        if source.count(marker) != 1:
            raise ValueError(f'Unsupported relay. Expected one occurrence of {marker!r}')
    if 'tsMotion(' in source:
        raise ValueError('Already patched')
    section = Path(__file__).with_name('motion.lua').read_text(encoding='utf-8')
    hook = """  if fields["channel"] == "togethersync.motion.v1" then
    local filtered = tsMotion(fields, senderConnectionId, gameServer:GetTick())
    if not filtered then return end
    message = replacePayload(message, hexEncodeAscii(filtered))
  end

"""
    return source.replace(start,section+'\n'+start).replace(insert,hook+insert)+'\nprint("[TogetherSync] Motion leases active")\n'

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    result = prepare(args.source.read_text(encoding='utf-8-sig'))
    with args.output.open('x',encoding='utf-8') as output:
        output.write(result)
