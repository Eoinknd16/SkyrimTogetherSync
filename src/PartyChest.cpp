#include "PartyChest.h"

#include "FormKey.h"
#include "Net.h"
#include "Notify.h"
#include "Settings.h"
#include "State.h"

// The chest's contents are a simple list of (item, count), kept in every player's
// SKSE co-save and synced with a version number: the newest version wins.
//
// Wire format on channel "togethersync.chest.v1":
//   SET|<version>\n<plugin>|<localFormIdHex>|<count>\n...   full contents after a change
//   CLAIM                                                   sender opened the chest
//   RELEASE                                                 sender closed it
//   HELLO                                                   sender loaded in; send SET
//
// Opening: a hidden, temporary container is spawned at the player, filled from the
// list and activated, which shows the normal container menu. When the menu closes,
// its contents become the new list, and the temporary container is deleted.
// Only one player can have the chest open at a time.

namespace TS::PartyChest
{
	namespace
	{
		constexpr char          kChannel[] = "togethersync.chest.v1";
		constexpr std::uint32_t kRecordType = 'CHST';
		constexpr std::uint32_t kRecordVersion = 1;
		constexpr auto          kClaimTimeout = std::chrono::minutes(10);

		struct Contents
		{
			std::uint64_t                 version{ 0 };
			std::map<std::string, std::int32_t> items;  // FormKey string -> count
		};

		std::mutex g_lock;
		Contents   g_contents;

		// Who has the chest open right now (another player), if anyone.
		STRPM::ConnectionID                   g_holder{ 0 };
		std::string                           g_holderName;
		std::chrono::steady_clock::time_point g_holderSince{};

		RE::ObjectRefHandle g_openChest;  // our temporary container while open
		RE::TESObjectCONT*  g_chestBase{ nullptr };

		// ---- helpers ----

		std::string Serialize(const Contents& a_contents)
		{
			std::string out = std::format("SET|{}", a_contents.version);
			for (const auto& [key, count] : a_contents.items) {
				out += std::format("\n{}|{}", key, count);
			}
			return out;
		}

