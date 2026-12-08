"""Builds TogetherSync.esp: one quest that gives TogetherSync its Mod Configuration page, and
the party chest: a real container placed in a small interior cell nobody can reach, which the
DLL opens remotely (F7) from anywhere.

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
CHEST_BASE_ID = (SELF_INDEX << 24) | 0x801
CHEST_CELL_ID = (SELF_INDEX << 24) | 0x802
CHEST_REF_ID = (SELF_INDEX << 24) | 0x803   # the DLL looks this up as "TogetherSync.esp|803"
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


def typed_group(label_bytes, group_type, records):
    body = b"".join(records)
    return b"GRUP" + struct.pack("<I", 24 + len(body)) + label_bytes + struct.pack("<iHHI", group_type, 0, 0, 0) + body


def chest_base():
    return record("CONT", CHEST_BASE_ID, b"".join([
        subrecord("EDID", zstring("TogetherSync_PartyChest")),
        subrecord("OBND", struct.pack("<6h", -40, -25, 0, 40, 25, 50)),
        subrecord("FULL", zstring("Party Chest")),
        subrecord("COCT", struct.pack("<I", 0)),
        subrecord("DATA", struct.pack("<Bf", 0, 0.0)),      # never respawns, weight 0
    ]))


def chest_cell_tree():
    cell = record("CELL", CHEST_CELL_ID, b"".join([
        subrecord("EDID", zstring("TogetherSync_PartyChestCell")),
        subrecord("FULL", zstring("Party Chest")),
        subrecord("DATA", struct.pack("<H", 0x0001)),       # interior
    ]))
    ref = record("REFR", CHEST_REF_ID, b"".join([
        subrecord("EDID", zstring("TogetherSync_PartyChestRef")),
        subrecord("NAME", struct.pack("<I", CHEST_BASE_ID)),
        subrecord("DATA", struct.pack("<6f", 0, 0, 0, 0, 0, 0)),
    ]), flags=0x400)                                         # persistent, so it always exists
    obj = CHEST_CELL_ID & 0xFFFFFF
    persistent = typed_group(struct.pack("<I", CHEST_CELL_ID), 8, [ref])
    children = typed_group(struct.pack("<I", CHEST_CELL_ID), 6, [persistent])
    subblock = typed_group(struct.pack("<i", (obj // 10) % 10), 3, [cell, children])
    block = typed_group(struct.pack("<i", obj % 10), 2, [subblock])
    return typed_group(b"CELL", 0, [block])


def header(num_records):
    payload = subrecord("HEDR", struct.pack("<fII", 1.71, num_records, 0x804))
    payload += subrecord("CNAM", zstring("Eoinknd16"))
    payload += subrecord("SNAM", zstring("TogetherSync settings menu (MCM Helper)"))
    for master in MASTERS:
        payload += subrecord("MAST", zstring(master)) + subrecord("DATA", b"\0" * 8)
    payload += subrecord("INTV", struct.pack("<I", 1))
    return record("TES4", 0, payload, flags=0x200)     # 0x200 = light (ESL)


def build():
    # Top-level groups in the game's usual order: CONT before QUST before CELL.
    containers = group("CONT", [chest_base()])
    quests = group("QUST", [quest()])
    return header(num_records=11) + containers + quests + chest_cell_tree()


if __name__ == "__main__":
    os.makedirs(os.path.dirname(os.path.abspath(sys.argv[1])), exist_ok=True)
    with open(sys.argv[1], "wb") as f:
        f.write(build())
