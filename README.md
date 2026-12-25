# TogetherSync 0.13 beta

Use matching builds on a private, trusted server. The relay broadcasts across the server, including other parties. Back up your .ess and .skse files together, use disposable saves, and keep the previous mod and configuration for rollback. To roll back, restore those saves and files together. Do not mix builds.

## Two-player beta test

Install the inner TogetherSync.zip from the beta Actions artifact on both PCs. Keep the existing STRPM relay for the first test. Check TogetherSync.log on both clients for “TogetherSync 0.13 beta 2 enabled” and a connection ID after joining. After six seconds, look for “TogetherSync peer” with build 0.13-beta.2 on each client. Missing reports can indicate mismatched builds or a broken relay.

1. With default settings, hold E to lift a bowl, carry it, drop it, then knock it away. Swap roles, try simultaneous grabs, reconnect and check for duplicate items. Live motion needs both World Items and moved-object sync. Disable Live Motion if objects jitter or messages lag.
2. Install identical builds. No usernames or role switches are needed. The lowest connection ID among nearby loaded players reporting this build becomes the reference. Reports expire after 10 seconds. Old role settings are ignored. Furniture, corpse alignment and nearby captions default on. Existing individual MCM choices still apply. Corrections move only the root, by at most 60 units for a matching occupied seat or 160 for an already dead actor. STR and Havok can override these. Furniture matching covers seated, sleeping and standing users of the same reference. There is no bone or animation replication.
3. Keep game subtitles and TogetherSync notifications enabled. Test a nearby placed NPC. This copies short lines to the HUD without audio, choices or scene control.
4. Try an ordinary mod quest. Compare journals before and after a scene and reconnect. Busy quest stages wait up to 60 seconds. Catch-up normally requires a running quest with progress. Native First leaves official quests to STR even when STR skips a quest. For exceptions, set sQuestAllowlist under [Beta] on both PCs. Use comma-separated quest editor IDs or plugin keys like My Quest.esp|1A2. This enables non-linear stages and catch-up on unstarted quests, which can run scripts and skip prerequisites. The blocklist and Misc switch still apply. Enable Objectives on both PCs for listed quests with matching stage and instance. Diagnostics compare up to 12 placed reference aliases and log differing quest stages, instances or targets. Story Manager starts, aliases, choices and script variables remain local.
5. Check the log for possible idle combat after 15 seconds close to a target. Recovery is optional and requires sRecoveryRefs under [Beta]. Enable it only on a single test client. It asks eligible hostile NPCs to reevaluate AI packages. STR ownership is unknown. This cannot guarantee attacks resume.
6. For a tested lever or puzzle switch, set sActivators and enable Interactions on both clients. Both lists in steps 5 and 6 take comma-separated **placed reference** keys (Plugin.esp|ABC, local hex without leading zeros). Never add quest triggers or switches STR already handles. A repeated activation can toggle the switch back or run scripts twice. This does not reproduce general trap damage.
7. For final destruction only, enable Selected breakable objects and list up to 32 references in sBreakables on both PCs. The source is automatic. Only test disposable, non-explosive activators or movable statics with destruction data. The source must still see the destroyed reference loaded and enabled. A follower can issue one local damage request per reference per connection. It may fire scripts, permanently change the save, or fail on capped damage stages. No repair, partial damage, debris or physics guarantees.

## Optional server motion filter

After testing the stock relay, stop the server and back up STRPM v4's main.lua. With Python 3 in OptionalServer run `python prepare_relay.py "path/to/main.lua" "main.beta.lua"`. Review that new file and replace the active main.lua with its contents. Run only one relay. Look for “Motion leases active” at startup. Restore the original to remove the filter. It arbitrates live object samples for 450 server ticks, prioritizing held objects. It does not own NPCs, persist the world or mediate item pickups.

## Overview

An SKSE plugin for **Skyrim Together Reborn** that lets the whole party share progress, not just the party leader.

