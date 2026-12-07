#include "HouseSync.h"

#include "FormKey.h"
#include "Net.h"
#include "Notify.h"
#include "Papyrus.h"
#include "Settings.h"
#include "State.h"

// How player homes work in Skyrim: buying a house makes its interior cell owned by the
// player, and every furnishing upgrade switches on a hidden "enable marker" in the
// house, which makes all the furniture linked to it appear. So a home's state is just
// (owned, which markers are on).
//
// Whoever owns a house shares that state whenever they're inside it. Everyone else
// stores it and applies it when they enter the same house: markers switched on to
// match, and the cell made theirs too, so nothing inside counts as stealing. Once a
// player owns the house this way they share it as well, so the party's copies merge:
// owners only ever gain furniture from each other, never lose it.
//
// House owner mode: if the party picks a house owner (Esc menu, or [Houses] sOwner),
// only that player's houses are shared, and everyone else's copies are made to match
// theirs exactly (furniture added and removed). The choice itself is synced: whoever
// changes it last wins.
//
// Wire format on channel "togethersync.house.v1":
//   HOUSE|<plugin>|<cellHex>\n<plugin>|<markerHex>|<1 on / 0 off>\n...
//   CFG|<changed unix time>|<owner name, empty = everyone merges>
//   HELLO                                   sender loaded in; send every house you own

namespace TS::HouseSync
{
	namespace
	{
		constexpr char          kChannel[] = "togethersync.house.v1";
		constexpr std::uint32_t kRecordVersion = 1;
		constexpr RE::FormID    kPlayerBaseID = 0x7;
		constexpr auto          kScanInterval = std::chrono::seconds(3);
		constexpr auto          kSettleTime = std::chrono::seconds(10);

		struct House
		{
			std::map<std::string, bool> markers;   // marker FormKey -> enabled
			bool                        ours{ false };  // state came from our own scan as owner
		};

		std::mutex                        g_lock;
		std::map<std::string, House>      g_houses;  // cell FormKey -> state
		std::string                       g_lastCell;
		std::chrono::steady_clock::time_point g_holdScanUntil{};
		std::string                       g_lastOwnerSeen;

		std::string Lower(std::string_view a_text)
		{
			std::string out(a_text);
			std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return out;
		}

		bool OwnerMode()
		{
			return !Settings::Get().houseOwner.empty();
		}

		bool IsOwner(std::string_view a_name)
		{
			return OwnerMode() && Lower(a_name) == Lower(Settings::Get().houseOwner);
		}

		// Should we share our houses? Everyone in merge mode; only the owner otherwise.
		bool WeShare()
		{
			return !OwnerMode() || IsOwner(Net::OwnName());
		}

		bool IsPlayerHouse(RE::TESObjectCELL* a_cell)
		{
			if (!a_cell || !a_cell->IsInteriorCell()) {
				return false;
			}
			auto* location = a_cell->GetLocation();
			return location && location->HasKeywordString("LocTypePlayerHouse");
		}

		bool OwnedByPlayer(RE::TESObjectCELL* a_cell)
		{
			// Bought houses are owned either by the player's character or by PlayerFaction,
			// depending on the house and the mod that adds it.
			constexpr RE::FormID kPlayerFactionID = 0xDB1;
			auto*                owner = a_cell ? a_cell->GetOwner() : nullptr;
			return owner && (owner->GetFormID() == kPlayerBaseID || owner->GetFormID() == kPlayerFactionID);
		}

		std::string HouseName(RE::TESObjectCELL* a_cell)
		{
			auto* location = a_cell ? a_cell->GetLocation() : nullptr;
			const char* name = location ? location->GetName() : nullptr;
			if (name && *name) {
				return name;
			}
			return FormName(a_cell);
		}

