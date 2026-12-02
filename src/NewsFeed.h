#pragma once

// "Eoin reached level 20", "Eoin learned Fireball", "Eoin entered Bleak Falls Barrow"...
namespace TS::NewsFeed
{
	// Call once after kDataLoaded.
	void Install();

	// Records the spells we already know so only new ones are announced. Game thread only.
	void OnGameReady();
}