		std::optional<Contents> Parse(std::string_view a_payload)
		{
			const auto firstLine = a_payload.substr(0, a_payload.find('\n'));
			const auto header = SplitFields(firstLine);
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
				const auto fields = SplitFields(line);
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

		std::string ItemName(const std::string& a_key)
		{
			return FormName(ResolveItem(a_key));
		}

		// "put Iron Sword x2, Gold x100 in" / "took ... from" summary for notifications.
		std::string DescribeChange(const Contents& a_before, const Contents& a_after)
		{
			std::vector<std::string> added, removed;
			std::set<std::string>    keys;
			for (const auto& [k, v] : a_before.items) {
				keys.insert(k);
			}
			for (const auto& [k, v] : a_after.items) {
				keys.insert(k);
			}
			for (const auto& key : keys) {
				const auto before = a_before.items.contains(key) ? a_before.items.at(key) : 0;
				const auto after = a_after.items.contains(key) ? a_after.items.at(key) : 0;
				if (after == before) {
					continue;
				}
				const auto n = std::abs(after - before);
				auto       text = n > 1 ? std::format("{} x{}", ItemName(key), n) : ItemName(key);
				(after > before ? added : removed).push_back(std::move(text));
			}
			const auto join = [](const std::vector<std::string>& a_items) {
				std::string out;
				for (std::size_t i = 0; i < a_items.size() && i < 3; ++i) {
					out += (i ? ", " : "") + a_items[i];
				}
				if (a_items.size() > 3) {
					out += std::format(" and {} more", a_items.size() - 3);
				}
				return out;
			};
			std::string text;
			if (!added.empty()) {
				text = std::format("put {} in", join(added));
			}
			if (!removed.empty()) {
				text += std::format("{}took {} from", text.empty() ? "" : " and ", join(removed));
			}
			return text;
		}

		bool SomeoneElseHasIt(std::string& a_name)
		{
			std::scoped_lock lock(g_lock);
			if (g_holder == 0 || std::chrono::steady_clock::now() - g_holderSince > kClaimTimeout) {
				g_holder = 0;
				return false;
			}
			a_name = g_holderName;
			return true;
		}

		// Extra data that a base-item copy would lose: enchantments, tempering, custom names, poison.
		bool HasUniqueData(RE::ExtraDataList* a_list)
		{
			using T = RE::ExtraDataType;
			return a_list && (a_list->HasType(T::kEnchantment) || a_list->HasType(T::kHealth) ||
								 a_list->HasType(T::kTextDisplayData) || a_list->HasType(T::kPoison));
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
			if (std::string holder; SomeoneElseHasIt(holder)) {
				Notify(std::format("{} is using the party chest", DisplayName(holder)));
				return;
			}
			auto* base = ChestBase();
			if (!base) {
				Notify("TogetherSync: couldn't create the party chest");
				return;
			}
			auto chest = player->PlaceObjectAtMe(base, false);
			if (!chest) {
				Notify("TogetherSync: couldn't create the party chest");
				return;
			}

			Contents contents;
			{
				std::scoped_lock lock(g_lock);
				contents = g_contents;
			}
			for (const auto& [key, count] : contents.items) {
				if (auto* item = ResolveItem(key)) {
					chest->AddObjectToContainer(item, nullptr, count, nullptr);
				} else {
					SKSE::log::warn("Party chest item {} isn't in your load order; keeping it in the list", key);
				}
			}

			g_openChest = chest->CreateRefHandle();
			Net::Broadcast(kChannel, "CLAIM");
			// Give the new reference a frame to settle before opening it.
			SKSE::GetTaskInterface()->AddTask([handle = g_openChest]() {
				auto ref = handle.get();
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
			if (!chest) {
				Net::Broadcast(kChannel, "RELEASE");
				return;
			}
			auto* player = RE::PlayerCharacter::GetSingleton();

			Contents before;
			{
				std::scoped_lock lock(g_lock);
				before = g_contents;
			}

			// Items that can't be stored as a plain copy go back to the player.
			std::vector<std::tuple<RE::TESBoundObject*, std::int32_t, RE::ExtraDataList*>> giveBack;
			Contents                                                                      after;
			after.version = before.version + 1;
			for (auto& [item, data] : chest->GetInventory()) {
				auto& [count, entry] = data;
				if (!item || count <= 0) {
					continue;
				}
				std::int32_t keep = count;
				if (entry && entry->extraLists) {
					for (auto* list : *entry->extraLists) {
						if (HasUniqueData(list)) {
							const auto n = std::max(1, list->GetCount());
							giveBack.emplace_back(item, n, list);
							keep -= n;
						}
					}
				}
				auto key = FormKey::From(item);
				if (!key) {
					// Player-made potions/poisons/enchanted gear are runtime forms other games don't have.
					giveBack.emplace_back(item, keep, nullptr);
					keep = 0;
				}
				if (keep > 0) {
					after.items[key->ToString()] += keep;
				}
			}
			if (player) {
				for (auto& [item, count, list] : giveBack) {
					chest->RemoveItem(item, count, RE::ITEM_REMOVE_REASON::kStoreInContainer, list, player);
				}
			}
			if (!giveBack.empty()) {
				Notify("Enchanted, improved or player-made items can't go in the party chest - returned to you");
			}

			chest->Disable();
			chest->SetDelete(true);

			if (after.items == before.items) {
				Net::Broadcast(kChannel, "RELEASE");
				return;
			}
			{
				std::scoped_lock lock(g_lock);
				after.version = std::max(after.version, g_contents.version + 1);
				g_contents = after;
			}
			Net::Broadcast(kChannel, Serialize(after));
			Net::Broadcast(kChannel, "RELEASE");
			SKSE::log::info("Party chest changed: {}", DescribeChange(before, after));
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
				} else if (payload == "CLAIM") {
					std::scoped_lock lock(g_lock);
					g_holder = in.sender;
					g_holderName = in.senderName;
					g_holderSince = std::chrono::steady_clock::now();
				} else if (payload == "RELEASE") {
					std::scoped_lock lock(g_lock);
					if (g_holder == in.sender) {
						g_holder = 0;
					}
				} else if (payload.starts_with("SET|")) {
					auto incoming = Parse(payload);
					if (!incoming) {
						return;
					}
					Contents before;
					{
						std::scoped_lock lock(g_lock);
						if (incoming->version <= g_contents.version) {
							return;
						}
						before = g_contents;
						g_contents = *incoming;
					}
					if (const auto change = DescribeChange(before, *incoming); !change.empty()) {
						Notify(std::format("{} {} the party chest", DisplayName(in.senderName), change));
					}
				}
			});
		}

		// ---- input and menus ----

		class EventSink final :
			public RE::BSTEventSink<RE::InputEvent*>,
			public RE::BSTEventSink<RE::MenuOpenCloseEvent>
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

		// ---- save game ----

		void OnSave(SKSE::SerializationInterface* a_intfc)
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

		void OnLoad(SKSE::SerializationInterface* a_intfc)
		{
			std::uint32_t type{}, version{}, length{};
			while (a_intfc->GetNextRecordInfo(type, version, length)) {
				if (type != kRecordType || version != kRecordVersion) {
					continue;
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
		}

		void OnRevert(SKSE::SerializationInterface*)
		{
			std::scoped_lock lock(g_lock);
			g_contents = {};
			g_holder = 0;
		}
	}

	void RegisterSerialization()
	{
		auto* serialization = SKSE::GetSerializationInterface();
		serialization->SetUniqueID('TSYN');
		serialization->SetSaveCallback(OnSave);
		serialization->SetLoadCallback(OnLoad);
		serialization->SetRevertCallback(OnRevert);
	}

	void Install()
	{
		Net::RegisterChannel(kChannel, &OnMessage);
		if (auto* input = RE::BSInputDeviceManager::GetSingleton()) {
			input->AddEventSink(EventSink::Get());
		}
		if (auto* ui = RE::UI::GetSingleton()) {
			ui->AddEventSink<RE::MenuOpenCloseEvent>(EventSink::Get());
		}
		SKSE::log::info("Party chest installed (hotkey scan code {})", Settings::Get().partyChestKey);
	}

	void OnGameReady()
	{
		g_openChest.reset();
		std::scoped_lock lock(g_lock);
		g_holder = 0;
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
