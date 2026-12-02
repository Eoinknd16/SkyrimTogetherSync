#include "KeySync.h"

#include "FormKey.h"
#include "Net.h"
#include "Notify.h"
#include "Settings.h"
#include "State.h"

// Wire format on channel "togethersync.key.v1":
//   KEY|<plugin>|<localFormIdHex>
//   KEYS\n<plugin>|<localFormIdHex>\n...    (catch-up snapshot)
//   HELLO                                  (sender just loaded in; please send KEYS)

namespace TS::KeySync
{
	namespace
	{
		constexpr char       kChannel[] = "togethersync.key.v1";
		constexpr RE::FormID kPlayerID = 0x14;

		// Keys we added because of a remote message; their container event must not echo.
		std::mutex           g_echoLock;
		std::set<RE::FormID> g_appliedKeys;

		bool IsShareable(const RE::TESKey* a_key)
		{
			if (!a_key) {
				return false;
			}
			const auto& block = Settings::Get().keyBlocklist;
			if (!block.empty()) {
				if (const char* edid = a_key->GetFormEditorID(); edid && *edid && block.contains(Lower(edid))) {
					return false;
				}
				if (auto key = FormKey::From(a_key); key && block.contains(Lower(key->ToString()))) {
					return false;
				}
			}
			return true;
		}

		bool PlayerHas(RE::PlayerCharacter* a_player, RE::TESKey* a_key)
		{
			const auto counts = a_player->GetInventoryCounts([a_key](RE::TESBoundObject& a_obj) { return &a_obj == a_key; });
			const auto it = counts.find(a_key);
			return it != counts.end() && it->second > 0;
		}

		// Returns true if a copy was added. Game thread only.
		bool GiveKey(RE::TESKey* a_key)
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (!player || !IsShareable(a_key) || PlayerHas(player, a_key)) {
				return false;
			}
			{
				std::scoped_lock lock(g_echoLock);
				g_appliedKeys.insert(a_key->GetFormID());
			}
			player->AddObjectToContainer(a_key, nullptr, 1, nullptr);
			return true;
		}

		void HandleKey(const std::vector<std::string_view>& a_fields, const std::string& a_sender)
		{
			if (a_fields.size() < 3) {
				return;
			}
			const auto key = FormKey::Parse(a_fields[1], a_fields[2]);
			auto*      form = key ? key->Resolve<RE::TESKey>() : nullptr;
			if (!form) {
				if (key) {
					SKSE::log::warn("Unknown key {} - are all players running the same mods?", key->ToString());
				}
				return;
			}
			if (GiveKey(form)) {
				Notify(std::format("{} shared a key: {}", DisplayName(a_sender), FormName(form)));
			}
		}

		void HandleSnapshot(std::string_view a_payload, const std::string& a_sender)
		{
			std::size_t added = 0;
			std::size_t start = a_payload.find('\n');
			while (start != std::string_view::npos) {
				const auto end = a_payload.find('\n', start + 1);
				const auto line = a_payload.substr(start + 1, end == std::string_view::npos ? std::string_view::npos : end - start - 1);
				start = end;

				const auto fields = SplitFields(line);
				if (fields.size() < 2) {
					continue;
				}
				const auto key = FormKey::Parse(fields[0], fields[1]);
				if (auto* form = key ? key->Resolve<RE::TESKey>() : nullptr; form && GiveKey(form)) {
					++added;
				}
			}
			if (added > 0) {
				Notify(std::format("Received {} key(s) from {}", added, DisplayName(a_sender)));
			}
		}

		void OnMessage(Net::Incoming&& a_in)
		{
			SKSE::GetTaskInterface()->AddTask([in = std::move(a_in)]() {
				if (!State::inGame || !Settings::Get().syncKeys) {
					return;
				}
				const std::string_view payload = in.payload;
				if (payload == "HELLO") {
					BroadcastSnapshot();
				} else if (payload.starts_with("KEYS")) {
					HandleSnapshot(payload, in.senderName);
				} else if (payload.starts_with("KEY|")) {
					HandleKey(SplitFields(payload), in.senderName);
				}
			});
		}

		class EventSink final : public RE::BSTEventSink<RE::TESContainerChangedEvent>
		{
		public:
			static EventSink* Get()
			{
				static EventSink singleton;
				return &singleton;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::TESContainerChangedEvent* a_event, RE::BSTEventSource<RE::TESContainerChangedEvent>*) override
			{
				// Only items arriving in the local player's own inventory. Remote players'
				// stand-in actors have other FormIDs, so their pickups are ignored here.
				if (!a_event || a_event->newContainer != kPlayerID || a_event->itemCount <= 0 ||
					!State::inGame || !Settings::Get().syncKeys) {
					return RE::BSEventNotifyControl::kContinue;
				}
				auto* key = RE::TESForm::LookupByID<RE::TESKey>(a_event->baseObj);
				if (!key) {
					return RE::BSEventNotifyControl::kContinue;
				}
				{
					std::scoped_lock lock(g_echoLock);
					if (g_appliedKeys.erase(key->GetFormID()) > 0) {
						return RE::BSEventNotifyControl::kContinue;
					}
				}
				if (!IsShareable(key)) {
					return RE::BSEventNotifyControl::kContinue;
				}
				if (auto formKey = FormKey::From(key)) {
					if (Net::Broadcast(kChannel, std::format("KEY|{}", formKey->ToString()))) {
						SKSE::log::info("Shared key {}", FormName(key));
					}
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
		RE::ScriptEventSourceHolder::GetSingleton()->AddEventSink<RE::TESContainerChangedEvent>(EventSink::Get());
		SKSE::log::info("Key sync installed");
	}

	void SendHello()
	{
		if (Settings::Get().syncKeys && Settings::Get().catchUpOnJoin) {
			Net::Broadcast(kChannel, "HELLO");
		}
	}

	void BroadcastSnapshot()
	{
		if (!State::inGame || !Settings::Get().syncKeys || !Settings::Get().catchUpOnJoin) {
			return;
		}
		static std::chrono::steady_clock::time_point last{};
		const auto                                   now = std::chrono::steady_clock::now();
		if (last != std::chrono::steady_clock::time_point{} && now - last < std::chrono::seconds(5)) {
			return;
		}
		last = now;

		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!player) {
			return;
		}
		const auto counts = player->GetInventoryCounts([](RE::TESBoundObject& a_obj) { return a_obj.Is(RE::FormType::KeyMaster); });

		std::string message = "KEYS";
		std::size_t count = 0;
		for (const auto& [object, amount] : counts) {
			auto* key = object ? object->As<RE::TESKey>() : nullptr;
			if (amount <= 0 || !IsShareable(key)) {
				continue;
			}
			if (auto formKey = FormKey::From(key)) {
				message += "\n" + formKey->ToString();
				++count;
			}
			if (message.size() > 20 * 1024) {
				Net::Broadcast(kChannel, message);
				message = "KEYS";
				count = 0;
			}
		}
		if (count > 0) {
			Net::Broadcast(kChannel, message);
		}
		SKSE::log::info("Sent key snapshot");
	}
}
