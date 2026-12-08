#include "PartyChest.h"

#include "FormKey.h"
#include "ItemCodec.h"
#include "Net.h"
#include "Notify.h"
#include "Settings.h"
#include "State.h"

// The party chest is a real chest placed by TogetherSync.esp in a cell nobody can reach
// (TogetherSync.esp|803). The hotkey opens it remotely from anywhere.
//
// Two ways to keep it the same for everyone (MCM "Who syncs the chest"):
//
// 0 - Skyrim Together: it's a normal game chest, saved in each save like any other, and we
//     only open it. The first time, whatever the old shared list held is moved into it.
//
// 1 - TogetherSync: the shared list (kept in every player's co-save) is the real contents.
//     Opening empties the chest and fills it from the list; every move in or out is
//     rescanned and sent as a change ("+2 Iron Ingot", "-1 Steel Sword"); everyone applies
//     each change once, live, to their open chest too. Closing empties it again.
//     Items are described with ItemCodec, so improved, renamed, enchanted and player-made
//     items keep what makes them unique. Two players taking the very last of an item in
//     the same instant is the one case this can't prevent.
//
// Wire format on channel "togethersync.chest.v1":
//   OP|<opId>|<item key>|<+/-count>    one change (item key: see ItemCodec.h)
//   SET|<version>\n<plugin>|<itemHex>|<count>\n...   full list, for catch-up only
//   HELLO                                      sender loaded in; send SET
//   MIGRATED                                   sender moved the old list into the real chest

namespace TS::PartyChest
{
	namespace
	{
		constexpr char          kChannel[] = "togethersync.chest.v1";
		constexpr std::uint32_t kRecordVersion = 1;

		struct Contents
		{
			// Number of changes applied so far. Everyone applies the same changes, so a
			// higher number means a more up-to-date list (used only for catch-up).
			std::uint64_t                       version{ 0 };
			std::map<std::string, std::int32_t> items;  // FormKey string -> count
		};

		std::mutex               g_lock;
		Contents                 g_contents;
		std::set<std::uint64_t>  g_seenOps;

		RE::ObjectRefHandle g_openChest;   // our container while it's open (main thread only)
		// Read from event threads, so these two are atomic.
		std::atomic<RE::FormID> g_openChestID{ 0 };
		std::atomic<bool>       g_isOpen{ false };
		std::chrono::steady_clock::time_point g_openedAt{};
		// Only moves between the chest and the player's own inventory count as the
		// player's; filling the chest or applying someone else's change moves items
		// to/from "nowhere", so those events are ignored.
		constexpr RE::FormID kPlayerID = 0x14;
		// What our open chest held after the last scan, per item key.
		std::map<std::string, std::int32_t> g_snapshot;

		// ---- helpers ----

		std::uint64_t NewOpID()
		{
			static std::mt19937_64 rng{ std::random_device{}() ^
										static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) };
			std::uint64_t id = 0;
			while (id == 0) {
				id = rng();
			}
			return id;
		}

		std::string Serialize(const Contents& a_contents)
		{
			std::string out = std::format("SET|{}", a_contents.version);
			for (const auto& [key, count] : a_contents.items) {
				out += std::format("\n{}|{}", key, count);
			}
			return out;
		}

		std::optional<Contents> ParseSet(std::string_view a_payload)
		{
			const auto header = SplitFields(a_payload.substr(0, a_payload.find('\n')));
			Contents   result;
			if (header.size() < 2 || header[0] != "SET" ||
				std::from_chars(header[1].data(), header[1].data() + header[1].size(), result.version).ec != std::errc{}) {
				return std::nullopt;
			}
			std::size_t start = a_payload.find('\n');
			while (start != std::string_view::npos) {
				const auto end = a_payload.find('\n', start + 1);
				const auto line = a_payload.substr(start + 1, end == std::string_view::npos ? std::string_view::npos : end - start - 1);
				start = end;
				const auto   fields = SplitFields(line);
				std::int32_t count{};
				if (fields.size() < 3 || std::from_chars(fields[2].data(), fields[2].data() + fields[2].size(), count).ec != std::errc{} || count <= 0) {
					continue;
				}
				result.items[ItemCodec::Canonical(std::format("{}|{}", fields[0], fields[1]))] += count;
			}
			return result;
		}

		std::string Describe(const std::string& a_key, std::int32_t a_count)
		{
			const auto name = ItemCodec::DisplayName(a_key);
			return a_count > 1 ? std::format("{} x{}", name, a_count) : name;
		}

		RE::TESObjectREFR* OpenChest()
		{
			auto ref = g_openChest.get();
			return ref ? ref.get() : nullptr;
		}

