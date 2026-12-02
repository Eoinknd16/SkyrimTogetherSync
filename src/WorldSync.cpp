#include "WorldSync.h"

#include "FormKey.h"
#include "Net.h"
#include "Notify.h"
#include "Papyrus.h"
#include "Settings.h"
#include "State.h"

// Wire format on channel "togethersync.world.v1":
//   MAP|<plugin>|<markerRefHex>              someone discovered this map marker
//   LOCK|<plugin>|<refHex>                   someone unlocked this door/container
//   ALCH|<plugin>|<ingredientHex>|<flags>    known effect bits (0-15) of an ingredient
//   WSNAP\nM|<plugin>|<hex>\nA|<plugin>|<hex>|<flags>\n...   catch-up snapshot
//   HELLO                                    sender just loaded in; please send WSNAP

namespace TS::WorldSync
{
	namespace
	{
		constexpr char kChannel[] = "togethersync.world.v1";

		std::mutex           g_lock;
		std::set<RE::FormID> g_markerEcho;  // markers we added from a remote message
		std::set<RE::FormID> g_lockEcho;    // refs we unlocked from a remote message
		std::set<std::string> g_pendingUnlocks;  // FormKeys of refs not loaded yet
		std::map<RE::FormID, std::uint16_t> g_knownEffects;  // ingredient -> effect bits we know

		RE::MapMarkerData* GetMarkerData(RE::TESObjectREFR* a_ref)
		{
			if (!a_ref) {
				return nullptr;
			}
			auto* extra = a_ref->extraList.GetByType<RE::ExtraMapMarker>();
			return extra ? extra->mapData : nullptr;
		}

		bool IsDiscovered(RE::MapMarkerData* a_data)
		{
			return a_data && a_data->flags.all(RE::MapMarkerData::Flag::kVisible) && a_data->flags.all(RE::MapMarkerData::Flag::kCanTravelTo);
		}

		// Map markers the player knows about (visible on the world map).
		std::vector<RE::TESObjectREFR*> PlayerMapMarkers()
		{
			std::vector<RE::TESObjectREFR*> result;
			auto*                           player = RE::PlayerCharacter::GetSingleton();
			if (!player) {
				return result;
			}
			for (auto& handle : player->GetPlayerRuntimeData().currentMapMarkers) {
				if (auto ref = handle.get()) {
					result.push_back(ref.get());
				}
			}
			return result;
		}

		std::string MarkerName(RE::MapMarkerData* a_data)
		{
			const char* name = a_data ? a_data->locationName.GetFullName() : nullptr;
			return (name && *name) ? name : "a location";
		}

		// ---- map markers ----

		bool ApplyMarker(const FormKey& a_key)
		{
			auto* ref = a_key.Resolve<RE::TESObjectREFR>();
			auto* data = GetMarkerData(ref);
			if (!data || IsDiscovered(data)) {
				return false;
			}
			{
				std::scoped_lock lock(g_lock);
				g_markerEcho.insert(ref->GetFormID());
			}
			// AddToMap(abAllowFastTravel = true), the same call quests use to reveal markers.
			if (!Papyrus::CallRefMethod(ref, "AddToMap", true)) {
				data->flags.set(RE::MapMarkerData::Flag::kVisible);
				data->flags.set(RE::MapMarkerData::Flag::kCanTravelTo);
			}
			return true;
		}

		// ---- locks ----

		bool TryUnlock(const FormKey& a_key)
		{
			auto* ref = a_key.Resolve<RE::TESObjectREFR>();
			if (!ref) {
				return false;  // its cell isn't loaded; retried when cells load
			}
			if (ref->IsLocked()) {
				{
					std::scoped_lock lock(g_lock);
					g_lockEcho.insert(ref->GetFormID());
				}
				// Lock(abLock = false, abAsOwner = false)
				if (!Papyrus::CallRefMethod(ref, "Lock", false, false)) {
					if (auto* lockData = ref->GetLock()) {
						lockData->SetLocked(false);
						ref->AddLockChange();
					}
				}
				SKSE::log::info("Unlocked {} ({})", a_key.ToString(), FormName(ref->GetBaseObject()));
			}
			return true;
		}