		std::map<std::string, bool> ScanMarkers(RE::TESObjectCELL* a_cell)
		{
			std::map<std::string, bool> markers;
			a_cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
				if (a_ref && !a_ref->IsDeleted() && a_ref->extraList.HasType(RE::ExtraDataType::kEnableStateChildren)) {
					if (auto key = FormKey::From(a_ref)) {
						markers[key->ToString()] = !a_ref->IsDisabled();
					}
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
			return markers;
		}

		std::string Serialize(const std::string& a_cellKey, const House& a_house)
		{
			std::string out = "HOUSE|" + a_cellKey;
			for (const auto& [key, enabled] : a_house.markers) {
				out += std::format("\n{}|{}", key, enabled ? 1 : 0);
			}
			return out;
		}

		RE::TESObjectCELL* ResolveCell(const std::string& a_key)
		{
			const auto fields = SplitFields(a_key);
			const auto key = fields.size() >= 2 ? FormKey::Parse(fields[0], fields[1]) : std::nullopt;
			return key ? key->Resolve<RE::TESObjectCELL>() : nullptr;
		}

		// Makes our copy of the house match. Game thread only.
		void Apply(RE::TESObjectCELL* a_cell, const House& a_house, const std::string& a_from, bool a_exact)
		{
			const bool  weOwn = OwnedByPlayer(a_cell);
			std::size_t changed = 0;
			for (const auto& [text, enabled] : a_house.markers) {
				const auto fields = SplitFields(text);
				const auto key = fields.size() >= 2 ? FormKey::Parse(fields[0], fields[1]) : std::nullopt;
				auto*      marker = key ? key->Resolve<RE::TESObjectREFR>() : nullptr;
				if (!marker) {
					continue;
				}
				if (enabled && marker->IsDisabled()) {
					Papyrus::CallRefMethod(marker, "Enable", false);
					++changed;
				} else if (!enabled && !marker->IsDisabled() && (a_exact || !weOwn)) {
					// Merge mode: only a house we don't own yet is made to match exactly, so
					// owners never lose furniture. Owner mode: always match the owner exactly.
					Papyrus::CallRefMethod(marker, "Disable", false);
					++changed;
				}
			}
			bool tookOwnership = false;
			if (!weOwn) {
				if (auto* player = RE::PlayerCharacter::GetSingleton()) {
					a_cell->SetOwner(player->GetActorBase());
					tookOwnership = true;
				}
			}
			// Our own scan would see the furniture half-enabled; let it settle first.
			g_holdScanUntil = std::chrono::steady_clock::now() + kSettleTime;

			if (changed > 0 || tookOwnership) {
				SKSE::log::info("House {}: applied {} marker change(s), ownership {}", HouseName(a_cell), changed, tookOwnership);
				Notify(a_from.empty() ?
						   std::format("{} is now shared with the party", HouseName(a_cell)) :
						   std::format("{} now matches {}'s", HouseName(a_cell), a_from));
			}
		}

		RE::TESObjectCELL* CurrentCell()
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			return player ? player->GetParentCell() : nullptr;
		}

		std::string CellKey(RE::TESObjectCELL* a_cell)
		{
			auto key = FormKey::From(a_cell);
			return key ? key->ToString() : std::string{};
		}

