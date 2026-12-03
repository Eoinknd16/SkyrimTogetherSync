#pragma once

// A shared party chest, opened anywhere with a hotkey. Whatever anyone puts in,
// everyone can take out.
namespace TS::PartyChest
{
	inline constexpr std::uint32_t kRecordType = 'CHST';

	// Save-game record (see Serialization.cpp).
	void Save(SKSE::SerializationInterface* a_intfc);
	void Load(SKSE::SerializationInterface* a_intfc, std::uint32_t a_version);
	void Revert();

	// Call once after kDataLoaded.
	void Install();

	// Game thread only.
	void OnGameReady();
	void BroadcastSnapshot();
	void SendHello();
}
