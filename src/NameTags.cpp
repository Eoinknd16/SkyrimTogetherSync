#include "NameTags.h"

#include "FormKey.h"
#include "Net.h"
#include "Notify.h"
#include "Settings.h"
#include "State.h"

// Everything TogetherSync draws on the HUD: name tags over party members, the party
// frames (health / magicka / stamina / location of everyone), and pings.
//
// Channel "togethersync.pos.v1":
//   POS|<W or C>|<plugin>|<worldspace/cell hex>|<x>|<y>|<z>|<hp%>|<mp%>|<sp%>
//       sent 4x a second; the three stats are optional (TogetherSync <0.10 omits them)
//   LOC|<location name>        sent when it changes, and every 10 seconds
//   PING|<W or C>|<plugin>|<hex>|<x>|<y>|<z>|<label>
//
// Name tags: drawn over each player in the same worldspace (outdoors) or interior.
// When Skyrim Together has spawned that player's character nearby, the label follows
// the character itself, so it moves smoothly.

namespace TS::NameTags
{
	namespace
	{
		constexpr char   kChannel[] = "togethersync.pos.v1";
		constexpr float  kUnitsToMeters = 0.01428f;
		constexpr auto   kSendInterval = std::chrono::milliseconds(250);
		constexpr auto   kLocationInterval = std::chrono::seconds(10);
		constexpr auto   kPeerTimeout = std::chrono::seconds(10);
		constexpr auto   kPingLifetime = std::chrono::seconds(15);
		constexpr double kFieldWidth = 500.0;

		struct Peer
		{
			std::string                           name;
			std::string                           place;
			std::string                           locationName;
			RE::NiPoint3                          position;
			int                                   health{ -1 };
			int                                   magicka{ -1 };
			int                                   stamina{ -1 };
			std::chrono::steady_clock::time_point seen;
		};

		struct Ping
		{
			std::string                           who;
			std::string                           label;
			std::string                           place;
			RE::NiPoint3                          position;
			std::chrono::steady_clock::time_point expires;
		};

		std::mutex                          g_lock;
		std::map<STRPM::ConnectionID, Peer> g_peers;
		std::vector<Ping>                   g_pings;

		// ---- what we send ----

		// "W|Skyrim.esm|3C" (outdoors, by worldspace) or "C|Skyrim.esm|1234" (interior cell).
		std::string PlaceKey(RE::TESObjectREFR* a_ref)
		{
			auto* cell = a_ref ? a_ref->GetParentCell() : nullptr;
			if (!cell) {
				return {};
			}
			if (cell->IsInteriorCell()) {
				auto key = FormKey::From(cell);
				return key ? "C|" + key->ToString() : std::string{};
			}
			auto key = FormKey::From(a_ref->GetWorldspace());
			return key ? "W|" + key->ToString() : std::string{};
		}

		int Percent(RE::Actor* a_actor, RE::ActorValue a_value)
		{
			// Always go through AsActorValueOwner(): the actor-value interface sits at a
			// different offset on Anniversary-layout runtimes (1.6.629+), so calling
			// a_actor->GetActorValue() directly reads the wrong vtable and crashes.
			auto* values = a_actor->AsActorValueOwner();
			if (!values) {
				return 0;
			}
			const float current = values->GetActorValue(a_value);
			const float max = values->GetPermanentActorValue(a_value) +
			                  a_actor->GetActorValueModifier(RE::ACTOR_VALUE_MODIFIERS::kTemporary, a_value);
			if (max <= 0.0f) {
				return 0;
			}
			return std::clamp(static_cast<int>(std::lround(100.0f * current / max)), 0, 100);
		}

		std::string LocationName(RE::PlayerCharacter* a_player)
		{
			if (auto* location = a_player->GetCurrentLocation()) {
				if (const char* name = location->GetName(); name && *name) {
					return name;
				}
			}
			if (auto* cell = a_player->GetParentCell(); cell && cell->IsInteriorCell()) {
				if (const char* name = cell->GetName(); name && *name) {
					return name;
				}
			}
			return "the wilds";
		}

		std::string Clean(std::string a_text)
		{
			std::ranges::replace(a_text, '|', '/');
			std::ranges::replace(a_text, '\n', ' ');
			return a_text;
		}