- **Shared quests.** Eligible mod quests send starts and stages to connected clients.
- **Shared keys.** When anyone picks up a key, everyone gets a copy, so any locked door one of you can open, all of you can.
- **Shared map discoveries.** When anyone discovers a location, it's added to everyone's map with fast travel.
- **Shared lockpicking.** When anyone picks or unlocks a door or chest, it unlocks for everyone.
- **Shared homes.** If anyone owns a house, everyone's copy has the same furniture and upgrades and counts as theirs, so nothing inside is stolen. By default copies merge (owners only gain furniture from each other). In the settings menu you can instead pick one player as **house owner**: everyone's houses then match that player's exactly, and the choice is shared with the whole party.
- **Shared words of power.** When anyone learns a word at a word wall, everyone learns it. Unlocking it with dragon souls stays personal.
- **Shared alchemy knowledge.** When anyone learns an ingredient effect (eating or brewing), everyone learns it.
- **Party news feed.** Top-left messages like "Eoin learned Fireball", "Eoin entered Bleak Falls Barrow" or "Eoin cleared Bleak Falls Barrow". (Level-ups are off by default because Skyrim Together already announces them.)
- **Name tags.** Party members' names float above their heads, with distance, at any range: through walls and beyond the loaded area, whenever you're in the same worldspace or interior.
- **Shared world items.** Picking up an item lying in the world removes it for everyone. Dropped items appear for everyone where they land, and whoever grabs one first gets it. Objects you grab and let go of, or that get knocked over in fights or blasted by spells and shouts, come to rest in the same place for everyone. The beta adds sampled positions and angles during motion. Each game still computes collisions independently.
- **Every item is shareable.** Improved items keep their improvement, renamed items their name, poisoned weapons their poison, and items you enchanted or potions you brewed are rebuilt with the same effects in everyone else's game.
- **Waiting together.** Press T to wait and choose how long. Everyone else in the party is asked, and once all of them agree, you all wait together: the clock fast-forwards for a few seconds for everyone, and health, magicka and stamina recover. On your own, Skyrim Together would just snap the clock back. The game's day counter moves on too, so respawns, quest delays and other timers see the time pass. Beds are unchanged, so sleep quests and Well Rested work as normal. Turn it off with "Wait together" in the settings menu.
- **Party HUD.** Everyone's health, magicka and stamina, and where they are, in the corner of your screen.
- **Pings.** Press F8 to mark what you're looking at (or your own spot) for the whole party for 15 seconds.
- **Settings menu.** Most switches are under Esc > Mod Configuration > TogetherSync.
- **Personal chest.** Press F7 anywhere to open your own chest: a real chest added by TogetherSync.esp, kept in a room nobody can reach. It's personal; nothing in it is shared. To give items to other players, use the separate **TogetherTrade** mod. Anything left in the old shared party chest (TogetherSync 0.11 and earlier) is moved into it the first time you open it.
- **Catch-up.** When someone loads in or turns up in your world, they receive everyone's quest progress, keys, map discoveries and ingredient knowledge.

> **Status: experimental.** Built for a private group and not yet tested in-game. Back up your saves.

## Requirements (everyone in the party)