		// Removes everything from our container. The shared list is the real contents;
		// the container only shows it while open.
		void ClearChest(RE::TESObjectREFR* a_chest)
		{
			if (!a_chest) {
				return;
			}
			for (auto& [item, data] : ItemCodec::Entries(a_chest)) {
				auto& [count, lists] = data;
				std::int32_t plain = count;
				// Improved / renamed / enchanted items sit in their own stacks and are only
				// removed when their extra data is passed in; otherwise they'd be left behind
				// and show up again (duplicated) the next time the chest is opened.
				for (auto* list : lists) {
					const auto n = std::max(1, list->GetCount());
					a_chest->RemoveItem(item, n, RE::ITEM_REMOVE_REASON::kRemove, list, nullptr);
					plain -= n;
				}
				if (plain > 0) {
					a_chest->RemoveItem(item, plain, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
				}
			}
		}

		void RefreshMenu()
		{
			if (auto* queue = RE::UIMessageQueue::GetSingleton()) {
				queue->AddMessage(RE::BSFixedString(RE::ContainerMenu::MENU_NAME), RE::UI_MESSAGE_TYPE::kUpdate, nullptr);
			}
		}

		// Applies one change to the list (and our open chest). Returns false if already seen.
		bool ApplyOp(std::uint64_t a_op, const std::string& a_rawKey, std::int32_t a_delta, bool a_toOpenChest)
		{
			const auto a_key = ItemCodec::Canonical(a_rawKey);
			{
				std::scoped_lock lock(g_lock);
				if (!g_seenOps.insert(a_op).second) {
					return false;
				}
				auto& count = g_contents.items[a_key];
				count = std::max(0, count + a_delta);
				if (count == 0) {
					g_contents.items.erase(a_key);
				}
				++g_contents.version;
			}
			if (a_toOpenChest) {
				if (auto* chest = OpenChest()) {
					std::int32_t applied = 0;
					if (a_delta > 0) {
						applied = ItemCodec::AddTo(chest, a_key, a_delta) ? a_delta : 0;
					} else {
						applied = -ItemCodec::RemoveFrom(chest, a_key, -a_delta);
					}
					if (applied != 0) {
						auto& count = g_snapshot[a_key];
						count = std::max(0, count + applied);
						if (count == 0) {
							g_snapshot.erase(a_key);
						}
						RefreshMenu();
					}
				}
			}
			return true;
		}

		void SendOp(const std::string& a_key, std::int32_t a_delta)
		{
			const auto id = NewOpID();
			ApplyOp(id, a_key, a_delta, false);  // our container already reflects it
			Net::Broadcast(kChannel, std::format("OP|{}|{}|{:+}", id, a_key, a_delta));
			SKSE::log::info("Party chest: {} {}", a_delta > 0 ? "put in" : "took out", Describe(a_key, std::abs(a_delta)));
		}

		// ---- opening and closing ----


		void Close();

		// The party chest is a real chest in TogetherSync.esp, in a cell nobody can reach.
		RE::TESObjectREFR* RealChest()
		{
			static bool logged = false;
			auto*       handler = RE::TESDataHandler::GetSingleton();
			const auto* plugin = handler ? handler->LookupModByName("TogetherSync.esp") : nullptr;
			if (!plugin || plugin->GetCompileIndex() == 0xFF) {
				if (!logged) {
					SKSE::log::warn("Party chest: TogetherSync.esp is not in the load order");
					logged = true;
				}
				return nullptr;
			}
			// 1) Our own resolver (handles ESL-flagged plugins in full slots).
			if (auto key = FormKey::Parse("TogetherSync.esp", "803")) {
				if (auto* ref = key->Resolve<RE::TESObjectREFR>()) {
					return ref;
				}
			}
			// 2) The game's own ID for it, straight from where the plugin is loaded.
			const auto index = plugin->GetCompileIndex();
			const RE::FormID id = index == 0xFE ?
			                          0xFE000000 | (static_cast<RE::FormID>(plugin->GetSmallFileCompileIndex()) << 12) | 0x803 :
			                          (static_cast<RE::FormID>(index) << 24) | 0x803;
			auto* form = RE::TESForm::LookupByID(id);
			if (auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr) {
				return ref;
			}
			// 3) CommonLib's lookup.
			if (auto* ref = handler->LookupForm<RE::TESObjectREFR>(0x803, "TogetherSync.esp")) {
				return ref;
			}
			if (!logged) {
				auto* base = handler->LookupForm(0x801, "TogetherSync.esp");
				auto* cell = handler->LookupForm(0x802, "TogetherSync.esp");
				auto* quest = handler->LookupForm(0x800, "TogetherSync.esp");
				SKSE::log::warn("Party chest: chest reference not found. plugin index {:02X} light index {:03X}, "
				                "looked up {:08X} -> {} (type {}), base {}, cell {}, quest {}",
					index, plugin->GetSmallFileCompileIndex(), id, form ? "found" : "nothing",
					form ? static_cast<int>(form->GetFormType()) : -1, base ? "found" : "missing",
					cell ? "found" : "missing", quest ? "found" : "missing");
				logged = true;
			}
			return nullptr;
		}

		void ActivateLater(RE::TESObjectREFR* a_chest)
		{
			SKSE::GetTaskInterface()->AddTask([handle = a_chest->CreateRefHandle()]() {
				auto  ref = handle.get();
				auto* player = RE::PlayerCharacter::GetSingleton();
				if (ref && player) {
					ref->ActivateRef(player, 0, nullptr, 0, false);
				}
			});
		}

		// Mode "Skyrim Together": it's just a normal chest. We only open it, and once move
		// whatever the old shared list held into it.
		void OpenNative(RE::TESObjectREFR* a_chest)
		{
			Contents old;
			{
				std::scoped_lock lock(g_lock);
				old = g_contents;
			}
			if (!old.items.empty() && ItemCodec::Entries(a_chest).empty()) {
				std::int32_t moved = 0;
				for (const auto& [key, count] : old.items) {
					if (count > 0 && ItemCodec::AddTo(a_chest, key, count)) {
						moved += count;
					}
				}
				{
					// Empty list with a higher version, so the others drop their copy too
					// (and nobody moves the same items in twice).
					std::scoped_lock lock(g_lock);
					g_contents.items.clear();
					g_contents.version = old.version + 1;
				}
				Net::Broadcast(kChannel, "MIGRATED");
				Notify(std::format("Party chest: moved {} item(s) from the old party chest into the new one", moved));
				SKSE::log::info("Party chest: moved {} item(s) from the old shared list into the real chest", moved);
			}
			ActivateLater(a_chest);
		}

		void Open()
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (!player) {
				return;
			}
			if (g_isOpen) {
				// Still marked open but no container menu is showing (the activation never
				// happened, or the close event was missed): tidy up instead of staying stuck.
				auto* ui = RE::UI::GetSingleton();
				const bool menuOpen = ui && ui->IsMenuOpen(RE::ContainerMenu::MENU_NAME);
				if (menuOpen || std::chrono::steady_clock::now() - g_openedAt < std::chrono::seconds(3)) {
					return;
				}
				SKSE::log::warn("Party chest was marked open with no menu showing; resetting");
				Close();
			}
			if (!player->GetParentCell() || !player->Is3DLoaded()) {
				return;
			}
			RE::NiPointer<RE::TESObjectREFR> chest{ RealChest() };
			if (!chest) {
				Notify("Party chest: couldn't find the party chest (see TogetherSync.log)");
				return;
			}
			if (Settings::Get().partyChestMode != 1) {
				OpenNative(chest.get());
				return;
			}
			// Mode "TogetherSync": offline, changes can't reach anyone, so the lists would drift apart.
			if (!Net::IsConnected()) {
				Notify("Party chest: connect to the Skyrim Together server first");
				return;
			}
			// Mode "TogetherSync": the shared list is the real contents; the chest only shows
			// it while open, so start from empty and fill it.
			ClearChest(chest.get());

			std::map<std::string, std::int32_t> items;
			{
				std::scoped_lock lock(g_lock);
				items = g_contents.items;
			}
			std::size_t skipped = 0;
			for (const auto& [key, count] : items) {
				if (count <= 0) {
					continue;
				}
				if (!ItemCodec::AddTo(chest.get(), key, count)) {
					++skipped;
					// Stays in the list untouched; it just can't be shown in this game.
					SKSE::log::warn("Party chest item {} couldn't be recreated here", key);
				}
			}
			if (skipped > 0) {
				Notify(std::format("Party chest: {} item(s) can't be shown in your game (kept safe for the others)", skipped));
			}
			g_snapshot = ItemCodec::Snapshot(chest.get());

			g_openChest = chest->CreateRefHandle();
			g_openChestID = chest->GetFormID();
			g_isOpen = true;
			g_openedAt = std::chrono::steady_clock::now();
			ActivateLater(chest.get());
		}

