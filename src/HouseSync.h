#pragma once

// Shared player homes: when anyone owns a house, everyone else's copy of it gets the
// same furniture/upgrades and counts as theirs (no stealing from the shared home).
namespace TS::HouseSync
{
	inline constexpr std::uint32_t kRecordType = 'HOUS';

	void Install();

	// Game thread only.
	void OnGameReady();
	void Tick();
	void BroadcastSnapshot();
	void SendHello();

	// Call after settings were reloaded; shares a house-owner change made in the menu.
	void OnSettingsReloaded();

	// Save-game record (see Serialization.cpp).
	void Save(SKSE::SerializationInterface* a_intfc);
	void Load(SKSE::SerializationInterface* a_intfc, std::uint32_t a_version);
	void Revert();
}
