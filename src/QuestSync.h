#pragma once

namespace TS::QuestSync
{
	// Call once after kDataLoaded.
	void Install();
	void Reset();
	void Tick();

	// Sends every journal quest we have progressed so a newly joined player catches up.
	// Game thread only.
	void BroadcastSnapshot();

	// Asks everyone else to send us their snapshot (after we load a save).
	void SendHello();
}
