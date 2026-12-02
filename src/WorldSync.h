#pragma once

// Shared map discoveries, unlocked doors/containers, and known ingredient effects.
namespace TS::WorldSync
{
	// Call once after kDataLoaded.
	void Install();

	// Records what we already know so only new discoveries are sent. Game thread only.
	void OnGameReady();

	// Sends our discovered map markers and ingredient knowledge. Game thread only.
	void BroadcastSnapshot();

	// Asks everyone else to send theirs.
	void SendHello();
}
