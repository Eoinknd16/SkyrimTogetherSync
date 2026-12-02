#pragma once

#include "STRPMClient.h"

namespace TS::Net
{
	struct Incoming
	{
		std::string          payload;
		std::string          senderName;
		STRPM::ConnectionID  sender{ 0 };
	};

	// Called on an STRPM dispatcher thread, never on the game thread.
	using Handler = std::function<void(Incoming&&)>;

	// Finds STRPM and registers channels. Safe to call repeatedly; returns true once ready.
	bool TryInit();
	[[nodiscard]] bool IsReady() noexcept;

	void RegisterChannel(const char* a_channel, Handler a_handler);

	// Called (off the game thread) when another player's character appears in our world.
	void OnPeerJoined(std::function<void()> a_callback);

	// Sends to every other player. Returns false if STRPM is missing or not connected.
	bool Broadcast(const char* a_channel, std::string_view a_payload, std::uint32_t a_flags = STRPM::kReliable | STRPM::kOrdered);

	// FormID of the local stand-in actor Skyrim Together uses for a remote player, or 0.
	RE::FormID ResolveProxy(STRPM::ConnectionID a_player);
}
