#pragma once

// A shared party chest, opened anywhere with a hotkey. Whatever anyone puts in,
// everyone can take out.
namespace TS::PartyChest
{
	// Call from SKSEPluginLoad (registers save-game callbacks).
	void RegisterSerialization();

	// Call once after kDataLoaded.
	void Install();

	// Game thread only.
	void OnGameReady();
	void BroadcastSnapshot();
	void SendHello();
}
