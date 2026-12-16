#include "PartyChest.h"

#include "FormKey.h"
#include "ItemCodec.h"
#include "Notify.h"
#include "Settings.h"
#include "State.h"

// The personal chest: a real chest placed by TogetherSync.esp (TogetherSync.esp|803) in a
// cell nobody can reach. The hotkey opens it from anywhere. It's an ordinary chest saved
// in each player's own save; nothing about it is sent to anyone.
//
// Up to 0.11 it could be shared through TogetherSync; that list is still read from old
// saves (co-save record CHST) and moved into the chest the first time it's opened.
// Trading between players is in the separate TogetherTrade mod.

namespace TS::PartyChest
{
	namespace
	{
		constexpr std::uint32_t kRecordVersion = 1;

		std::mutex                          g_lock;
		std::uint64_t                       g_oldVersion{ 0 };
		std::map<std::string, std::int32_t> g_oldItems;  // left over from the shared chest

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

		void MoveOldItemsInto(RE::TESObjectREFR* a_chest)
		{
			std::map<std::string, std::int32_t> old;
			{
				std::scoped_lock lock(g_lock);
				old.swap(g_oldItems);
			}
			if (old.empty()) {
				return;
			}
			std::int32_t moved = 0;
			std::map<std::string, std::int32_t> failed;
			for (const auto& [key, count] : old) {
				if (count > 0 && ItemCodec::AddTo(a_chest, key, count)) {
					moved += count;
				} else if (count > 0) {
					failed[key] = count;  // keep it; maybe the mod it's from comes back
				}
			}
			if (!failed.empty()) {
				std::scoped_lock lock(g_lock);
				for (const auto& [key, count] : failed) {
					g_oldItems[key] += count;
				}
			}
			Notify(std::format("Chest: moved {} item(s) from the old party chest into your chest", moved));
		}

		void Open()
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (!player || !player->GetParentCell() || !player->Is3DLoaded()) {
				return;
			}
			auto* chest = RealChest();
			if (!chest) {
				Notify("Chest: couldn't find your chest (see TogetherSync.log)");
				return;
			}
			MoveOldItemsInto(chest);
			SKSE::GetTaskInterface()->AddTask([handle = chest->CreateRefHandle()]() {
				auto  ref = handle.get();
				auto* player = RE::PlayerCharacter::GetSingleton();
				if (ref && player) {
					ref->ActivateRef(player, 0, nullptr, 0, false);
				}
			});
		}

		class EventSink final : public RE::BSTEventSink<RE::InputEvent*>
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
	// Only holds what's left of the old shared list (normally nothing).

	void Save(SKSE::SerializationInterface* a_intfc)
	{
		std::map<std::string, std::int32_t> items;
		std::uint64_t                       version{};
		{
			std::scoped_lock lock(g_lock);
			items = g_oldItems;
			version = g_oldVersion;
		}
		if (!a_intfc->OpenRecord(kRecordType, kRecordVersion)) {
			return;
		}
		a_intfc->WriteRecordData(version);
		a_intfc->WriteRecordData(static_cast<std::uint32_t>(items.size()));
		for (const auto& [key, count] : items) {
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
		std::uint64_t                       version{};
		std::uint32_t                       size{};
		std::map<std::string, std::int32_t> items;
		a_intfc->ReadRecordData(version);
		a_intfc->ReadRecordData(size);
		for (std::uint32_t i = 0; i < size && i < 100'000; ++i) {
			std::uint16_t len{};
			a_intfc->ReadRecordData(len);
			std::string key(len, '\0');
			a_intfc->ReadRecordData(key.data(), len);
			std::int32_t count{};
			a_intfc->ReadRecordData(count);
			if (count > 0 && count < 1'000'000'000) {
				items[ItemCodec::Canonical(key)] += count;
			}
		}
		std::scoped_lock lock(g_lock);
		g_oldVersion = version;
		g_oldItems = std::move(items);
	}

	void Revert()
	{
		std::scoped_lock lock(g_lock);
		g_oldVersion = 0;
		g_oldItems.clear();
	}

	void Install()
	{
		if (auto* input = RE::BSInputDeviceManager::GetSingleton()) {
			input->AddEventSink<RE::InputEvent*>(EventSink::Get());
		}
		SKSE::log::info("Chest installed (hotkey scan code {}); it's personal, nothing is shared", Settings::Get().partyChestKey);
	}
}