		// Compares the open chest with the last scan and sends the difference.
		void Rescan()
		{
			auto* chest = OpenChest();
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (!chest || !player) {
				return;
			}

			// Anything that can't be described at all goes straight back (should be rare).
			bool returned = false;
			for (auto& [item, data] : ItemCodec::Entries(chest)) {
				const auto count = data.first;
				if (count > 0 && ItemCodec::Encode(item, nullptr).empty()) {
					chest->RemoveItem(item, count, RE::ITEM_REMOVE_REASON::kStoreInContainer, nullptr, player);
					returned = true;
				}
			}
			if (returned) {
				RefreshMenu();
				Notify("That item can't be shared through the party chest - returned to you");
			}

			auto current = ItemCodec::Snapshot(chest);
			std::set<std::string> keys;
			for (const auto& [k, v] : current) {
				keys.insert(k);
			}
			for (const auto& [k, v] : g_snapshot) {
				keys.insert(k);
			}
			for (const auto& key : keys) {
				const auto before = g_snapshot.contains(key) ? g_snapshot.at(key) : 0;
				const auto after = current.contains(key) ? current.at(key) : 0;
				if (after != before) {
					SendOp(key, after - before);
				}
			}
			g_snapshot = std::move(current);
		}

		void Close()
		{
			Rescan();  // catch any last move before the chest goes away
			auto chest = g_openChest.get();
			g_openChest.reset();
			g_openChestID = 0;
			g_isOpen = false;
			g_snapshot.clear();
			if (chest) {
				// Empty again: in this mode the shared list is the real contents.
				ClearChest(chest.get());
			}
		}