		void RetryPendingUnlocks()
		{
			std::vector<std::string> pending;
			{
				std::scoped_lock lock(g_lock);
				pending.assign(g_pendingUnlocks.begin(), g_pendingUnlocks.end());
			}
			for (const auto& text : pending) {
				const auto fields = SplitFields(text);
				const auto key = fields.size() >= 2 ? FormKey::Parse(fields[0], fields[1]) : std::nullopt;
				if (!key || TryUnlock(*key)) {
					std::scoped_lock lock(g_lock);
					g_pendingUnlocks.erase(text);
				}
			}
		}

		// ---- alchemy ----

		bool LearnEffects(RE::IngredientItem* a_ingredient, std::uint16_t a_flags)
		{
			if (!a_ingredient) {
				return false;
			}
			const auto missing = static_cast<std::uint16_t>(a_flags & ~a_ingredient->gamedata.knownEffectFlags);
			bool       learned = false;
			for (std::uint32_t i = 0; i < 4; ++i) {
				if (missing & (1u << i)) {
					learned |= a_ingredient->LearnEffect(i);
				}
			}
			std::scoped_lock lock(g_lock);
			g_knownEffects[a_ingredient->GetFormID()] = a_ingredient->gamedata.knownEffectFlags;
			return learned;
		}

		// Compares every ingredient against what we last saw and shares new knowledge.
		void ScanAlchemy(bool a_broadcast)
		{
			auto* handler = RE::TESDataHandler::GetSingleton();
			if (!handler) {
				return;
			}
			for (auto* ingredient : handler->GetFormArray<RE::IngredientItem>()) {
				if (!ingredient) {
					continue;
				}
				const auto flags = ingredient->gamedata.knownEffectFlags;
				std::uint16_t previous = 0;
				{
					std::scoped_lock lock(g_lock);
					auto&            slot = g_knownEffects[ingredient->GetFormID()];
					previous = slot;
					slot = flags;
				}
				if (!a_broadcast || (flags & ~previous) == 0) {
					continue;
				}
				if (auto key = FormKey::From(ingredient)) {
					Net::Broadcast(kChannel, std::format("ALCH|{}|{}", key->ToString(), flags));
					SKSE::log::info("Shared ingredient knowledge for {}", FormName(ingredient));
				}
			}
		}

		void QueueAlchemyScan()
		{
			SKSE::GetTaskInterface()->AddTask([]() {
				if (State::inGame && Settings::Get().syncAlchemy) {
					ScanAlchemy(true);
				}
			});
		}

		// ---- incoming ----

		void HandleSnapshot(std::string_view a_payload, const std::string& a_sender)
		{
			std::size_t markers = 0;
			std::size_t effects = 0;
			std::size_t start = a_payload.find('\n');
			while (start != std::string_view::npos) {
				const auto end = a_payload.find('\n', start + 1);
				const auto line = a_payload.substr(start + 1, end == std::string_view::npos ? std::string_view::npos : end - start - 1);
				start = end;

				const auto fields = SplitFields(line);
				if (fields.size() >= 3 && fields[0] == "M" && Settings::Get().syncMapMarkers) {
					if (auto key = FormKey::Parse(fields[1], fields[2]); key && ApplyMarker(*key)) {
						++markers;
					}
				} else if (fields.size() >= 4 && fields[0] == "A" && Settings::Get().syncAlchemy) {
					const auto    key = FormKey::Parse(fields[1], fields[2]);
					std::uint16_t flags{};
					if (key && std::from_chars(fields[3].data(), fields[3].data() + fields[3].size(), flags).ec == std::errc{} &&
						LearnEffects(key->Resolve<RE::IngredientItem>(), flags)) {
						++effects;
					}
				}
			}
			if (markers > 0) {
				Notify(std::format("{} added {} location(s) to your map", DisplayName(a_sender), markers));
			}
			if (effects > 0) {
				Notify(std::format("Learned {} ingredient(s)' effects from {}", effects, DisplayName(a_sender)));
			}
		}

