#pragma once

namespace TS::KeySync
{
	// Call once after kDataLoaded.
	void Install();

	// Sends every key we carry so a newly joined player gets copies. Game thread only.
	void BroadcastSnapshot();

	// Asks everyone else to send us their keys (after we load a save).
	void SendHello();
}
