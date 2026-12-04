#include "PartyChest.h"

#include "FormKey.h"
#include "Net.h"
#include "Notify.h"
#include "Settings.h"
#include "State.h"

// The chest's contents are a list of (item, count), kept in every player's SKSE
// co-save. Anyone can open it at any time, including several players at once.
//
// Opening: a hidden, temporary container is spawned at the player, filled from the
// list and activated, which shows the normal container menu.
//
// Every individual move in or out of that container is sent immediately as a
// change ("+2 Iron Ingot", "-1 Steel Sword"). Everyone applies each change to their
// list exactly once, and to their own temporary container if they have the chest
// open right now, so open chests update live. Because changes are added up rather
// than whole lists being overwritten, people using the chest at the same time don't
// undo each other. The one thing that can't be prevented is two players taking the
// very last of an item within a fraction of a second of each other.
//
// Wire format on channel "togethersync.chest.v1":
//   OP|<opId>|<plugin>|<itemHex>|<+/-count>    one change
//   SET|<version>\n<plugin>|<itemHex>|<count>\n...   full list, for catch-up only
//   HELLO                                      sender loaded in; send SET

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

		RE::ObjectRefHandle g_openChest;   // our temporary container while open
		RE::FormID          g_openChestID{ 0 };
		RE::TESObjectCONT*  g_chestBase{ nullptr };
		// Only moves between the chest and the player's own inventory count as the
		// player's. Filling the chest or applying someone else's change moves items
		// to/from "nowhere", so those events are ignored automatically. The one case that
		// looks like a player move is handing back a unique item, so those are expected.
		constexpr RE::FormID                     kPlayerID = 0x14;
		std::mutex                               g_expectLock;
		std::multiset<std::pair<RE::FormID, std::int32_t>> g_expectedReturns;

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
				result.items[std::format("{}|{}", fields[0], fields[1])] = count;
			}
			return result;
		}

		RE::TESBoundObject* ResolveItem(const std::string& a_key)
		{
			const auto fields = SplitFields(a_key);
			const auto key = fields.size() >= 2 ? FormKey::Parse(fields[0], fields[1]) : std::nullopt;
			return key ? key->Resolve<RE::TESBoundObject>() : nullptr;
		}

		std::string Describe(const std::string& a_key, std::int32_t a_count)
		{
			const auto name = FormName(ResolveItem(a_key));
			return a_count > 1 ? std::format("{} x{}", name, a_count) : name;
		}

		// Extra data that a base-item copy would lose: enchantments, tempering, custom names, poison.
		bool HasUniqueData(RE::ExtraDataList* a_list)
		{
			using T = RE::ExtraDataType;
			return a_list && (a_list->HasType(T::kEnchantment) || a_list->HasType(T::kHealth) ||
								 a_list->HasType(T::kTextDisplayData) || a_list->HasType(T::kPoison));
		}

		RE::TESObjectREFR* OpenChest()
		{
			auto ref = g_openChest.get();
			return ref ? ref.get() : nullptr;
		}

		void RefreshMenu()
		{
			if (auto* queue = RE::UIMessageQueue::GetSingleton()) {
				queue->AddMessage(RE::BSFixedString(RE::ContainerMenu::MENU_NAME), RE::UI_MESSAGE_TYPE::kUpdate, nullptr);
			}
		}

		// Applies one change to the list (and our open chest). Returns false if already seen.
		bool ApplyOp(std::uint64_t a_op, const std::string& a_key, std::int32_t a_delta, bool a_toOpenChest)
		{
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
				auto* chest = OpenChest();
				auto* item = chest ? ResolveItem(a_key) : nullptr;
				if (chest && item) {
					if (a_delta > 0) {
						chest->AddObjectToContainer(item, nullptr, a_delta, nullptr);
					} else {
						const auto counts = chest->GetInventoryCounts([item](RE::TESBoundObject& a_obj) { return &a_obj == item; });
						const auto have = counts.contains(item) ? counts.at(item) : 0;
						const auto remove = std::min(have, -a_delta);
						if (remove > 0) {
							chest->RemoveItem(item, remove, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
						}
					}
					RefreshMenu();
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

		RE::TESObjectCONT* ChestBase()
		{
			if (!g_chestBase) {
				if (auto* factory = RE::IFormFactory::GetConcreteFormFactoryByType<RE::TESObjectCONT>()) {
					g_chestBase = factory->Create();
					if (g_chestBase) {
						g_chestBase->SetFullName("Party Chest");
					}
				}
			}
			return g_chestBase;
		}

		void Open()
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (!player || g_openChest) {
				return;
			}
			auto* base = ChestBase();
			auto  chest = base ? player->PlaceObjectAtMe(base, false) : nullptr;
			if (!chest) {
				Notify("TogetherSync: couldn't create the party chest");
				return;
			}

			std::map<std::string, std::int32_t> items;
			{
				std::scoped_lock lock(g_lock);
				items = g_contents.items;
			}
			for (const auto& [key, count] : items) {
				if (auto* item = ResolveItem(key)) {
					chest->AddObjectToContainer(item, nullptr, count, nullptr);
				} else {
					// Stays in the list untouched; it just can't be shown in this game.
					SKSE::log::warn("Party chest item {} isn't in your load order", key);
				}
			}

			g_openChest = chest->CreateRefHandle();
			g_openChestID = chest->GetFormID();
			// Give the new reference a frame to settle before opening it.
			SKSE::GetTaskInterface()->AddTask([handle = g_openChest]() {
				auto  ref = handle.get();
				auto* player = RE::PlayerCharacter::GetSingleton();
				if (ref && player) {
					ref->ActivateRef(player, 0, nullptr, 0, false);
				}
			});
		}

		void Close()
		{
			auto chest = g_openChest.get();
			g_openChest.reset();
			g_openChestID = 0;
			if (chest) {
				// Everything was already sent move by move; the container just goes away.
				chest->Disable();
				chest->SetDelete(true);
			}
		}

		// The player moved something into the chest: check it can be shared, then send it.
		void OnDeposit(RE::FormID a_baseID, std::int32_t a_count)
		{
			auto* chest = OpenChest();
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* item = RE::TESForm::LookupByID<RE::TESBoundObject>(a_baseID);
			if (!chest || !player || !item || a_count <= 0) {
				return;
			}
			const auto key = FormKey::From(item);

			// Hand back anything a plain copy would ruin (and player-made items, which
			// other games don't have at all).
			std::int32_t returned = 0;
			std::vector<std::pair<std::int32_t, RE::ExtraDataList*>> giveBack;
			for (auto& [obj, data] : chest->GetInventory([item](RE::TESBoundObject& a_obj) { return &a_obj == item; })) {
				auto& [count, entry] = data;
				if (!key) {
					giveBack.emplace_back(count, nullptr);
					continue;
				}
				if (entry && entry->extraLists) {
					for (auto* list : *entry->extraLists) {
						if (HasUniqueData(list)) {
							giveBack.emplace_back(std::max(1, list->GetCount()), list);
						}
					}
				}
			}
			if (!giveBack.empty()) {
					for (auto& [count, list] : giveBack) {
					{
						std::scoped_lock lock(g_expectLock);
						g_expectedReturns.emplace(item->GetFormID(), count);
					}
					chest->RemoveItem(item, count, RE::ITEM_REMOVE_REASON::kStoreInContainer, list, player);
					returned += count;
				}
					RefreshMenu();
				Notify("Enchanted, improved or player-made items can't go in the party chest - returned to you");
			}

			const auto shared = a_count - returned;
			if (key && shared > 0) {
				SendOp(key->ToString(), shared);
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
				} else if (payload.starts_with("SET|")) {
					// Catch-up only: adopt a list that has seen more changes than ours,
					// unless someone (us) has the chest open right now.
					auto incoming = ParseSet(payload);
					if (!incoming || g_openChest) {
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
				if (a_event && !a_event->opening && a_event->menuName == RE::ContainerMenu::MENU_NAME && g_openChest) {
					SKSE::GetTaskInterface()->AddTask([]() { Close(); });
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::TESContainerChangedEvent* a_event, RE::BSTEventSource<RE::TESContainerChangedEvent>*) override
			{
				const auto chestID = g_openChestID;
				if (!a_event || chestID == 0 || a_event->itemCount <= 0) {
					return RE::BSEventNotifyControl::kContinue;
				}
				if (a_event->oldContainer == kPlayerID && a_event->newContainer == chestID) {
					const auto base = a_event->baseObj;
					const auto count = a_event->itemCount;
					SKSE::GetTaskInterface()->AddTask([base, count]() { OnDeposit(base, count); });
				} else if (a_event->oldContainer == chestID && a_event->newContainer == kPlayerID) {
					const auto base = a_event->baseObj;
					const auto count = a_event->itemCount;
					{
						std::scoped_lock lock(g_expectLock);
						if (auto it = g_expectedReturns.find({ base, count }); it != g_expectedReturns.end()) {
							g_expectedReturns.erase(it);  // a unique item we handed back, not a take
							return RE::BSEventNotifyControl::kContinue;
						}
					}
					SKSE::GetTaskInterface()->AddTask([base, count]() {
						if (auto key = FormKey::FromID(base)) {
							SendOp(key->ToString(), -count);
						}
					});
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
			if (count > 0) {
				contents.items[key] = count;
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
		std::scoped_lock lock(g_expectLock);
		g_expectedReturns.clear();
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