		// ---- network ----

		void OnMessage(Net::Incoming&& a_in)
		{
			SKSE::GetTaskInterface()->AddTask([in = std::move(a_in)]() {
				if (!State::inGame || !Settings::Get().partyChest) {
					return;
				}
				const std::string_view payload = in.payload;
				if (payload == "HELLO") {
					BroadcastSnapshot();
				} else if (payload.starts_with("OP|")) {
					// OP|id|plugin|hex|delta
					const auto    f = SplitFields(payload);
					std::uint64_t id{};
					std::int32_t  delta{};
					if (f.size() < 5 || std::from_chars(f[1].data(), f[1].data() + f[1].size(), id).ec != std::errc{}) {
						return;
					}
					auto deltaText = f[4];
					if (!deltaText.empty() && deltaText.front() == '+') {
						deltaText.remove_prefix(1);
					}
					if (std::from_chars(deltaText.data(), deltaText.data() + deltaText.size(), delta).ec != std::errc{} || delta == 0) {
						return;
					}
					const auto key = std::format("{}|{}", f[2], f[3]);
					if (ApplyOp(id, key, delta, true)) {
						Notify(std::format("{} {} {} the party chest", DisplayName(in.senderName),
							delta > 0 ? "put" : "took", Describe(key, std::abs(delta)) + (delta > 0 ? " in" : " from")));
					}
				} else if (payload == "MIGRATED") {
					// Someone moved the old shared list into the real chest: drop our copy.
					std::scoped_lock lock(g_lock);
					if (!g_contents.items.empty()) {
						g_contents.items.clear();
						++g_contents.version;
						SKSE::log::info("Party chest: old shared list cleared ({} moved it into the new chest)", DisplayName(in.senderName));
					}
				} else if (payload.starts_with("SET|")) {
					// Catch-up only: adopt a list that has seen more changes than ours,
					// unless someone (us) has the chest open right now.
					auto incoming = ParseSet(payload);
					if (!incoming || g_isOpen) {
						return;
					}
					std::scoped_lock lock(g_lock);
					if (incoming->version > g_contents.version) {
						g_contents = std::move(*incoming);
						SKSE::log::info("Party chest caught up from {} (version {})", DisplayName(in.senderName), g_contents.version);
					}
				}
				// CLAIM / RELEASE from TogetherSync 0.4-0.7 are ignored: the chest no longer locks.
			});
		}

		// ---- input, menus and container moves ----

