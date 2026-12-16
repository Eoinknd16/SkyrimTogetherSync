#pragma once

// Your own chest, opened anywhere with a hotkey (F7). Personal: nothing is shared.
namespace TS::PartyChest
{
	inline constexpr std::uint32_t kRecordType = 'CHST';

	// Save-game record (see Serialization.cpp): only what's left of the old shared chest.
	void Save(SKSE::SerializationInterface* a_intfc);
	void Load(SKSE::SerializationInterface* a_intfc, std::uint32_t a_version);
	void Revert();

	// Call once after kDataLoaded.
	void Install();
}
