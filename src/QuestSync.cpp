#include "QuestSync.h"
#include <RE/B/BGSBaseAlias.h>
#include "Beta.h"
#include "BetaRules.h"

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

		bool Listed(const RE::TESQuest* q)
		{
			auto key = FormKey::From(q);
			const auto& list = Settings::Get().questAllowlist;
			const auto* edid = q->GetFormEditorID();
			return (key && list.contains(Lower(key->ToString()))) || (edid && list.contains(Lower(edid)));
		}

		bool Busy(RE::TESQuest* q)
		{
			if (q->IsStarting() || q->IsStopping()) return true;
			for (auto* scene : q->scenes) if (scene && scene->isPlaying) return true;
			return false;
		}

		bool Visited(RE::TESQuest* q, std::uint16_t stage)
		{
			// Same AE IsStageDone entry used by STR 1.8.4 TESQuest.cpp.
			// The field named executedStages is NOT a list of visited stages.
			if (stage && q->GetCurrentStageID() == stage) return true;
			using Fn = bool (*)(RE::TESQuest*, std::uint16_t);
			static REL::Relocation<Fn> done{ REL::ID(25011) };
			return done(q, stage);
		}

		using Clock = std::chrono::steady_clock;
		struct Deferred {
			RE::FormID quest;
			std::uint16_t stage;
			Clock::time_point expires;
			std::uint32_t instance;
		};
		std::vector<Deferred> waiting;
		Clock::time_point nextPoll{}, nextReport{}, lastSnapshot{};
		bool retrySnapshot{};

		bool IsShareable(const RE::TESQuest* a_quest)
		{
			if (!a_quest) {
				return false;
			}
			using Type = RE::QUEST_DATA::Type;
			const auto type = a_quest->GetType();
			// Type "None" covers hidden system, dialogue and radiant controller quests.
			if (Settings::Get().nativeFirst && !Listed(a_quest)) {
				auto k = FormKey::From(a_quest);
				if (!k) return false;
				const auto file = Lower(k->file);
				if (file == "skyrim.esm" || file == "update.esm" || file == "dawnguard.esm" ||
					file == "hearthfires.esm" || file == "dragonborn.esm") return false;
			}
			if (type == Type::kNone && !Listed(a_quest)) {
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
			if (Visited(a_quest, a_stage)) {
				return false;
			}
			if (a_stage < current && !Listed(a_quest) && !Settings::Get().allowLowerStages) {
				return false;
			}

			if (Busy(a_quest)) return false;
			if (!a_quest->IsEnabled()) {
				if (!Settings::Get().syncQuestStarts || a_quest->eventID != RE::QuestEvent::kNone) return false;
				{
					std::scoped_lock lock(g_echoLock);
					g_appliedStarts.insert(a_quest->GetFormID());
				}
				if (!a_quest->Start()) {
					// Wait for an eligible local start.
					ConsumeStartEcho(a_quest->GetFormID());
					return false;
				}
			}

			if (Busy(a_quest) || Visited(a_quest, a_stage)) return false;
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

		void Queue(RE::TESQuest* q, std::uint16_t stage)
		{
			if (q->IsCompleted() || Visited(q, stage) || waiting.size() >= 256) return;
			for (const auto& d : waiting) if (d.quest == q->GetFormID() && d.stage == stage) return;
			waiting.push_back({ q->GetFormID(), stage, Clock::now()+60s, q->IsEnabled() ? static_cast<std::uint32_t>(q->currentInstanceID) : 0u });
		}

		void HandleStage(const std::vector<std::string_view>& a_fields, const std::string& a_sender)
		{
			if (!Settings::Get().syncQuests || a_fields.size() < 4) {
				return;
			}
			const auto key = FormKey::Parse(a_fields[1], a_fields[2]);
			std::uint16_t stage{};
			if (!key || !BetaRules::Read(a_fields[3], stage)) {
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
			Queue(quest, stage);
		}

		void HandleStart(const std::vector<std::string_view>& a_fields, const std::string& a_sender)
		{
			if (!Settings::Get().syncQuests || !Settings::Get().syncQuestStarts || a_fields.size() < 3) {
				return;
			}
			const auto key = FormKey::Parse(a_fields[1], a_fields[2]);
			auto*      quest = key ? key->Resolve<RE::TESQuest>() : nullptr;
			if (!quest || !IsShareable(quest) || quest->IsEnabled() || quest->IsCompleted() || Busy(quest) || quest->eventID != RE::QuestEvent::kNone) {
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
			if (!Settings::Get().syncQuests || !Settings::Get().catchUpOnJoin) {
				return;
			}
			std::size_t before = waiting.size();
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
				if (!key || !BetaRules::Read(fields[2], stage)) {
					continue;
				}
				auto* quest = key->Resolve<RE::TESQuest>();
				// Only explicitly listed quests can catch up out of order.
				if (quest && IsShareable(quest) && !Visited(quest,stage)) {
					// Legacy snapshots only describe one stage. Require an explicit
					// opt-in before jumping an unstarted quest to its latest stage.
					if (Listed(quest) || (quest->IsEnabled() && quest->GetCurrentStageID() > 0 && stage > quest->GetCurrentStageID()))
						Queue(quest,stage);
				}
			}
			if (waiting.size() > before) {
				SKSE::log::info("Queued {} quest updates from {}",waiting.size()-before,DisplayName(a_sender));
			}
		}

		template<class... Args>
		void ObjectiveCall(RE::TESQuest* q, const char* method, Args... args)
		{
			auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
			auto* policy = vm ? vm->GetObjectHandlePolicy1() : nullptr;
			if (!policy) return;
			auto h = policy->GetHandleForObject(RE::TESQuest::FORMTYPE, q);
			if (h == policy->EmptyHandle()) return;
			RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> cb;
			vm->DispatchMethodCall(h, RE::BSFixedString("Quest"), RE::BSFixedString(method), RE::MakeFunctionArguments(std::move(args)...), cb);
		}

		void Objective(const std::vector<std::string_view>& f)
		{
			if (f.size()!=7 || !Settings::Get().syncQuests || !Settings::Get().objectives) return;
			auto k = FormKey::Parse(f[1],f[2]);
			auto* q = k ? k->Resolve<RE::TESQuest>() : nullptr;
			std::uint32_t instance{}, stage{}, index{}, value{};
			if (!q || !IsShareable(q) || !Listed(q) || !q->IsEnabled() || q->IsCompleted() || Busy(q) ||
				!BetaRules::Read(f[3],instance) || instance != q->currentInstanceID ||
				!BetaRules::Read(f[4],stage) || stage != q->GetCurrentStageID() ||
				!BetaRules::Read(f[5],index) || !BetaRules::Read(f[6],value)) return;
			for (auto* o : q->objectives) {
				if (!o || o->index != index || !BetaRules::AdvanceObjective(static_cast<unsigned>(o->state.get()),value)) continue;
				if (value==1) ObjectiveCall(q,"SetObjectiveDisplayed",static_cast<int>(index),true,false);
				else ObjectiveCall(q,value==3?"SetObjectiveCompleted":"SetObjectiveFailed",static_cast<int>(index),true);
				break;
			}
		}

		// Compare static reference aliases only. Dynamic IDs and player aliases
		// cannot identify a common target on two separate saves.
		std::string AliasKey(RE::TESQuest* q, std::uint32_t slot)
		{
			auto ref=q->GetAliasedRef(slot).get();
			if (!ref || ref.get()==RE::PlayerCharacter::GetSingleton()) return {};
			auto key=FormKey::From(ref.get());
			return key ? key->ToString() : "";
		}

		void CompareAliases(const std::vector<std::string_view>& fields, const std::string& peer)
		{
			if (!Settings::Get().diagnostics || !Settings::Get().syncQuests || fields.size()<5 ||
				fields.size()>41 || (fields.size()-5)%3!=0) return;
			auto key=FormKey::Parse(fields[1],fields[2]);
			auto* q=key ? key->Resolve<RE::TESQuest>() : nullptr;
			if (!q || !Listed(q) || !IsShareable(q)) return;
			unsigned stage{},instance{};
			if (!BetaRules::Read(fields[3],stage) || !BetaRules::Read(fields[4],instance)) return;
			if (!q->IsEnabled() || stage!=q->GetCurrentStageID() || instance!=q->currentInstanceID || Busy(q)) {
				SKSE::log::info("Quest {} peer {} stage {} instance {} local stage {} instance {} active {} busy {}",
					key->ToString(),peer,stage,instance,q->GetCurrentStageID(),q->currentInstanceID,q->IsEnabled(),Busy(q));
				return;
			}
			for (std::size_t i=5; i<fields.size(); i+=3) {
				unsigned slot{};
				if (!BetaRules::Read(fields[i],slot)) continue;
				auto here=AliasKey(q,slot);
				auto there=std::format("{}|{}",fields[i+1],fields[i+2]);
				if (here!=there) SKSE::log::info("Quest {} alias {} mismatch with {}: {} vs {}",
					key->ToString(),slot,peer,here.empty()?"unresolved or local":here,there);
			}
		}

		void OnMessage(Net::Incoming&& a_in)
		{
			// Runs on the STRPM thread: hop to the game thread before touching forms.
			SKSE::GetTaskInterface()->AddTask([in = std::move(a_in), generation = Beta::epoch.load()]() {
				if (!State::inGame || generation != Beta::epoch || !Net::IsConnected()) {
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
				if (fields[0] == "CHECK") { CompareAliases(fields,in.senderName); return; }
				if (fields[0] == "OBJ") { Objective(fields); } else if (fields[0] == "STAGE") {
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
				if (!State::inGame || !a_event || !Settings::Get().syncQuests) {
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
				if (!State::inGame || !a_event || !a_event->started || !Settings::Get().syncQuests || !Settings::Get().syncQuestStarts) {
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

	void Reset()
	{
		std::scoped_lock lock(g_echoLock);
		g_appliedStages.clear();
		g_appliedStarts.clear();
		waiting.clear();
		lastSnapshot = nextPoll = nextReport = {};
		retrySnapshot = false;
	}

	void Tick()
	{
		auto now = Clock::now();
		if (now < nextPoll) return;
		nextPoll=now+750ms;
		if (!Settings::Get().syncQuests) { waiting.clear(); return; }
		if (retrySnapshot && now-lastSnapshot>10s) BroadcastSnapshot();
		std::set<RE::FormID> processed;
		std::erase_if(waiting,[&](const Deferred& d) {
			auto* q = RE::TESForm::LookupByID<RE::TESQuest>(d.quest);
			if (!q || !IsShareable(q) || q->IsCompleted() || Visited(q,d.stage)) return true;
			if (now >= d.expires || (d.instance && d.instance != q->currentInstanceID)) {
				SKSE::log::warn("Expired or changed quest instance {:08X} stage {}",d.quest,d.stage);
				return true;
			}
			if (!processed.insert(d.quest).second || Busy(q)) return false;
			if (d.stage < q->GetCurrentStageID() && !Listed(q) && !Settings::Get().allowLowerStages) return true;
			if (!ApplyStage(q,d.stage)) return false;
			Notify(std::format("Quest progressed: {}",FormName(q)));
			return true;
		});
		if (now < nextReport || (!Settings::Get().objectives && !Settings::Get().diagnostics) || Settings::Get().questAllowlist.empty()) return;
		nextReport=now+12s;
		auto* data=RE::TESDataHandler::GetSingleton();
		if (!data) return;
		for (auto* q : data->GetFormArray<RE::TESQuest>()) {
			if (!q || !q->IsEnabled() || !Listed(q) || !IsShareable(q) || Busy(q) || q->IsCompleted()) continue;
			auto key=FormKey::From(q);
			if (!key) continue;
			if (Settings::Get().diagnostics) {
				auto report=std::format("CHECK|{}|{}|{}",key->ToString(),q->GetCurrentStageID(),q->currentInstanceID);
				unsigned count=0;
				for (auto* alias : q->aliases) {
					if (!alias) continue;
					auto target=AliasKey(q,alias->aliasID);
					if (target.empty()) continue;
					report+=std::format("|{}|{}",alias->aliasID,target);
					if (++count>=12) break;
				}
				Net::Broadcast(kChannel,report);
			}
			if (!Settings::Get().objectives) continue;
			for (auto* o : q->objectives) {
				if (!o) continue;
				auto value=static_cast<unsigned>(o->state.get());
				if (value==1 || value==3 || value==5)
					Net::Broadcast(kChannel,std::format("OBJ|{}|{}|{}|{}|{}",key->ToString(),q->currentInstanceID,q->GetCurrentStageID(),o->index,value));
			}
		}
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
		auto& last = lastSnapshot;
		const auto                                   now = std::chrono::steady_clock::now();
		if (last != std::chrono::steady_clock::time_point{} && now - last < std::chrono::seconds(5)) {
			return;
		}
		if (!Net::IsConnected()) return;
		last = now;
		retrySnapshot = false;
		auto* handler = RE::TESDataHandler::GetSingleton();
		if (!handler) {
			return;
		}

		std::string message = "SNAP";
		std::size_t count = 0;
		const auto  flush = [&]() {
            if (count > 0) {
                if (!Net::Broadcast(kChannel, message)) retrySnapshot = true;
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
			if (stage == 0 && key && quest->IsEnabled() && Settings::Get().syncQuestStarts && Listed(quest))
				Net::Broadcast(kChannel, std::format("START|{}",key->ToString()));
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