		void OnMessage(Net::Incoming&& a_in)
		{
			SKSE::GetTaskInterface()->AddTask([in = std::move(a_in)]() {
				if (!State::inGame) {
					return;
				}
				const auto& settings = Settings::Get();
				const std::string_view payload = in.payload;
				if (payload == "HELLO") {
					BroadcastSnapshot();
					return;
				}
				if (payload.starts_with("WSNAP")) {
					HandleSnapshot(payload, in.senderName);
					return;
				}
				const auto fields = SplitFields(payload);
				if (fields.size() < 3) {
					return;
				}
				const auto key = FormKey::Parse(fields[1], fields[2]);
				if (!key) {
					return;
				}
				if (fields[0] == "MAP" && settings.syncMapMarkers) {
					if (ApplyMarker(*key)) {
						auto* ref = key->Resolve<RE::TESObjectREFR>();
						Notify(std::format("{} discovered {} (added to your map)", DisplayName(in.senderName), MarkerName(GetMarkerData(ref))));
					}
				} else if (fields[0] == "LOCK" && settings.syncLocks) {
					if (!TryUnlock(*key)) {
						std::scoped_lock lock(g_lock);
						g_pendingUnlocks.insert(key->ToString());
					}
				} else if (fields[0] == "ALCH" && settings.syncAlchemy && fields.size() >= 4) {
					std::uint16_t flags{};
					if (std::from_chars(fields[3].data(), fields[3].data() + fields[3].size(), flags).ec != std::errc{}) {
						return;
					}
					auto* ingredient = key->Resolve<RE::IngredientItem>();
					if (LearnEffects(ingredient, flags)) {
						Notify(std::format("{} discovered an effect of {}", DisplayName(in.senderName), FormName(ingredient)));
					}
				}
			});
		}

		// ---- local events ----