		void SendState()
		{
			static std::chrono::steady_clock::time_point last{};
			static std::chrono::steady_clock::time_point lastLocation{};
			static std::string                           sentLocation;
			const auto                                   now = std::chrono::steady_clock::now();
			if (now - last < kSendInterval) {
				return;
			}
			last = now;

			auto* player = RE::PlayerCharacter::GetSingleton();
			// Nothing to report while a save or area is still loading.
			auto* ui = RE::UI::GetSingleton();
			if (!player || !player->Is3DLoaded() || (ui && ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME))) {
				return;
			}
			const auto place = PlaceKey(player);
			if (place.empty()) {
				return;
			}
			const auto pos = player->GetPosition();
			// Position updates are disposable: a lost one is replaced 250 ms later.
			Net::Broadcast(kChannel,
				std::format("POS|{}|{:.0f}|{:.0f}|{:.0f}|{}|{}|{}", place, pos.x, pos.y, pos.z,
					Percent(player, RE::ActorValue::kHealth), Percent(player, RE::ActorValue::kMagicka), Percent(player, RE::ActorValue::kStamina)),
				STRPM::kNone);

			const auto location = Clean(LocationName(player));
			if (location != sentLocation || now - lastLocation > kLocationInterval) {
				if (Net::Broadcast(kChannel, "LOC|" + location)) {
					sentLocation = location;
					lastLocation = now;
				}
			}
		}

		void SendPing()
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (!player) {
				return;
			}
			RE::NiPoint3 pos = player->GetPosition();
			std::string  label = "here";
			RE::TESObjectREFR* target = nullptr;
			if (auto* pick = RE::CrosshairPickData::GetSingleton()) {
				if (auto ref = pick->GetActiveTarget().get()) {
					target = ref.get();
				}
			}
			if (target) {
				pos = target->GetPosition();
				if (auto* actor = target->As<RE::Actor>()) {
					pos.z += actor->GetHeight();
					label = FormName(actor);
				} else {
					pos.z += 30.0f;
					label = FormName(target->GetBaseObject());
				}
			} else {
				pos.z += 150.0f;
			}
			const auto place = PlaceKey(player);
			if (place.empty()) {
				return;
			}
			label = Clean(label);
			Net::Broadcast(kChannel, std::format("PING|{}|{:.0f}|{:.0f}|{:.0f}|{}", place, pos.x, pos.y, pos.z, label));