		void OnMessage(Net::Incoming&& a_in)
		{
			SKSE::GetTaskInterface()->AddTask([in = std::move(a_in)]() {
				if (!State::inGame || !Settings::Get().syncHouses) {
					return;
				}
				const std::string_view payload = in.payload;
				if (payload == "HELLO") {
					BroadcastSnapshot();
					return;
				}
				if (payload.starts_with("CFG|")) {
					const auto   f = SplitFields(payload);
					std::int64_t changed{};
					if (f.size() < 3 || std::from_chars(f[1].data(), f[1].data() + f[1].size(), changed).ec != std::errc{}) {
						return;
					}
					auto& settings = Settings::Get();
					if (changed <= settings.houseOwnerChanged) {
						return;
					}
					settings.houseOwner = std::string(f[2]);
					settings.houseOwnerChanged = changed;
					g_lastOwnerSeen = settings.houseOwner;
					Settings::WriteUser(L"Houses", L"sOwner", settings.houseOwner.empty() ? std::string(kEveryone) : settings.houseOwner);
					Settings::WriteUser(L"Houses", L"iOwnerChanged", std::to_string(changed));
					Settings::Get().ReloadIfChanged();
					g_lastCell.clear();  // re-apply the house we're standing in
					Notify(settings.houseOwner.empty() ?
							   std::format("{} set houses to: everyone's houses merge", DisplayName(in.senderName)) :
							   std::format("{} set the house owner to {}", DisplayName(in.senderName), settings.houseOwner));
					return;
				}
				if (!payload.starts_with("HOUSE|")) {
					return;
				}
				// Owner mode: only the owner's houses count.
				const bool exact = OwnerMode();
				if (exact && !IsOwner(in.senderName)) {
					return;
				}

				const auto header = SplitFields(payload.substr(0, payload.find('\n')));
				if (header.size() < 3) {
					return;
				}
				const auto cellKey = std::format("{}|{}", header[1], header[2]);
				House      incoming;
				std::size_t start = payload.find('\n');
				while (start != std::string_view::npos) {
					const auto end = payload.find('\n', start + 1);
					const auto line = payload.substr(start + 1, end == std::string_view::npos ? std::string_view::npos : end - start - 1);
					start = end;
					const auto fields = SplitFields(line);
					if (fields.size() >= 3) {
						incoming.markers[std::format("{}|{}", fields[0], fields[1])] = fields[2] == "1";
					}
				}

				{
					std::scoped_lock lock(g_lock);
					auto&            stored = g_houses[cellKey];
					if (exact) {
						stored = incoming;  // the owner's house is the truth
					} else if (stored.ours) {
						// Our own house: just remember anything extra they've furnished.
						for (const auto& [key, enabled] : incoming.markers) {
							if (enabled) {
								stored.markers[key] = true;
							}
						}
					} else {
						stored = incoming;
					}
				}

				auto* cell = ResolveCell(cellKey);
				if (cell && cell == CurrentCell()) {
					Apply(cell, incoming, DisplayName(in.senderName), exact);
				}
			});
		}
	}

	void Install()
	{
		Net::RegisterChannel(kChannel, &OnMessage);
		SKSE::log::info("House sync installed");
	}

	void OnGameReady()
	{
		g_lastCell.clear();
		g_holdScanUntil = {};
		g_lastOwnerSeen = Settings::Get().houseOwner;
	}

	void OnSettingsReloaded()
	{
		auto& settings = Settings::Get();
		if (settings.houseOwner == g_lastOwnerSeen) {
			return;
		}
		// Chosen in the menu just now: stamp it and tell the party.
		g_lastOwnerSeen = settings.houseOwner;
		settings.houseOwnerChanged = std::chrono::duration_cast<std::chrono::seconds>(
			std::chrono::system_clock::now().time_since_epoch()).count();
		Settings::WriteUser(L"Houses", L"iOwnerChanged", std::to_string(settings.houseOwnerChanged));
		settings.ReloadIfChanged();
		g_lastCell.clear();
		Net::Broadcast(kChannel, std::format("CFG|{}|{}", settings.houseOwnerChanged, settings.houseOwner));
		SKSE::log::info("House owner set to '{}'", settings.houseOwner);
	}

	void Tick()
	{
		if (!State::inGame || !Settings::Get().syncHouses) {
			return;
		}
		static std::chrono::steady_clock::time_point last{};
		const auto                                   now = std::chrono::steady_clock::now();
		if (now - last < kScanInterval) {
			return;
		}
		last = now;

		auto* cell = CurrentCell();
		if (!IsPlayerHouse(cell)) {
			g_lastCell.clear();
			return;
		}
		const auto key = CellKey(cell);
		if (key.empty()) {
			return;
		}

		// Just walked in: bring our copy up to date with what the party has shared.
		if (key != g_lastCell) {
			g_lastCell = key;
			auto* owner = cell->GetOwner();
			SKSE::log::info("Entered house {}: owner {:08X}, ours={}, sharing={}", HouseName(cell),
				owner ? owner->GetFormID() : 0, OwnedByPlayer(cell), WeShare());
			std::optional<House> shared;
			{
				std::scoped_lock lock(g_lock);
				if (auto it = g_houses.find(key); it != g_houses.end() && !it->second.markers.empty()) {
					shared = it->second;
				}
			}
			if (shared) {
				Apply(cell, *shared, std::string{}, OwnerMode() && !WeShare());
				return;
			}
		}

		// Inside a house we own: share its current state whenever it changes.
		if (!WeShare() || !OwnedByPlayer(cell) || now < g_holdScanUntil) {
			return;
		}
		House scanned;
		scanned.markers = ScanMarkers(cell);
		scanned.ours = true;
		{
			std::scoped_lock lock(g_lock);
			auto&            stored = g_houses[key];
			if (stored.ours && stored.markers == scanned.markers) {
				return;
			}
			stored = scanned;
		}
		if (Net::Broadcast(kChannel, Serialize(key, scanned))) {
			SKSE::log::info("Shared house {} ({} markers)", HouseName(cell), scanned.markers.size());
		}
	}