		class EventSink final :
			public RE::BSTEventSink<RE::LocationDiscovery::Event>,
			public RE::BSTEventSink<RE::TESLockChangedEvent>,
			public RE::BSTEventSink<RE::TESCellFullyLoadedEvent>,
			public RE::BSTEventSink<RE::TESEquipEvent>,
			public RE::BSTEventSink<RE::ItemCrafted::Event>,
			public RE::BSTEventSink<RE::MenuOpenCloseEvent>
		{
		public:
			static EventSink* Get()
			{
				static EventSink singleton;
				return &singleton;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::LocationDiscovery::Event* a_event, RE::BSTEventSource<RE::LocationDiscovery::Event>*) override
			{
				if (!a_event || !a_event->mapMarkerData || !State::inGame || !Settings::Get().syncMapMarkers) {
					return RE::BSEventNotifyControl::kContinue;
				}
				// The event only carries the marker data; find the marker reference that owns it.
				for (auto* ref : PlayerMapMarkers()) {
					if (GetMarkerData(ref) != a_event->mapMarkerData) {
						continue;
					}
					{
						std::scoped_lock lock(g_lock);
						if (g_markerEcho.erase(ref->GetFormID()) > 0) {
							break;
						}
					}
					if (auto key = FormKey::From(ref)) {
						if (Net::Broadcast(kChannel, std::format("MAP|{}", key->ToString()))) {
							SKSE::log::info("Shared map marker {}", MarkerName(a_event->mapMarkerData));
						}
					}
					break;
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::TESLockChangedEvent* a_event, RE::BSTEventSource<RE::TESLockChangedEvent>*) override
			{
				if (!a_event || !a_event->lockedObject || !State::inGame || !Settings::Get().syncLocks) {
					return RE::BSEventNotifyControl::kContinue;
				}
				auto* ref = a_event->lockedObject.get();
				// Only share "became unlocked"; the game relocking things on respawn stays local.
				if (ref->IsLocked()) {
					return RE::BSEventNotifyControl::kContinue;
				}
				{
					std::scoped_lock lock(g_lock);
					if (g_lockEcho.erase(ref->GetFormID()) > 0) {
						return RE::BSEventNotifyControl::kContinue;
					}
				}
				if (auto key = FormKey::From(ref)) {
					if (Net::Broadcast(kChannel, std::format("LOCK|{}", key->ToString()))) {
						SKSE::log::info("Shared unlock of {} ({})", key->ToString(), FormName(ref->GetBaseObject()));
					}
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::TESCellFullyLoadedEvent*, RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*) override
			{
				if (State::inGame && Settings::Get().syncLocks) {
					RetryPendingUnlocks();
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::TESEquipEvent* a_event, RE::BSTEventSource<RE::TESEquipEvent>*) override
			{
				// Eating an ingredient reveals its first effect.
				if (a_event && a_event->actor && a_event->actor.get() == RE::PlayerCharacter::GetSingleton() && Settings::Get().syncAlchemy &&
					RE::TESForm::LookupByID<RE::IngredientItem>(a_event->baseObject)) {
					QueueAlchemyScan();
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::ItemCrafted::Event*, RE::BSTEventSource<RE::ItemCrafted::Event>*) override
			{
				if (Settings::Get().syncAlchemy) {
					QueueAlchemyScan();
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
			{
				// Catch anything learned at an alchemy lab (including failed brews) when it closes.
				if (a_event && !a_event->opening && a_event->menuName == RE::CraftingMenu::MENU_NAME && Settings::Get().syncAlchemy) {
					QueueAlchemyScan();
				}
				return RE::BSEventNotifyControl::kContinue;
			}

		private:
			EventSink() = default;
		};
	}

	void Install()
	{
		Net::RegisterChannel(kChannel, &OnMessage);

		auto* sink = EventSink::Get();
		auto* holder = RE::ScriptEventSourceHolder::GetSingleton();
		holder->AddEventSink<RE::TESLockChangedEvent>(sink);
		holder->AddEventSink<RE::TESCellFullyLoadedEvent>(sink);
		holder->AddEventSink<RE::TESEquipEvent>(sink);
		if (auto* source = RE::LocationDiscovery::GetEventSource()) {
			source->AddEventSink(sink);
		}
		if (auto* source = RE::ItemCrafted::GetEventSource()) {
			source->AddEventSink(sink);
		}
		if (auto* ui = RE::UI::GetSingleton()) {
			ui->AddEventSink<RE::MenuOpenCloseEvent>(sink);
		}
		SKSE::log::info("World sync installed (map markers, locks, alchemy)");
	}

	void OnGameReady()
	{
		{
			std::scoped_lock lock(g_lock);
			g_knownEffects.clear();
			g_markerEcho.clear();
			g_lockEcho.clear();
			g_pendingUnlocks.clear();
		}
		ScanAlchemy(false);
	}

	void SendHello()
	{
		const auto& settings = Settings::Get();
		if (settings.catchUpOnJoin && (settings.syncMapMarkers || settings.syncAlchemy)) {
			Net::Broadcast(kChannel, "HELLO");
		}
	}

	void BroadcastSnapshot()
	{
		const auto& settings = Settings::Get();
		if (!State::inGame || !settings.catchUpOnJoin || !(settings.syncMapMarkers || settings.syncAlchemy)) {
			return;
		}
		static std::chrono::steady_clock::time_point last{};
		const auto                                   now = std::chrono::steady_clock::now();
		if (last != std::chrono::steady_clock::time_point{} && now - last < std::chrono::seconds(5)) {
			return;
		}
		last = now;

		std::string message = "WSNAP";
		std::size_t count = 0;
		const auto  append = [&](std::string a_line) {
            if (message.size() + a_line.size() > 20 * 1024) {
                Net::Broadcast(kChannel, message);
                message = "WSNAP";
                count = 0;
            }
            message += a_line;
            ++count;
		};

		if (settings.syncMapMarkers) {
			for (auto* ref : PlayerMapMarkers()) {
				if (IsDiscovered(GetMarkerData(ref))) {
					if (auto key = FormKey::From(ref)) {
						append(std::format("\nM|{}", key->ToString()));
					}
				}
			}
		}
		if (settings.syncAlchemy) {
			if (auto* handler = RE::TESDataHandler::GetSingleton()) {
				for (auto* ingredient : handler->GetFormArray<RE::IngredientItem>()) {
					const auto flags = ingredient ? ingredient->gamedata.knownEffectFlags : 0;
					if (flags == 0) {
						continue;
					}
					if (auto key = FormKey::From(ingredient)) {
						append(std::format("\nA|{}|{}", key->ToString(), flags));
					}
				}
			}
		}
		if (count > 0) {
			Net::Broadcast(kChannel, message);
		}
		SKSE::log::info("Sent world snapshot");
	}
}