			std::scoped_lock lock(g_lock);
			g_pings.push_back(Ping{ "You", label, place, pos, std::chrono::steady_clock::now() + kPingLifetime });
		}

		// ---- what we receive ----

		std::optional<RE::NiPoint3> ParsePoint(const std::vector<std::string_view>& a_fields, std::size_t a_first)
		{
			float c[3]{};
			for (std::size_t i = 0; i < 3; ++i) {
				const auto& f = a_fields[a_first + i];
				if (std::from_chars(f.data(), f.data() + f.size(), c[i]).ec != std::errc{}) {
					return std::nullopt;
				}
			}
			return RE::NiPoint3{ c[0], c[1], c[2] };
		}

		void OnMessage(Net::Incoming&& a_in)
		{
			const auto fields = SplitFields(a_in.payload);
			if (fields.empty()) {
				return;
			}
			const auto name = a_in.senderName.empty() ? std::string("Party member") : a_in.senderName;
			const auto now = std::chrono::steady_clock::now();

			if (fields[0] == "POS" && fields.size() >= 7) {
				const auto point = ParsePoint(fields, 4);
				if (!point) {
					return;
				}
				std::scoped_lock lock(g_lock);
				auto&            peer = g_peers[a_in.sender];
				peer.name = name;
				peer.place = std::format("{}|{}|{}", fields[1], fields[2], fields[3]);
				peer.position = *point;
				peer.seen = now;
				if (fields.size() >= 10) {
					int stats[3]{ -1, -1, -1 };
					for (int i = 0; i < 3; ++i) {
						std::from_chars(fields[7 + i].data(), fields[7 + i].data() + fields[7 + i].size(), stats[i]);
					}
					peer.health = stats[0];
					peer.magicka = stats[1];
					peer.stamina = stats[2];
				}
			} else if (fields[0] == "LOC" && fields.size() >= 2) {
				std::scoped_lock lock(g_lock);
				auto&            peer = g_peers[a_in.sender];
				peer.name = name;
				peer.locationName = std::string(fields[1]);
				if (peer.seen == std::chrono::steady_clock::time_point{}) {
					peer.seen = now;
				}
			} else if (fields[0] == "PING" && fields.size() >= 8) {
				const auto point = ParsePoint(fields, 4);
				if (!point || !Settings::Get().pings) {
					return;
				}
				const auto place = std::format("{}|{}|{}", fields[1], fields[2], fields[3]);
				const auto label = std::string(fields[7]);
				{
					std::scoped_lock lock(g_lock);
					g_pings.push_back(Ping{ name, label, place, *point, now + kPingLifetime });
				}
				SKSE::GetTaskInterface()->AddTask([name, label]() {
					Notify(label == "here" ? std::format("{} pinged their location", name) : std::format("{} pinged {}", name, label));
				});
			}
		}

		// ---- drawing ----

		struct Label
		{
			RE::GFxValue field;
			RE::GFxValue face;  // TextFormat with only font + size, re-applied after each update
			bool         visible{ false };
		};

		RE::GFxMovieView*           g_movie{ nullptr };
		std::map<std::string, Label> g_labels;  // "tag:<peer>", "ping:<n>", "hud"
		int                         g_nextField{ 0 };

		Label* GetField(RE::GFxMovieView* a_movie, const std::string& a_key, double a_width, double a_height, bool a_multiline, const char* a_align, int a_size)
		{
			if (a_movie != g_movie) {
				// The HUD was (re)created; old text fields are gone with it.
				g_labels.clear();
				g_movie = a_movie;
			}
			if (auto it = g_labels.find(a_key); it != g_labels.end()) {
				return &it->second;
			}

			RE::GFxValue root;
			if (!a_movie->GetVariable(&root, "_root") || !root.IsObject()) {
				return nullptr;
			}
			RE::GFxValue depth;
			root.Invoke("getNextHighestDepth", &depth);

			const auto   name = std::format("TogetherSyncField{}", g_nextField++);
			RE::GFxValue args[6]{ name.c_str(), depth, 0.0, 0.0, a_width, a_height };
			RE::GFxValue field;
			root.Invoke("createTextField", &field, args, 6);
			if (!field.IsObject()) {
				a_movie->GetVariable(&field, ("_root." + name).c_str());
			}
			if (!field.IsObject()) {
				SKSE::log::warn("Could not create a HUD text field");
				return nullptr;
			}

			field.SetMember("embedFonts", true);
			field.SetMember("selectable", false);
			field.SetMember("multiline", a_multiline);
			field.SetMember("wordWrap", false);
			field.SetMember("html", true);

			RE::GFxValue format;
			a_movie->CreateObject(&format, "TextFormat");
			format.SetMember("font", "$EverywhereMediumFont");
			format.SetMember("size", static_cast<double>(a_size));
			format.SetMember("color", static_cast<double>(0xFFFFFF));
			format.SetMember("align", a_align);
			field.Invoke("setNewTextFormat", nullptr, &format, 1);

			// Dark outline so text reads against snow and sky.
			RE::GFxValue glowArgs[6]{ 0.0, 0.85, 3.0, 3.0, 6.0, 1.0 };
			RE::GFxValue glow;
			a_movie->CreateObject(&glow, "flash.filters.GlowFilter", glowArgs, 6);
			if (glow.IsObject()) {
				RE::GFxValue filters;
				a_movie->CreateArray(&filters);
				filters.PushBack(glow);
				field.SetMember("filters", filters);
			}

			// Text set through htmlText doesn't pick up the "new text" format, so without
			// this it falls back to a font the HUD doesn't have and shows as boxes.
			RE::GFxValue face;
			a_movie->CreateObject(&face, "TextFormat");
			face.SetMember("font", "$EverywhereMediumFont");
			face.SetMember("size", static_cast<double>(a_size));
			face.SetMember("align", a_align);

			field.SetMember("_visible", false);
			auto [it, inserted] = g_labels.emplace(a_key, Label{ field, face, false });
			return &it->second;
		}

		void Show(Label& a_label, const std::string& a_html, double a_x, double a_y)
		{
			// htmlText starts out black; wrap everything in white so plain text (name tags)
			// is readable. Coloured spans inside (HUD bars, pings) still override this.
			const auto html = std::format("<font color='#FFFFFF'>{}</font>", a_html);
			a_label.field.SetTextHTML(html.c_str());
			if (a_label.face.IsObject()) {
				// Only font, size and alignment are set here, so the colours in the HTML stay.
				a_label.field.Invoke("setTextFormat", nullptr, &a_label.face, 1);
			}
			a_label.field.SetMember("_x", a_x);
			a_label.field.SetMember("_y", a_y);
			if (!a_label.visible) {
				a_label.field.SetMember("_visible", true);
				a_label.visible = true;
			}
		}

		void Hide(Label& a_label)
		{
			if (a_label.visible) {
				a_label.field.SetMember("_visible", false);
				a_label.visible = false;
			}
		}

		std::string Html(std::string_view a_text)
		{
			std::string out;
			for (const char c : a_text) {
				switch (c) {
				case '<': out += "&lt;"; break;
				case '>': out += "&gt;"; break;
				case '&': out += "&amp;"; break;
				default: out.push_back(c); break;
				}
			}
			return out;
		}

		// Screen position (movie coordinates) of a world point, if it's in view.
		std::optional<std::pair<double, double>> Project(RE::NiCamera* a_camera, const RE::GRectF& a_rect, const RE::NiPoint3& a_point)
		{
			float x = 0.0f, y = 0.0f, z = 0.0f;
			if (!a_camera->WorldPtToScreenPt3(a_point, x, y, z, 1e-5f) || z < 0.0f || x < 0.0f || x > 1.0f || y < 0.0f || y > 1.0f) {
				return std::nullopt;
			}
			return std::make_pair(static_cast<double>(a_rect.left + x * a_rect.Width()), static_cast<double>(a_rect.top + (1.0f - y) * a_rect.Height()));
		}

		// Where to draw a peer's name tag, if they're somewhere we can see.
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
			const bool  active = a_movie && player && camera && State::inGame;

			std::set<std::string> shown;
			if (active) {
				const auto ourPlace = PlaceKey(player);
				const auto ourPos = player->GetPosition();
				const auto now = std::chrono::steady_clock::now();
				const auto rect = a_movie->GetVisibleFrameRect();

				std::vector<std::pair<STRPM::ConnectionID, Peer>> peers;
				std::vector<Ping>                                 pings;
				{
					std::scoped_lock lock(g_lock);
					std::erase_if(g_peers, [&](const auto& a_entry) { return now - a_entry.second.seen > kPeerTimeout; });
					std::erase_if(g_pings, [&](const Ping& a_ping) { return now > a_ping.expires; });
					peers.assign(g_peers.begin(), g_peers.end());
					pings = g_pings;
				}

				// Name tags over heads.
				if (settings.nameTags) {
					for (const auto& [id, peer] : peers) {
						const auto head = HeadPosition(id, peer, ourPlace);
						if (!head) {
							continue;
						}
						const float meters = ourPos.GetDistance(*head) * kUnitsToMeters;
						if (settings.nameTagMaxMeters > 0.0f && meters > settings.nameTagMaxMeters) {
							continue;
						}
						const auto screen = Project(camera, rect, *head);
						if (!screen) {
							continue;
						}
						const auto key = std::format("tag:{}", id);
						if (auto* label = GetField(a_movie, key, kFieldWidth, 60.0, false, "center", settings.nameTagFontSize)) {
							auto text = Html(peer.name);
							if (settings.nameTagDistance && meters >= 10.0f) {
								text += std::format("  {:.0f}m", meters);
							}
							Show(*label, text, screen->first - kFieldWidth / 2.0, screen->second - settings.nameTagFontSize * 1.5);
							shown.insert(key);
						}
					}
				}

				// Pings.
				if (settings.pings) {
					int n = 0;
					for (const auto& ping : pings) {
						const auto key = std::format("ping:{}", n++);
						if (ping.place != ourPlace) {
							continue;
						}
						const auto screen = Project(camera, rect, ping.position);
						if (!screen) {
							continue;
						}
						const float meters = ourPos.GetDistance(ping.position) * kUnitsToMeters;
						if (auto* label = GetField(a_movie, key, kFieldWidth, 60.0, false, "center", settings.nameTagFontSize)) {
							const auto text = std::format("<font color='#FFD84A'>&#9660; {}: {}  {:.0f}m</font>", Html(ping.who), Html(ping.label), meters);
							Show(*label, text, screen->first - kFieldWidth / 2.0, screen->second - settings.nameTagFontSize * 1.5);
							shown.insert(key);
						}
					}
				}

				// Party frames.
				if (settings.partyHud && !peers.empty()) {
					std::string html;
					for (const auto& [id, peer] : peers) {
						if (!html.empty()) {
							html += "<br>";
						}
						html += std::format("<font color='#FFFFFF'>{}</font>", Html(peer.name));
						if (peer.health >= 0) {
							html += std::format("  <font color='#E05555'>HP {}%</font>  <font color='#5A9BFF'>MP {}%</font>  <font color='#6AD46A'>SP {}%</font>",
								peer.health, peer.magicka, peer.stamina);
						}
						std::string where = peer.locationName.empty() ? "" : Html(peer.locationName);
						if (peer.place == ourPlace) {
							where += std::format("{}{:.0f}m", where.empty() ? "" : " - ", ourPos.GetDistance(peer.position) * kUnitsToMeters);
						}
						if (!where.empty()) {
							html += std::format("  <font color='#BBBBBB'>{}</font>", where);
						}
					}
					const double size = settings.partyHudFontSize;
					if (auto* hud = GetField(a_movie, "hud", 900.0, size * 1.6 * (peers.size() + 1), true, "left", settings.partyHudFontSize)) {
						Show(*hud, html, rect.left + rect.Width() * 0.02, rect.top + rect.Height() * 0.30);
						shown.insert("hud");
					}
				}
			}

			for (auto& [key, label] : g_labels) {
				if (!shown.contains(key)) {
					Hide(label);
				}
			}
		}

		// ---- ping hotkey ----

		bool IsBlockedByMenu()
		{
			auto* ui = RE::UI::GetSingleton();
			if (!ui || ui->GameIsPaused()) {
				return true;
			}
			static constexpr std::string_view kMenus[] = {
				"Console", "InventoryMenu", "ContainerMenu", "MagicMenu", "MapMenu", "Journal Menu",
				"Dialogue Menu", "BarterMenu", "GiftMenu", "TweenMenu", "Crafting Menu", "Lockpicking Menu",
				"Book Menu", "StatsMenu", "FavoritesMenu", "Sleep/Wait Menu", "LevelUp Menu", "Training Menu",
				"MessageBoxMenu", "Cursor Menu", "CustomMenu", "Loading Menu", "Main Menu"
			};
			return std::ranges::any_of(kMenus, [ui](std::string_view a_menu) { return ui->IsMenuOpen(a_menu); });
		}

		class InputSink final : public RE::BSTEventSink<RE::InputEvent*>
		{
		public:
			static InputSink* Get()
			{
				static InputSink singleton;
				return &singleton;
			}

			RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_events, RE::BSTEventSource<RE::InputEvent*>*) override
			{
				if (!a_events || !State::inGame || !Settings::Get().pings) {
					return RE::BSEventNotifyControl::kContinue;
				}
				for (auto* event = *a_events; event; event = event->next) {
					auto* button = event->AsButtonEvent();
					if (button && button->GetDevice() == RE::INPUT_DEVICE::kKeyboard && button->IsDown() &&
						button->GetIDCode() == static_cast<std::uint32_t>(Settings::Get().pingKey) && !IsBlockedByMenu()) {
						SKSE::GetTaskInterface()->AddTask([]() { SendPing(); });
					}
				}
				return RE::BSEventNotifyControl::kContinue;
			}

		private:
			InputSink() = default;
		};

		// ---- HUD hook: runs once per frame while the HUD is up ----

		struct HUDHook
		{
			static void AdvanceMovie(RE::HUDMenu* a_this, float a_interval, std::uint32_t a_currentTime)
			{
				_AdvanceMovie(a_this, a_interval, a_currentTime);
				try {
					TS::OnFrame();
					if (State::inGame) {
						SendState();
					}
					Draw(a_this ? a_this->uiMovie.get() : nullptr);
				} catch (const std::exception& e) {
					SKSE::log::error("HUD overlay: {}", e.what());
				}
			}

			static inline REL::Relocation<decltype(AdvanceMovie)> _AdvanceMovie;
		};
	}

	std::optional<float> NearestPeerDistance(const std::string& a_place, const RE::NiPoint3& a_point)
	{
		std::optional<float> best;
		const auto           now = std::chrono::steady_clock::now();
		std::scoped_lock     lock(g_lock);
		for (const auto& [id, peer] : g_peers) {
			if (peer.place != a_place || now - peer.seen > kPeerTimeout) {
				continue;
			}
			const float d = peer.position.GetDistance(a_point);
			if (!best || d < *best) {
				best = d;
			}
		}
		return best;
	}

	void Install()
	{
		Net::RegisterChannel(kChannel, &OnMessage);
		if (auto* input = RE::BSInputDeviceManager::GetSingleton()) {
			input->AddEventSink<RE::InputEvent*>(InputSink::Get());
		}

		REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_HUDMenu[0] };
		HUDHook::_AdvanceMovie = REL::Relocation<decltype(HUDHook::AdvanceMovie)>{ vtbl.write_vfunc(0x5, HUDHook::AdvanceMovie) };
		SKSE::log::info("HUD overlay installed (name tags, party frames, pings on scan code {})", Settings::Get().pingKey);
	}
}
