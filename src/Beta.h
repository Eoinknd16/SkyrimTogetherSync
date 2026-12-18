#pragma once
namespace TS::Beta
{
	inline std::atomic_uint64_t epoch{};
	void Install();
	void Reset();
	void Tick();
}
