#pragma once
#include <charconv>
#include <cmath>
#include <cstdint>
#include <string_view>
#include <type_traits>

namespace TS::BetaRules
{
	template<class T> bool Read(std::string_view s, T& v)
	{
		if (s.empty()) return false;
		const auto [ptr, ec] = std::from_chars(s.data(), s.data()+s.size(), v);
		if (ec != std::errc{} || ptr != s.data()+s.size()) return false;
		if constexpr (std::is_floating_point_v<T>) return std::isfinite(v);
		return true;
	}

	constexpr std::uint64_t SelectSource(std::uint64_t current, std::uint64_t peer, bool nearby, bool fresh)
	{
		return fresh && nearby && peer && peer < current ? peer : current;
	}

	constexpr bool Wins(unsigned priority, std::uint64_t id, unsigned oldPriority, std::uint64_t oldId)
	{
		return id && (!oldId || id == oldId || priority > oldPriority || (priority == oldPriority && id < oldId));
	}

	constexpr int Interval(bool held, float speed)
	{
		return held ? 66 : speed > 120 ? 100 : 200;
	}

	constexpr bool CanAlign(bool dead, bool sameSeat, float distance, bool busy)
	{
		return !busy && (dead || sameSeat) && distance >= 5 && distance <= (dead ? 160 : 60);
	}

	constexpr bool AdvanceObjective(unsigned here, unsigned there)
	{
		return (here == 0 && there == 1) || (here == 1 && (there == 3 || there == 5));
	}
}