		class EventSink final :
			public RE::BSTEventSink<RE::InputEvent*>,
			public RE::BSTEventSink<RE::MenuOpenCloseEvent>,
			public RE::BSTEventSink<RE::TESContainerChangedEvent>
		{
		public:
			static EventSink* Get()
			{
				static EventSink singleton;
				return &singleton;
			}

			RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_events, RE::BSTEventSource<RE::InputEvent*>*) override
			{
				if (!a_events || !State::inGame || !Settings::Get().partyChest) {
					return RE::BSEventNotifyControl::kContinue;
				}
				for (auto* event = *a_events; event; event = event->next) {
					auto* button = event->AsButtonEvent();
					if (!button || button->GetDevice() != RE::INPUT_DEVICE::kKeyboard || !button->IsDown() ||
						button->GetIDCode() != static_cast<std::uint32_t>(Settings::Get().partyChestKey)) {
						continue;
					}
					if (IsBlockedByMenu()) {
						continue;
					}
					SKSE::GetTaskInterface()->AddTask([]() { Open(); });
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
			{
				if (a_event && !a_event->opening && a_event->menuName == RE::ContainerMenu::MENU_NAME && g_isOpen) {
					SKSE::GetTaskInterface()->AddTask([]() { Close(); });
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::TESContainerChangedEvent* a_event, RE::BSTEventSource<RE::TESContainerChangedEvent>*) override
			{
				const RE::FormID chestID = g_openChestID;
				if (!a_event || chestID == 0 || a_event->itemCount <= 0) {
					return RE::BSEventNotifyControl::kContinue;
				}
				const bool playerMove = (a_event->oldContainer == kPlayerID && a_event->newContainer == chestID) ||
				                        (a_event->oldContainer == chestID && a_event->newContainer == kPlayerID);
				if (playerMove) {
					SKSE::GetTaskInterface()->AddTask([]() { Rescan(); });
				}
				return RE::BSEventNotifyControl::kContinue;
			}

		private:
			EventSink() = default;

			// Skyrim Souls keeps the game running in menus, so check for menus directly.
			static bool IsBlockedByMenu()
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
		};
	}

	// ---- save game (called from Serialization.cpp) ----

	void Save(SKSE::SerializationInterface* a_intfc)
	{
		Contents contents;
		{
			std::scoped_lock lock(g_lock);
			contents = g_contents;
		}
		if (!a_intfc->OpenRecord(kRecordType, kRecordVersion)) {
			return;
		}
		a_intfc->WriteRecordData(contents.version);
		a_intfc->WriteRecordData(static_cast<std::uint32_t>(contents.items.size()));
		for (const auto& [key, count] : contents.items) {
			const auto len = static_cast<std::uint16_t>(key.size());
			a_intfc->WriteRecordData(len);
			a_intfc->WriteRecordData(key.data(), len);
			a_intfc->WriteRecordData(count);
		}
	}

	void Load(SKSE::SerializationInterface* a_intfc, std::uint32_t a_version)
	{
		if (a_version != kRecordVersion) {
			return;
		}
		Contents      contents;
		std::uint32_t size{};
		a_intfc->ReadRecordData(contents.version);
		a_intfc->ReadRecordData(size);
		for (std::uint32_t i = 0; i < size; ++i) {
			std::uint16_t len{};
			a_intfc->ReadRecordData(len);
			std::string key(len, '\0');
			a_intfc->ReadRecordData(key.data(), len);
			std::int32_t count{};
			a_intfc->ReadRecordData(count);
			if (count > 0 && count < 1'000'000'000) {
				contents.items[ItemCodec::Canonical(key)] += count;
			}
		}
		std::scoped_lock lock(g_lock);
		g_contents = std::move(contents);
	}

	void Revert()
	{
		std::scoped_lock lock(g_lock);
		g_contents = {};
		g_seenOps.clear();
	}

	void Install()
	{
		Net::RegisterChannel(kChannel, &OnMessage);
		if (auto* input = RE::BSInputDeviceManager::GetSingleton()) {
			input->AddEventSink<RE::InputEvent*>(EventSink::Get());
		}
		if (auto* ui = RE::UI::GetSingleton()) {
			ui->AddEventSink<RE::MenuOpenCloseEvent>(EventSink::Get());
		}
		RE::ScriptEventSourceHolder::GetSingleton()->AddEventSink<RE::TESContainerChangedEvent>(EventSink::Get());
		SKSE::log::info("Party chest installed (hotkey scan code {})", Settings::Get().partyChestKey);
	}

	void OnGameReady()
	{
		g_openChest.reset();
		g_openChestID = 0;
		g_isOpen = false;
		g_snapshot.clear();
	}

	void SendHello()
	{
		if (Settings::Get().partyChest) {
			Net::Broadcast(kChannel, "HELLO");
		}
	}

	void BroadcastSnapshot()
	{
		if (!State::inGame || !Settings::Get().partyChest) {
			return;
		}
		static std::chrono::steady_clock::time_point last{};
		const auto                                   now = std::chrono::steady_clock::now();
		if (last != std::chrono::steady_clock::time_point{} && now - last < std::chrono::seconds(5)) {
			return;
		}
		last = now;
		Contents contents;
		{
			std::scoped_lock lock(g_lock);
			contents = g_contents;
		}
		if (contents.version > 0) {
			Net::Broadcast(kChannel, Serialize(contents));
		}
	}
}
