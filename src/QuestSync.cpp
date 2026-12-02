#include "QuestSync.h"

#include "FormKey.h"
#include "Net.h"
#include "Notify.h"
#include "Settings.h"
#include "State.h"

// Wire format on channel "togethersync.quest.v1" (UTF-8 text, '|' separated):
//   STAGE|<plugin>|<localFormIdHex>|<stage>
//   START|<plugin>|<localFormIdHex>
//   SNAP\n<plugin>|<localFormIdHex>|<stage>\n...      (catch-up for a joining player)
//   HELLO                                             (sender just loaded in; please send SNAP)

namespace TS::QuestSync
{
	namespace
	{
		constexpr char kChannel[] = "togethersync.quest.v1";

		// Stages/starts we applied because of a remote message. The game raises the
		// normal stage/start events for them, and those must not be sent back out.
		std::mutex                                    g_echoLock;
		std::set<std::pair<RE::FormID, std::uint16_t>> g_appliedStages;
		std::set<RE::FormID>                          g_appliedStarts;

		bool ConsumeEcho(RE::FormID a_quest, std::uint16_t a_stage)
		{
			std::scoped_lock lock(g_echoLock);
			return g_appliedStages.erase({ a_quest, a_stage }) > 0;
		}

		bool ConsumeStartEcho(RE::FormID a_quest)
		{
			std::scoped_lock lock(g_echoLock);
			return g_appliedStarts.erase(a_quest) > 0;
		}

		bool IsShareable(const RE::TESQuest* a_quest)
		{
			if (!a_quest) {
				return false;
			}
			using Type = RE::QUEST_DATA::Type;
			const auto type = a_quest->GetType();
			// Type "None" covers hidden system, dialogue and radiant controller quests.
			if (type == Type::kNone) {
				return false;
			}
			if (type == Type::kMiscellaneous && !Settings::Get().includeMiscQuests) {
				return false;
			}
			const auto& block = Settings::Get().questBlocklist;
			if (!block.empty()) {
				if (const char* edid = a_quest->GetFormEditorID(); edid && block.contains(Lower(edid))) {
					return false;
				}
				if (auto key = FormKey::From(a_quest); key && block.contains(Lower(key->ToString()))) {
					return false;
				}
			}
			return true;
		}

		// Returns true if the stage was set. Game thread only.
		bool ApplyStage(RE::TESQuest* a_quest, std::uint16_t a_stage)
		{
			if (a_quest->IsCompleted()) {
				return false;
			}
			const auto current = a_quest->GetCurrentStageID();
			if (a_stage == current) {
				return false;
			}
			if (a_stage < current && !Settings::Get().allowLowerStages) {
				return false;
			}

			if (!a_quest->IsEnabled()) {
				{
					std::scoped_lock lock(g_echoLock);
					g_appliedStarts.insert(a_quest->GetFormID());
				}
				if (!a_quest->Start()) {
					// Story-manager quests refuse Start(); SetStage below may still start them.
					ConsumeStartEcho(a_quest->GetFormID());
				}
			}

			{
				std::scoped_lock lock(g_echoLock);
				g_appliedStages.insert({ a_quest->GetFormID(), a_stage });
			}
			if (!a_quest->SetStage(a_stage)) {
				ConsumeEcho(a_quest->GetFormID(), a_stage);
				SKSE::log::warn("SetStage({}) failed for {}", a_stage, FormName(a_quest));
				return false;
			}
			SKSE::log::info("Applied stage {} on {} (was {})", a_stage, FormName(a_quest), current);
			return true;
		}

		void HandleStage(const std::vector<std::string_view>& a_fields, const std::string& a_sender)
		{
			if (!Settings::Get().syncQuests || a_fields.size() < 4) {
				return;
			}
			const auto key = FormKey::Parse(a_fields[1], a_fields[2]);
			std::uint16_t stage{};
			if (!key || std::from_chars(a_fields[3].data(), a_fields[3].data() + a_fields[3].size(), stage).ec != std::errc{}) {
				return;
			}
			auto* quest = key->Resolve<RE::TESQuest>();
			if (!quest) {
				SKSE::log::warn("Unknown quest {} - are all players running the same mods?", key->ToString());
				return;
			}
			if (!IsShareable(quest)) {
				return;
			}
			if (ApplyStage(quest, stage)) {
				Notify(std::format("{} progressed: {}", DisplayName(a_sender), FormName(quest)));
			}
		}

		void HandleStart(const std::vector<std::string_view>& a_fields, const std::string& a_sender)
		{
			if (!Settings::Get().syncQuests || !Settings::Get().syncQuestStarts || a_fields.size() < 3) {
				return;
			}
			const auto key = FormKey::Parse(a_fields[1], a_fields[2]);
			auto*      quest = key ? key->Resolve<RE::TESQuest>() : nullptr;
			if (!quest || !IsShareable(quest) || quest->IsEnabled() || quest->IsCompleted()) {
				return;
			}
			{
				std::scoped_lock lock(g_echoLock);
				g_appliedStarts.insert(quest->GetFormID());
			}
			if (quest->Start()) {
				Notify(std::format("{} started: {}", DisplayName(a_sender), FormName(quest)));
			} else {
				ConsumeStartEcho(quest->GetFormID());
			}
		}

