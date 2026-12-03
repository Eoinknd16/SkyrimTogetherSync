#pragma once

namespace TS::State
{
	// True once a save is loaded or a new game has started. Remote changes are
	// ignored before that so nothing touches quests or inventory at the main menu.
	inline std::atomic_bool inGame{ false };
}

namespace TS
{
	// Runs once per frame on the game thread while the HUD is up (see NameTags).
	void OnFrame();
}
