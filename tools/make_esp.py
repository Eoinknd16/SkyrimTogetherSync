"""Builds TogetherSync.esp: one quest that gives TogetherSync its Mod Configuration page.

The quest runs the TogetherSync_MCM script (which extends MCM Helper's MCM_ConfigBase)
and has a player alias running SkyUI's SKI_PlayerLoadGameAlias, the standard setup for
an MCM Helper menu. The plugin is ESL-flagged, so it doesn't use a load order slot.

Record layouts follow xEdit's definitions (wbDefinitionsTES5.pas: QUST, VMAD).

Usage: python make_esp.py <output path>
"""

import os
import struct
import sys

MASTERS = ["Skyrim.esm"]
SELF_INDEX = len(MASTERS)            # our own forms use the index after our masters
QUEST_ID = (SELF_INDEX << 24) | 0x800  # first FormID available to an ESL
PLAYER_REF = 0x00000014              # Skyrim.esm "Player" reference (master index 0)
FORM_VERSION = 44                    # Skyrim SE records


def zstring(text):
    return text.encode("cp1252") + b"\0"


def lenstring(text):
    data = text.encode("cp1252")
    return struct.pack("<H", len(data)) + data


def subrecord(sig, data):
    assert len(sig) == 4 and len(data) < 0x10000
    return sig.encode("ascii") + struct.pack("<H", len(data)) + data


def record(sig, form_id, payload, flags=0):
    header = sig.encode("ascii") + struct.pack("<IIIHHHH", len(payload), flags, form_id, 0, 0, FORM_VERSION, 0)
    return header + payload


def group(label, records):
    body = b"".join(records)
    header = b"GRUP" + struct.pack("<I", 24 + len(body)) + label.encode("ascii") + struct.pack("<iHHI", 0, 0, 0, 0)
    return header + body


def script_entry(name):
    # ScriptName, Flags (0 = local), property count (0)
    return lenstring(name) + struct.pack("<BH", 0, 0)


def quest_vmad():
    out = struct.pack("<hh", 5, 2)                     # version 5, object format 2
    out += struct.pack("<H", 1) + script_entry("TogetherSync_MCM")
    # Script fragments: extra bind data version, fragment count, file name (empty)
    out += struct.pack("<bH", 2, 0) + lenstring("")
    # Alias scripts
    out += struct.pack("<H", 1)
    out += struct.pack("<HhI", 0, 0, QUEST_ID)          # object v2: unused, alias 0, owning quest
    out += struct.pack("<hh", 5, 2)
    out += struct.pack("<H", 1) + script_entry("SKI_PlayerLoadGameAlias")
    return out


def quest():
    flags = 0x0001 | 0x0100                             # Start Game Enabled, Run Once
    dnam = struct.pack("<HBB4sI", flags, 0, 0, b"\0" * 4, 0)  # priority 0, form version, unknown, type None
    payload = b"".join([
        subrecord("EDID", zstring("TogetherSync_MCMQuest")),
        subrecord("VMAD", quest_vmad()),
        subrecord("DNAM", dnam),
        subrecord("NEXT", b""),
        subrecord("ANAM", struct.pack("<I", 1)),        # next alias ID
        subrecord("ALST", struct.pack("<I", 0)),
        subrecord("ALID", zstring("PlayerAlias")),
        subrecord("FNAM", struct.pack("<I", 0)),
        subrecord("ALFR", struct.pack("<I", PLAYER_REF)),
        subrecord("ALED", b""),
    ])
    return record("QUST", QUEST_ID, payload)


def header(num_records):
    payload = subrecord("HEDR", struct.pack("<fII", 1.71, num_records, 0x801))
    payload += subrecord("CNAM", zstring("Eoinknd16"))
    payload += subrecord("SNAM", zstring("TogetherSync settings menu (MCM Helper)"))
    for master in MASTERS:
        payload += subrecord("MAST", zstring(master)) + subrecord("DATA", b"\0" * 8)
    payload += subrecord("INTV", struct.pack("<I", 1))
    return record("TES4", 0, payload, flags=0x200)     # 0x200 = light (ESL)


def build():
    quests = group("QUST", [quest()])
    return header(num_records=2) + quests


if __name__ == "__main__":
    os.makedirs(os.path.dirname(os.path.abspath(sys.argv[1])), exist_ok=True)
    with open(sys.argv[1], "wb") as f:
        f.write(build())
