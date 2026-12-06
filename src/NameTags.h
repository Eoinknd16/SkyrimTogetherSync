#pragma once

// Party members' names drawn above their heads on the HUD, at any distance.
namespace TS::NameTags
{
	// Call once after kDataLoaded.
	void Install();

	// Distance from the nearest other party member in the same place (same
	// "W|..."/"C|..." key as ItemSync uses) to a point, if anyone is there.
	std::optional<float> NearestPeerDistance(const std::string& a_place, const RE::NiPoint3& a_point);
}