		void HandleSnapshot(std::string_view a_payload, const std::string& a_sender)
		{
			if (!Settings::Get().syncQuests) {
				return;
			}
			std::size_t applied = 0;
			std::size_t start = a_payload.find('\n');
			while (start != std::string_view::npos) {
				const auto end = a_payload.find('\n', start + 1);
				const auto line = a_payload.substr(start + 1, end == std::string_view::npos ? std::string_view::npos : end - start - 1);
				start = end;

				const auto fields = SplitFields(line);
				if (fields.size() < 3) {
					continue;
				}
				const auto    key = FormKey::Parse(fields[0], fields[1]);
				std::uint16_t stage{};
				if (!key || std::from_chars(fields[2].data(), fields[2].data() + fields[2].size(), stage).ec != std::errc{}) {
					continue;
				}
				auto* quest = key->Resolve<RE::TESQuest>();
				// Catch-up only ever moves quests forward, regardless of bAllowLowerStages.
				if (quest && IsShareable(quest) && stage > quest->GetCurrentStageID() && ApplyStage(quest, stage)) {
					++applied;
				}
			}
			if (applied > 0) {
				Notify(std::format("Caught up on {} quest(s) from {}", applied, DisplayName(a_sender)));
			}
		}

		void OnMessage(Net::Incoming&& a_in)
		{
			// Runs on the STRPM thread: hop to the game thread before touching forms.
			SKSE::GetTaskInterface()->AddTask([in = std::move(a_in)]() {
				if (!State::inGame) {
					return;
				}
				const std::string_view payload = in.payload;
				if (payload == "HELLO") {
					// Someone just loaded in: tell them where we are.
					BroadcastSnapshot();
					return;
				}
				if (payload.starts_with("SNAP")) {
					HandleSnapshot(payload, in.senderName);
					return;
				}
				const auto fields = SplitFields(payload);
				if (fields.empty()) {
					return;
				}
				if (fields[0] == "STAGE") {
					HandleStage(fields, in.senderName);
				} else if (fields[0] == "START") {
					HandleStart(fields, in.senderName);
				}
			});
		}

		class EventSink final :
			public RE::BSTEventSink<RE::TESQuestStageEvent>,
			public RE::BSTEventSink<RE::TESQuestStartStopEvent>
		{
		public:
			static EventSink* Get()
			{
				static EventSink singleton;
				return &singleton;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::TESQuestStageEvent* a_event, RE::BSTEventSource<RE::TESQuestStageEvent>*) override
			{
				if (!a_event || !Settings::Get().syncQuests) {
					return RE::BSEventNotifyControl::kContinue;
				}
				if (ConsumeEcho(a_event->formID, a_event->stage)) {
					return RE::BSEventNotifyControl::kContinue;
				}
				auto* quest = RE::TESForm::LookupByID<RE::TESQuest>(a_event->formID);
				if (!IsShareable(quest)) {
					return RE::BSEventNotifyControl::kContinue;
				}
				if (auto key = FormKey::From(quest)) {
					const auto msg = std::format("STAGE|{}|{}", key->ToString(), a_event->stage);
					if (Net::Broadcast(kChannel, msg)) {
						SKSE::log::info("Shared stage {} of {}", a_event->stage, FormName(quest));
					}
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::TESQuestStartStopEvent* a_event, RE::BSTEventSource<RE::TESQuestStartStopEvent>*) override
			{
				if (!a_event || !a_event->started || !Settings::Get().syncQuests || !Settings::Get().syncQuestStarts) {
					return RE::BSEventNotifyControl::kContinue;
				}
				if (ConsumeStartEcho(a_event->formID)) {
					return RE::BSEventNotifyControl::kContinue;
				}
				auto* quest = RE::TESForm::LookupByID<RE::TESQuest>(a_event->formID);
				if (!IsShareable(quest)) {
					return RE::BSEventNotifyControl::kContinue;
				}
				if (auto key = FormKey::From(quest)) {
					Net::Broadcast(kChannel, std::format("START|{}", key->ToString()));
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

		auto* holder = RE::ScriptEventSourceHolder::GetSingleton();
		holder->AddEventSink<RE::TESQuestStageEvent>(EventSink::Get());
		holder->AddEventSink<RE::TESQuestStartStopEvent>(EventSink::Get());
		SKSE::log::info("Quest sync installed");
	}

	void SendHello()
	{
		if (Settings::Get().syncQuests && Settings::Get().catchUpOnJoin) {
			Net::Broadcast(kChannel, "HELLO");
		}
	}

	void BroadcastSnapshot()
	{
		if (!State::inGame || !Settings::Get().syncQuests || !Settings::Get().catchUpOnJoin) {
			return;
		}
		// Join events and HELLOs can arrive in bursts; one snapshot every few seconds is plenty.
		static std::chrono::steady_clock::time_point last{};
		const auto                                   now = std::chrono::steady_clock::now();
		if (last != std::chrono::steady_clock::time_point{} && now - last < std::chrono::seconds(5)) {
			return;
		}
		last = now;
		auto* handler = RE::TESDataHandler::GetSingleton();
		if (!handler) {
			return;
		}

		std::string message = "SNAP";
		std::size_t count = 0;
		const auto  flush = [&]() {
            if (count > 0) {
                Net::Broadcast(kChannel, message);
            }
            message = "SNAP";
            count = 0;
		};

		for (auto* quest : handler->GetFormArray<RE::TESQuest>()) {
			if (!quest || !IsShareable(quest) || !(quest->IsEnabled() || quest->IsCompleted())) {
				continue;
			}
			const auto stage = quest->GetCurrentStageID();
			const auto key = FormKey::From(quest);
			if (stage == 0 || !key) {
				continue;
			}
			auto line = std::format("\n{}|{}", key->ToString(), stage);
			if (message.size() + line.size() > 20 * 1024) {
				flush();
			}
			message += line;
			++count;
		}
		flush();
		SKSE::log::info("Sent quest catch-up snapshot");
	}
}
