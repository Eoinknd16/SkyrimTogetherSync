#pragma once

// Shared world items. Not live physics: each game simulates its own physics, so
// instead everyone agrees on where things end up.
//   - Picking up an item lying in the world removes it for everyone.
//   - Dropping an item gives everyone a copy where it lands; whoever picks it up
//     first gets it, and it disappears for the rest.
//   - Grabbing an object (hold E) and letting go moves it to the same resting place
//     for everyone once it settles.
namespace TS::ItemSync
{
	inline constexpr std::uint32_t kRecordType = 'ITEM';

	void Install();

	// Game thread only.
	void OnGameReady();
	void ResetMotion();
	void Tick();
	void BroadcastSnapshot();
	void SendHello();

	// Save-game record (see Serialization.cpp).
	void Save(SKSE::SerializationInterface* a_intfc);
	void Load(SKSE::SerializationInterface* a_intfc, std::uint32_t a_version);
	void Revert();
}