| | Version |
|---|---|
| Skyrim Special Edition (Steam) | 1.7.104 (1.6.1170 should also work) |
| SKSE64 | 2.3.x for 1.7.104 |
| Address Library for SKSE Plugins | the 1.7.104 version |
| Skyrim Together Reborn | 1.8.4 |
| SkyUI + MCM Helper | for the settings menu (both are in most collections) |
| [STR Plugin Messaging API](https://www.nexusmods.com/skyrimspecialedition/mods/188907) | 0.10.1+ (pick the 1.7.104 variant in the installer) |

Whoever hosts the Skyrim Together **server** must also install STRPM's server relay (the "Client + Server" or "Server Files Only" option in its installer). Without it, nothing gets through.

## Install

1. Download `TogetherSync.zip` from the [Releases](../../releases) page (or the latest build artifact under Actions).
2. Install it with your mod manager (MO2 / Vortex) like any other mod, or copy its `Data` folder into your Skyrim folder.
3. Enable `TogetherSync.esp` (it's ESL-flagged, so it doesn't use a load-order slot).
4. Everyone should use the same settings (Esc > Mod Configuration > TogetherSync). The house owner choice syncs by itself. If you used 0.9 or earlier, you can delete the old `Data/SKSE/Plugins/TogetherSync.ini`.

## How it works

TogetherSync listens for the game's own quest-stage, quest-start and item-pickup events. When something happens on your machine, it sends a small message to the other players through STR Plugin Messaging API, which rides on the existing Skyrim Together connection. The other players' games then set the same quest stage, or add the same key, locally.

- By default STR handles Skyrim and official DLC quests. TogetherSync shares eligible journal quests added by other plugins. Hidden quests require explicit opt-in.
- Completed quests are left alone. Lower stages require explicit listing or the lower-stage option during live play.
- A change applied from someone else is never re-sent, so messages can't bounce around in a loop.
- Forms are identified by plugin name + local FormID, so everyone needs the same mods (which Skyrim Together requires anyway).

## Known limitations

- **Quest scripts run on every machine.** When a stage is set, its script fragment runs for every player. Usually that's what you want (everyone gets the reward), but some quests move NPCs or start scenes and can misbehave in multiplayer. Add those to `sBlocklist` in `Data/MCM/Settings/TogetherSync.ini`, or fix them with `setstage` in the console.
- **Waiting together moves the clock on top of the server's.** Skyrim Together's server keeps its own time, so TogetherSync adds the hours you've waited on top of it, in every player's game, and keeps the total in the save. Papyrus scripts that read the hour directly may see the server's time instead for a moment each frame. If the party leader uses `/settime`, the waited hours still apply on top.
- **NPC dialogue and scenes still belong to the party leader's world** in Skyrim Together. Non-leaders can now progress quests, but other players might not see the conversation play out.
- Unlocks reach other players when they next load the area containing that door or chest. Unlocks from before you installed TogetherSync (or from a session you missed) aren't caught up.
- Name tags only show for players in the same worldspace (e.g. both outdoors in Skyrim) or the same interior. Tags of players far away come from position updates sent four times a second, so they move in small steps until that player's character is nearby.
- Shared homes cover interior houses (Breezehome, Honeyside, Proudspire Manor, etc.) and the inside of Hearthfire homes. Hearthfire exteriors built on the land aren't shared yet. A house's state is shared when its owner is inside it, so the owner needs to visit once after an upgrade.
- World items: if two players pick up the same item at the same moment, both may keep it. Knocked-over objects are sent by whichever player is closest, once they stop moving; mid-flight motion isn't synced.
- Every toggle is in the settings menu, so you can switch off anything your group doesn't like.
- Quests started by the game's Story Manager (some radiant quests) can't always be started remotely. Their stages still sync once they're running.
- STRPM is in beta, and every Skyrim Together update may need a new STRPM version before this works again.

## Logs

`Documents/My Games/Skyrim Special Edition/SKSE/TogetherSync.log` lists every shared and applied change. Please include it with any bug report.

## Building

GitHub Actions builds every push (see `.github/workflows/build.yml`). To build locally on Windows you need Visual Studio 2022 (C++ workload), CMake 3.25+, Ninja and vcpkg (`VCPKG_ROOT` set):

```powershell
git clone --recursive https://github.com/Eoinknd16/SkyrimTogetherSync
cd SkyrimTogetherSync
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" `
  -DVCPKG_TARGET_TRIPLET=x64-windows-static-md
cmake --build build
```

The ready-to-install files land in `dist/Data/SKSE/Plugins`.

## Credits and license

- [CommonLibSSE-NG](https://github.com/alandtse/CommonLibSSE-NG) (GPL-3.0-or-later), which TogetherSync is built on.
- [STR Plugin Messaging API](https://github.com/Caelvanost/STRPluginMessagingAPI) by Caelvanost. TogetherSync calls its public interface at runtime but doesn't include any of its code. Install it separately.
- [Skyrim Together Reborn](https://www.nexusmods.com/skyrimspecialedition/mods/69993) by the Together Team.

TogetherSync is licensed under GPL-3.0-or-later (see `LICENSE`).
