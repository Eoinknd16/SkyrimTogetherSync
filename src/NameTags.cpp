#include "NameTags.h"

#include "FormKey.h"
#include "Net.h"
#include "Settings.h"
#include "State.h"

// Each player broadcasts where they are a few times a second on channel
// "togethersync.pos.v1":
//   POS|<W or C>|<plugin>|<worldspace or interior cell hex>|<x>|<y>|<z>
// Everyone draws a text label for each other player who is in the same worldspace
// (outdoors) or the same interior cell. When Skyrim Together has spawned that
// player's character nearby, the label follows the character itself instead, so it
// moves smoothly.

namespace TS::NameTags
{
	namespace
	{
		constexpr char  kChannel[] = "togethersync.pos.v1";
		constexpr float kUnitsToMeters = 0.01428f;
		constexpr auto  kSendInterval = std::chrono::milliseconds(250);
		constexpr auto  kPeerTimeout = std::chrono::seconds(10);
		constexpr double kFieldWidth = 500.0;

		struct Peer
		{
			std::string                           name;
			std::string                           place;
			RE::NiPoint3                          position;
			std::chrono::steady_clock::time_point seen;
		};

		std::mutex                              g_lock;
		std::map<STRPM::ConnectionID, Peer>     g_peers;

		// ---- position sharing ----

		// "W|Skyrim.esm|3C" (outdoors, by worldspace) or "C|Skyrim.esm|1234" (interior cell).
		std::string PlaceKey(RE::PlayerCharacter* a_player)
		{
			auto* cell = a_player ? a_player->GetParentCell() : nullptr;
			if (!cell) {
				return {};
			}
			if (cell->IsInteriorCell()) {
				auto key = FormKey::From(cell);
				return key ? "C|" + key->ToString() : std::string{};
			}
			auto key = FormKey::From(a_player->GetWorldspace());
			return key ? "W|" + key->ToString() : std::string{};
		}

		void SendPosition()
		{
			static std::chrono::steady_clock::time_point last{};
			const auto                                   now = std::chrono::steady_clock::now();
			if (now - last < kSendInterval) {
				return;
			}
			last = now;

			auto*      player = RE::PlayerCharacter::GetSingleton();
			const auto place = PlaceKey(player);
			if (place.empty()) {
				return;
			}
			const auto pos = player->GetPosition();
			// Position updates are disposable: a lost one is replaced 250 ms later.
			Net::Broadcast(kChannel, std::format("POS|{}|{:.0f}|{:.0f}|{:.0f}", place, pos.x, pos.y, pos.z), STRPM::kNone);
		}

		void OnMessage(Net::Incoming&& a_in)
		{
			const auto fields = SplitFields(a_in.payload);
			if (fields.size() < 7 || fields[0] != "POS") {
				return;
			}
			float coords[3]{};
			for (int i = 0; i < 3; ++i) {
				const auto& f = fields[4 + i];
				if (std::from_chars(f.data(), f.data() + f.size(), coords[i]).ec != std::errc{}) {
					return;
				}
			}
			std::scoped_lock lock(g_lock);
			auto&            peer = g_peers[a_in.sender];
			peer.name = a_in.senderName.empty() ? "Party member" : a_in.senderName;
			peer.place = std::format("{}|{}|{}", fields[1], fields[2], fields[3]);
			peer.position = { coords[0], coords[1], coords[2] };
			peer.seen = std::chrono::steady_clock::now();
		}

		// ---- drawing ----

		struct Label
		{
			RE::GFxValue field;
			bool         visible{ false };
		};

		RE::GFxMovieView*                     g_movie{ nullptr };
		std::map<STRPM::ConnectionID, Label>  g_labels;
		int                                   g_nextLabel{ 0 };

		Label* GetLabel(RE::GFxMovieView* a_movie, STRPM::ConnectionID a_peer)
		{
			if (a_movie != g_movie) {
				// The HUD was (re)created; old text fields are gone with it.
				g_labels.clear();
				g_movie = a_movie;
			}
			if (auto it = g_labels.find(a_peer); it != g_labels.end()) {
				return &it->second;
			}

			RE::GFxValue root;
			if (!a_movie->GetVariable(&root, "_root") || !root.IsObject()) {
				return nullptr;
			}
			RE::GFxValue depth;
			root.Invoke("getNextHighestDepth", &depth);

			const auto   name = std::format("TogetherSyncTag{}", g_nextLabel++);
			RE::GFxValue args[6]{ name.c_str(), depth, 0.0, 0.0, kFieldWidth, 60.0 };
			RE::GFxValue field;
			root.Invoke("createTextField", &field, args, 6);
			if (!field.IsObject()) {
				a_movie->GetVariable(&field, ("_root." + name).c_str());
			}
			if (!field.IsObject()) {
				SKSE::log::warn("Could not create a HUD text field for a name tag");
				return nullptr;
			}

			field.SetMember("embedFonts", true);
			field.SetMember("selectable", false);
			field.SetMember("multiline", false);

			RE::GFxValue format;
			a_movie->CreateObject(&format, "TextFormat");
			format.SetMember("font", "$EverywhereMediumFont");
			format.SetMember("size", static_cast<double>(Settings::Get().nameTagFontSize));
			format.SetMember("color", static_cast<double>(0xFFFFFF));
			format.SetMember("align", "center");
			field.Invoke("setNewTextFormat", nullptr, &format, 1);

			// Dark outline so the text reads against snow and sky.
			RE::GFxValue glowArgs[6]{ 0.0, 0.85, 3.0, 3.0, 6.0, 1.0 };
			RE::GFxValue glow;
			a_movie->CreateObject(&glow, "flash.filters.GlowFilter", glowArgs, 6);
			if (glow.IsObject()) {
				RE::GFxValue filters;
				a_movie->CreateArray(&filters);
				filters.PushBack(glow);
				field.SetMember("filters", filters);
			}

			field.SetMember("_visible", false);
			auto [it, inserted] = g_labels.emplace(a_peer, Label{ field, false });
			return &it->second;
		}

