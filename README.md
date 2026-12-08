# TogetherSync

An SKSE plugin for **Skyrim Together Reborn** that lets the whole party share progress, not just the party leader.

- **Shared quests.** When anyone picks up a quest, advances it or completes it, everyone else's journal does the same.
- **Shared keys.** When anyone picks up a key, everyone gets a copy, so any locked door one of you can open, all of you can.
- **Shared map discoveries.** When anyone discovers a location, it's added to everyone's map with fast travel.
- **Shared lockpicking.** When anyone picks or unlocks a door or chest, it unlocks for everyone.
- **Shared homes.** If anyone owns a house, everyone's copy has the same furniture and upgrades and counts as theirs, so nothing inside is stolen. By default copies merge (owners only gain furniture from each other). In the settings menu you can instead pick one player as **house owner**: everyone's houses then match that player's exactly, and the choice is shared with the whole party.
- **Shared words of power.** When anyone learns a word at a word wall, everyone learns it. Unlocking it with dragon souls stays personal.
- **Shared alchemy knowledge.** When anyone learns an ingredient effect (eating or brewing), everyone learns it.
- **Party news feed.** Top-left messages like "Eoin learned Fireball", "Eoin entered Bleak Falls Barrow" or "Eoin cleared Bleak Falls Barrow". (Level-ups are off by default because Skyrim Together already announces them.)
- **Name tags.** Party members' names float above their heads, with distance, at any range: through walls and beyond the loaded area, whenever you're in the same worldspace or interior.
- **Shared world items.** Picking up an item lying in the world removes it for everyone. Dropped items appear for everyone where they land, and whoever grabs one first gets it. Objects you grab and let go of, or that get knocked over in fights or blasted by spells and shouts, come to rest in the same place for everyone. This isn't live physics: each game simulates motion on its own, and TogetherSync syncs where things end up.
- **Every item is shareable.** Improved items keep their improvement, renamed items their name, poisoned weapons their poison, and items you enchanted or potions you brewed are rebuilt with the same effects in everyone else's game.
- **Party HUD.** Everyone's health, magicka and stamina, and where they are, in the corner of your screen.
- **Pings.** Press F8 to mark what you're looking at (or your own spot) for the whole party for 15 seconds.
- **Settings menu.** Everything can be changed in-game under Esc > Mod Configuration > TogetherSync.
- **Party chest.** Press F7 anywhere to open the party chest: a real chest added by TogetherSync.esp, kept in a room nobody can reach. In the MCM ("Who syncs the chest") everyone picks the same option: **Skyrim Together** (default) treats it as a normal game chest and lets Skyrim Together keep it in sync; **TogetherSync** sends every change itself, so whatever anyone puts in, everyone can take out, live, even with several people in it at once. The first time it's opened after updating, anything in the old party chest is moved into it.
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

- Only journal quests are shared (Main, guilds, Daedric, side quests, Misc). Hidden system and radiant controller quests are never touched.
- Quests only move **forward**. A stage lower than the one you're already on is ignored, and completed quests are left alone.
- A change applied from someone else is never re-sent, so messages can't bounce around in a loop.
- Forms are identified by plugin name + local FormID, so everyone needs the same mods (which Skyrim Together requires anyway).

## Known limitations

- **Quest scripts run on every machine.** When a stage is set, its script fragment runs for every player. Usually that's what you want (everyone gets the reward), but some quests move NPCs or start scenes and can misbehave in multiplayer. Add those to `sBlocklist` in `Data/MCM/Settings/TogetherSync.ini`, or fix them with `setstage` in the console.
- **NPC dialogue and scenes still belong to the party leader's world** in Skyrim Together. Non-leaders can now progress quests, but other players might not see the conversation play out.
- Unlocks reach other players when they next load the area containing that door or chest. Unlocks from before you installed TogetherSync (or from a session you missed) aren't caught up.
- Name tags only show for players in the same worldspace (e.g. both outdoors in Skyrim) or the same interior. Tags of players far away come from position updates sent four times a second, so they move in small steps until that player's character is nearby.
- Party chest (TogetherSync mode): if two players take the very last of an item within a split second of each other, both may get it. The chest is kept in each player's save; if saves disagree, the most recently changed copy wins.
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
