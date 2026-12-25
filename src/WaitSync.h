#pragma once

// Shared waiting. In Skyrim Together the server owns the clock and overwrites it every
// frame, so waiting on your own spins the clock and then snaps back. Instead:
//
// 1. Pressing the Wait key (T) opens a "wait how long?" choice instead of the vanilla menu.
// 2. Everyone else in the party is asked; all of them have to agree.
// 3. Then every player's game fast-forwards together: a party-wide time offset grows by the
//    hours waited (applied on top of the server's clock every frame), and the game's own
//    day counter moves on, so respawns, timers and quest delays see the time pass.
//
// The offset is shared with anyone who joins later and kept in the save. Beds are left
// alone, so sleep quests and the Well Rested bonus work as before.
namespace TS::WaitSync
{
	inline constexpr std::uint32_t kRecordType = 'WAIT';

	// Call once data is loaded (after Net is set up).
	void Install();
	// Call after a save loads or a new game starts.
	void OnGameReady();

	// ---- save game ----
	void Save(SKSE::SerializationInterface* a_intfc);
	void Load(SKSE::SerializationInterface* a_intfc, std::uint32_t a_version);
	void Revert();
}