		void Hide(Label& a_label)
		{
			if (a_label.visible) {
				a_label.field.SetMember("_visible", false);
				a_label.visible = false;
			}
		}

		void HideAll()
		{
			for (auto& [id, label] : g_labels) {
				Hide(label);
			}
		}

		// Where to draw a peer's label, if they're somewhere we can see.
		std::optional<RE::NiPoint3> HeadPosition(STRPM::ConnectionID a_id, const Peer& a_peer, const std::string& a_ourPlace)
		{
			// Prefer Skyrim Together's live character for this player: smooth, exact height.
			if (const auto proxyID = Net::ResolveProxy(a_id)) {
				if (auto* actor = RE::TESForm::LookupByID<RE::Actor>(proxyID); actor && actor->Is3DLoaded()) {
					auto head = actor->GetPosition();
					head.z += actor->GetHeight() + 15.0f;
					return head;
				}
			}
			if (a_peer.place != a_ourPlace) {
				return std::nullopt;
			}
			auto head = a_peer.position;
			head.z += 145.0f;
			return head;
		}

		void Draw(RE::GFxMovieView* a_movie)
		{
			const auto& settings = Settings::Get();
			auto*       player = RE::PlayerCharacter::GetSingleton();
			auto*       camera = RE::Main::WorldRootCamera();
			if (!a_movie || !player || !camera || !State::inGame || !settings.nameTags) {
				HideAll();
				return;
			}

			const auto ourPlace = PlaceKey(player);
			const auto ourPos = player->GetPosition();
			const auto now = std::chrono::steady_clock::now();
			const auto rect = a_movie->GetVisibleFrameRect();

			std::vector<std::pair<STRPM::ConnectionID, Peer>> peers;
			{
				std::scoped_lock lock(g_lock);
				std::erase_if(g_peers, [&](const auto& a_entry) { return now - a_entry.second.seen > kPeerTimeout; });
				peers.assign(g_peers.begin(), g_peers.end());
			}

			std::set<STRPM::ConnectionID> drawn;
			for (const auto& [id, peer] : peers) {
				const auto head = HeadPosition(id, peer, ourPlace);
				if (!head) {
					continue;
				}
				const float meters = ourPos.GetDistance(*head) * kUnitsToMeters;
				if (settings.nameTagMaxMeters > 0.0f && meters > settings.nameTagMaxMeters) {
					continue;
				}

				float x = 0.0f, y = 0.0f, z = 0.0f;
				if (!camera->WorldPtToScreenPt3(*head, x, y, z, 1e-5f) || z < 0.0f || x < 0.0f || x > 1.0f || y < 0.0f || y > 1.0f) {
					continue;  // behind the camera or off screen
				}

				auto* label = GetLabel(a_movie, id);
				if (!label) {
					continue;
				}
				const auto text = settings.nameTagDistance && meters >= 10.0f ?
				                      std::format("{}  {:.0f}m", peer.name, meters) :
				                      peer.name;
				label->field.SetText(text.c_str());
				label->field.SetMember("_x", static_cast<double>(rect.left + x * rect.Width()) - kFieldWidth / 2.0);
				label->field.SetMember("_y", static_cast<double>(rect.top + (1.0f - y) * rect.Height()) - settings.nameTagFontSize * 1.5);
				if (!label->visible) {
					label->field.SetMember("_visible", true);
					label->visible = true;
				}
				drawn.insert(id);
			}

			for (auto& [id, label] : g_labels) {
				if (!drawn.contains(id)) {
					Hide(label);
				}
			}
		}

		// ---- HUD hook: runs once per frame while the HUD is up ----

		struct HUDHook
		{
			static void AdvanceMovie(RE::HUDMenu* a_this, float a_interval, std::uint32_t a_currentTime)
			{
				_AdvanceMovie(a_this, a_interval, a_currentTime);
				try {
					TS::OnFrame();
					if (State::inGame && Settings::Get().nameTags) {
						SendPosition();
					}
					Draw(a_this ? a_this->uiMovie.get() : nullptr);
				} catch (const std::exception& e) {
					SKSE::log::error("Name tags: {}", e.what());
				}
			}

			static inline REL::Relocation<decltype(AdvanceMovie)> _AdvanceMovie;
		};
	}

	void Install()
	{
		Net::RegisterChannel(kChannel, &OnMessage);

		REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_HUDMenu[0] };
		HUDHook::_AdvanceMovie = REL::Relocation<decltype(HUDHook::AdvanceMovie)>{ vtbl.write_vfunc(0x5, HUDHook::AdvanceMovie) };
		SKSE::log::info("Name tags installed");
	}
}
