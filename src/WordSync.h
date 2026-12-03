#pragma once

// Shared words of power: when anyone learns a word at a word wall, everyone learns it.
// (Unlocking words with dragon souls stays personal.)
namespace TS::WordSync
{
	void Install();

	// Game thread only.
	void OnGameReady();
	void Tick();  // called every frame; checks for new words every couple of seconds
	void BroadcastSnapshot();
	void SendHello();
}