	void SendHello()
	{
		if (Settings::Get().syncHouses && Settings::Get().catchUpOnJoin) {
			Net::Broadcast(kChannel, "HELLO");
		}
	}

	void BroadcastSnapshot()
	{
		if (!State::inGame || !Settings::Get().syncHouses || !Settings::Get().catchUpOnJoin) {
			return;
		}
		static std::chrono::steady_clock::time_point last{};
		const auto                                   now = std::chrono::steady_clock::now();
		if (last != std::chrono::steady_clock::time_point{} && now - last < std::chrono::seconds(5)) {
			return;
		}
		last = now;

		std::vector<std::string> messages;
		const auto&              settings = Settings::Get();
		if (settings.houseOwnerChanged > 0) {
			messages.push_back(std::format("CFG|{}|{}", settings.houseOwnerChanged, settings.houseOwner));
		}
		if (WeShare()) {
			std::scoped_lock lock(g_lock);
			for (const auto& [key, house] : g_houses) {
				if (house.ours && !house.markers.empty()) {
					messages.push_back(Serialize(key, house));
				}
			}
		}
		for (const auto& message : messages) {
			Net::Broadcast(kChannel, message);
		}
	}

	void Save(SKSE::SerializationInterface* a_intfc)
	{
		std::map<std::string, House> houses;
		{
			std::scoped_lock lock(g_lock);
			houses = g_houses;
		}
		if (!a_intfc->OpenRecord(kRecordType, kRecordVersion)) {
			return;
		}
		const auto writeString = [&](const std::string& a_text) {
			const auto len = static_cast<std::uint16_t>(a_text.size());
			a_intfc->WriteRecordData(len);
			a_intfc->WriteRecordData(a_text.data(), len);
		};
		a_intfc->WriteRecordData(static_cast<std::uint32_t>(houses.size()));
		for (const auto& [key, house] : houses) {
			writeString(key);
			a_intfc->WriteRecordData(static_cast<std::uint8_t>(house.ours ? 1 : 0));
			a_intfc->WriteRecordData(static_cast<std::uint32_t>(house.markers.size()));
			for (const auto& [marker, enabled] : house.markers) {
				writeString(marker);
				a_intfc->WriteRecordData(static_cast<std::uint8_t>(enabled ? 1 : 0));
			}
		}
	}

	void Load(SKSE::SerializationInterface* a_intfc, std::uint32_t a_version)
	{
		if (a_version != kRecordVersion) {
			return;
		}
		const auto readString = [&]() {
			std::uint16_t len{};
			a_intfc->ReadRecordData(len);
			std::string text(len, '\0');
			a_intfc->ReadRecordData(text.data(), len);
			return text;
		};
		std::map<std::string, House> houses;
		std::uint32_t                houseCount{};
		a_intfc->ReadRecordData(houseCount);
		for (std::uint32_t i = 0; i < houseCount; ++i) {
			auto         key = readString();
			House        house;
			std::uint8_t ours{};
			a_intfc->ReadRecordData(ours);
			house.ours = ours != 0;
			std::uint32_t markerCount{};
			a_intfc->ReadRecordData(markerCount);
			for (std::uint32_t j = 0; j < markerCount; ++j) {
				auto         marker = readString();
				std::uint8_t enabled{};
				a_intfc->ReadRecordData(enabled);
				house.markers[marker] = enabled != 0;
			}
			houses[key] = std::move(house);
		}
		std::scoped_lock lock(g_lock);
		g_houses = std::move(houses);
	}

	void Revert()
	{
		std::scoped_lock lock(g_lock);
		g_houses.clear();
	}
}
