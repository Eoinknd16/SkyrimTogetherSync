#include "Beta.h"
#include "Notify.h"
#include "Papyrus.h"
#include <RE/B/BGSMovableStatic.h>
#include <RE/S/SubtitleManager.h>
#include "BetaRules.h"
#include "FormKey.h"
#include "ItemSync.h"
#include "Net.h"
#include "QuestSync.h"
#include "Settings.h"
#include "State.h"

namespace TS::Beta
{
	namespace
	{
		using Clock = std::chrono::steady_clock;
		constexpr char channel[] = "togethersync.beta.v1";
		std::uint64_t connection{}, serial{};
		Clock::time_point nextScan{}, nextHello{}, nextPulse{};
		std::map<std::uint64_t, Clock::time_point> peers;
		std::uint64_t source{};
		bool IsSource() { return source && source == connection; }
		std::map<std::uint64_t, std::uint64_t> seen;
		std::map<RE::FormID, Clock::time_point> corrected;
		struct Watch {
			RE::NiPoint3 position{};
			RE::FormID target{};
			Clock::time_point since{};
		};
		std::map<RE::FormID, Watch> watch;
		bool replaying{};
		std::size_t cursor{};
		Clock::time_point nextLine{};
		std::set<std::string> captions;

		std::string Key(RE::TESForm* form)
		{
			auto key = FormKey::From(form);
			return key ? key->ToString() : "";
		}

		bool Nearby(RE::TESObjectREFR* ref, float radius)
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (!player || !ref || ref == player || ref->IsDeleted() || ref->IsDisabled() ||
				!ref->Is3DLoaded() || !ref->GetParentCell()) return false;
			if (ref->GetParentCell() != player->GetParentCell() &&
				(!ref->GetWorldspace() || ref->GetWorldspace() != player->GetWorldspace())) return false;
			return ref->GetPosition().GetDistance(player->GetPosition()) < radius;
		}

		bool Allowed(RE::TESObjectREFR* ref)
		{
			return Nearby(ref, 900) && ref->GetBaseObject() && ref->GetBaseObject()->Is(RE::FormType::Activator)
				&& !ref->IsActivationBlocked() && Settings::Get().activators.contains(Lower(Key(ref)));
		}

		class Activation final : public RE::BSTEventSink<RE::TESActivateEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::TESActivateEvent* e, RE::BSTEventSource<RE::TESActivateEvent>*) override
			{
				if (State::inGame && !replaying && Settings::Get().interactions && e &&
					e->actionRef.get() == RE::PlayerCharacter::GetSingleton() && Allowed(e->objectActivated.get()))
					Net::Broadcast(channel, std::format("USE|{}|{}", ++serial, Key(e->objectActivated.get())));
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		std::set<RE::FormID> damageRequested;
		Clock::time_point nextBreakables{};

		// Never accept a damage amount from the network. Only apply the local
		// maximum health of an explicitly selected non-explosive object.
		unsigned BreakableHealth(RE::TESObjectREFR* ref)
		{
			if (!Nearby(ref, 1800) || ref->HasQuestObject() || !ref->GetBaseObject() ||
				!Settings::Get().breakables.contains(Lower(Key(ref)))) return 0;
			RE::BGSDestructibleObjectForm* form = ref->GetBaseObject()->As<RE::TESObjectACTI>();
			if (!form) form = ref->GetBaseObject()->As<RE::BGSMovableStatic>();
			auto* data = form ? form->data : nullptr;
			if (!data || !data->stages || data->numStages <= 0 || data->numStages > 16 || data->health > 10000) return 0;
			for (int i=0; i<data->numStages; ++i)
				if (!data->stages[i] || data->stages[i]->explosion) return 0;
			return data->health;
		}

		void ShareBroken()
		{
			unsigned checked=0;
			for (const auto& entry : Settings::Get().breakables) {
				if (++checked > 32) break;
				auto parts=SplitFields(entry);
				if (parts.size()!=2) continue;
				auto key=FormKey::Parse(parts[0],parts[1]);
				auto* ref=key ? key->Resolve<RE::TESObjectREFR>() : nullptr;
				if (ref && ref->IsDestroyed() && BreakableHealth(ref))
					Net::Broadcast(channel, std::format("BROKEN|{}|{}", ++serial, Key(ref)));
			}
		}

		std::string_view FurnitureState(RE::Actor* actor)
		{
			if (actor->IsOnMount()) return "-";
			switch (actor->GetSitSleepState()) {
			case RE::SIT_SLEEP_STATE::kIsSitting: return "S";
			case RE::SIT_SLEEP_STATE::kIsSleeping: return "B";
			case RE::SIT_SLEEP_STATE::kNormal: return "W";
			default: return "-";
			}
		}

		bool ValidLine(std::string_view line)
		{
			if (line.empty() || line.size() > 350) return false;
			for (unsigned char c : line) if (c < 32 || c == '|' || c == '<' || c == '>' || c == '%') return false;
			return true;
		}

		void ShareLines()
		{
			auto* mgr = RE::SubtitleManager::GetSingleton();
			if (!mgr) return;
			std::vector<std::pair<RE::ObjectRefHandle,std::string>> lines;
			{
				RE::BSSpinLockGuard guard(mgr->lock);
				for (const auto& sub : mgr->subtitles) {
					const auto* text = sub.subtitle.c_str();
					if (text && ValidLine(text)) lines.emplace_back(sub.speaker, text);
					if (lines.size() >= 8) break;
				}
			}
			std::set<std::string> current;
			for (auto& [handle, line] : lines) {
				auto speaker = handle.get();
				if (!Nearby(speaker.get(), 1800) || !speaker->As<RE::Actor>()) continue;
				auto key = Key(speaker.get());
				if (key.empty()) continue;
				auto body = key + "|" + line;
				if (current.insert(body).second && !captions.contains(body))
					Net::Broadcast(channel, std::format("LINE|{}|{}", ++serial, body));
			}
			captions.swap(current);
		}

		void Receive(Net::Incoming&& msg)
		{
			if (!State::inGame || !msg.sender || msg.payload.size() > 1024) return;
			SKSE::GetTaskInterface()->AddTask([m = std::move(msg), generation = epoch.load()] {
				if (!State::inGame || generation != epoch || !connection || connection != Net::Connection() || m.sender == connection) return;
				auto& cfg = Settings::Get();
				auto f = SplitFields(m.payload);
				std::uint64_t seq{};
				if (f.size() < 4 || !BetaRules::Read(f[1], seq) || seq <= seen[m.sender]) return;
				if (f[0]=="BUILD" && f.size()==4 && f[2]=="0.13-beta.2") {
					auto first = !peers.contains(m.sender);
					peers[m.sender]=Clock::now();
					if (first) nextPulse={};
					if (first && cfg.diagnostics) SKSE::log::info("TogetherSync peer {} build {} reference client {}",m.senderName,f[2],f[3]);
					seen[m.sender]=seq;
					return;
				}
				auto k = FormKey::Parse(f[2], f[3]);
				auto* ref = k ? k->Resolve<RE::TESObjectREFR>() : nullptr;
				if (!Nearby(ref, 2200)) return;
				seen[m.sender] = seq;
				if (f[0] == "USE" && f.size() == 4 && cfg.interactions && Allowed(ref)) {
					auto* proxy = RE::TESForm::LookupByID<RE::Actor>(Net::ResolveProxy(m.sender));
					if (!Nearby(proxy, 1200) || proxy->GetPosition().GetDistance(ref->GetPosition()) > 350) return;
					replaying = true;
					ref->ActivateRef(proxy, 0, nullptr, 1, false);
					replaying = false;
					return;
				}
				if (m.sender != source || !peers.contains(m.sender) || Clock::now()-peers.at(m.sender)>10s) return;
				if (f[0] == "BROKEN" && f.size()==4 && cfg.destruction && !ref->IsDestroyed()) {
					const auto health=BreakableHealth(ref);
					if (health && !damageRequested.contains(ref->GetFormID()) &&
						Papyrus::CallRefMethod(ref,"DamageObject",static_cast<float>(health))) {
						damageRequested.insert(ref->GetFormID());
						SKSE::log::info("Requested destruction of {}", k->ToString());
					}
					return;
				}
				if (f[0] == "LINE" && cfg.dialogue && f.size() == 5 && ref->As<RE::Actor>() && ValidLine(f[4])) {
					Notify(std::format("{}: {}", FormName(ref), f[4]));
					return;
				}
				if (f[0] != "NPC" || f.size() != 10) return;
				auto* actor = ref->As<RE::Actor>();
				if (!actor || actor->IsInKillMove() || actor->GetCurrentScene()) return;
				auto seat = actor->GetOccupiedFurniture().get();
				const auto seatKey = seat ? Key(seat.get()) : "";
				const bool dead = actor->IsDead();
				const bool furnitureReport = f[4]=="S" || f[4]=="B" || f[4]=="W";
				const bool sameSeat = !dead && seat && !seatKey.empty() && furnitureReport &&
					seatKey == std::format("{}|{}", f[5], f[6]) && FurnitureState(actor)==f[4];
				if (cfg.diagnostics && ((f[4] == "C") != actor->IsInCombat() || (f[4] == "D") != dead ||
					(furnitureReport && !sameSeat))) SKSE::log::info("NPC {} differs: peer {}, local dead={} combat={} furniture={}", k->ToString(), f[4], dead, actor->IsInCombat(), seatKey);
				if (!(dead && f[4] == "D" && cfg.corpses) && !(sameSeat && cfg.seats)) return;
				RE::NiPoint3 pos{};
				if (!BetaRules::Read(f[7], pos.x) || !BetaRules::Read(f[8], pos.y) || !BetaRules::Read(f[9], pos.z)) return;
				if (!BetaRules::CanAlign(dead, sameSeat, actor->GetPosition().GetDistance(pos), actor->IsInCombat())) return;
				const auto now = Clock::now();
				auto& last = corrected[actor->GetFormID()];
				if (now-last < 10s) return;
				last = now;
				actor->SetPosition(pos, false);
				SKSE::log::info("NPC root correction {}", k->ToString());
			});
		}

		void Scan()
		{
			auto& cfg = Settings::Get();
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* tes = RE::TES::GetSingleton();
			if (!player || !tes || !(IsSource() || cfg.diagnostics || cfg.recovery)) return;
			auto now = Clock::now();
			std::set<RE::FormID> active;
			std::vector<std::string> reports;
			tes->ForEachReferenceInRange(player, 2000.f, [&](RE::TESObjectREFR* ref) {
				const auto go = RE::BSContainer::ForEachResult::kContinue;
				auto* actor = ref ? ref->As<RE::Actor>() : nullptr;
				if (!actor || !Nearby(actor, 2000) || actor->GetCurrentScene() || actor->IsInKillMove()) return go;
				auto key = Key(actor);
				if (key.empty()) return go; // excludes locally spawned proxies
				const bool dead = actor->IsDead();
				const bool combat = actor->IsInCombat();
				auto seat = actor->GetOccupiedFurniture().get();
				const auto pos = actor->GetPosition();
				if (IsSource() && (seat || dead || combat)) {
					auto furniture = seat ? Key(seat.get()) : "";
					if (furniture.empty()) furniture = "-|0";
					const std::string_view kind = dead ? "D" : combat ? "C" : FurnitureState(actor);
					reports.push_back(std::format("{}|{}|{}|{:.1f}|{:.1f}|{:.1f}", key, kind, furniture, pos.x, pos.y, pos.z));
				}
				if (!combat || dead || seat || actor->IsChild() || actor->IsEssential() || actor->IsPlayerTeammate() ||
					actor->IsBleedingOut() || actor->IsUnconscious() ||
					static_cast<unsigned>(actor->GetAttackState()) != 0) return go;
				auto target = actor->GetActorRuntimeData().currentCombatTarget.get();
				if (!target || target->IsDead() || !target->Is3DLoaded() || pos.GetDistance(target->GetPosition()) > 200) return go;
				auto id = actor->GetFormID();
				active.insert(id);
				auto& w = watch[id];
				if (w.target != target->GetFormID() || pos.GetDistance(w.position) > 24) w = {pos, target->GetFormID(), now};
				if (now-w.since >= 15s) {
					if (cfg.diagnostics) SKSE::log::info("Possible idle combat {} target {:08X}", key, w.target);
					bool los{};
					if (cfg.recovery && cfg.recoveryRefs.contains(Lower(key)) && actor->IsHostileToActor(target.get()) &&
						actor->HasLineOfSight(target.get(), los)) {
						actor->EvaluatePackage(false, false);
						SKSE::log::info("Requested package evaluation for {}", key);
					}
					w.since = now;
				}
				return go;
			});
			for (std::size_t i = 0; i < 5 && i < reports.size(); ++i) {
				cursor %= reports.size();
				Net::Broadcast(channel, std::format("NPC|{}|{}", ++serial, reports[cursor++]));
			}
			std::erase_if(watch, [&](const auto& pair){ return !active.contains(pair.first); });
		}
	}

	void Install()
	{
		static Activation sink;
		RE::ScriptEventSourceHolder::GetSingleton()->AddEventSink<RE::TESActivateEvent>(&sink);
		Net::RegisterChannel(channel, Receive);
		SKSE::log::info("TogetherSync 0.13 beta 2 enabled");
	}

	void Reset()
	{
		++epoch;
		connection = 0;
		seen.clear();
		peers.clear();
		source=0;
		nextPulse={};
		corrected.clear();
		watch.clear();
		captions.clear();
		damageRequested.clear();
		nextBreakables={};
		cursor = 0;
		nextHello = nextScan = {};
		QuestSync::Reset();
		ItemSync::ResetMotion();
	}

	void Tick()
	{
		if (!State::inGame) return;
		auto id = Net::Connection();
		if (id != connection) {
			Reset();
			connection = id;
			SKSE::log::info("Beta connection {}", id);
			nextHello = Clock::now() + 6s;
		}
		if (!connection) return;
		auto now = Clock::now();
		if (now >= nextPulse) {
			nextPulse = now + 3s;
			Net::Broadcast(channel,std::format("BUILD|{}|0.13-beta.2|{}",++serial,IsSource()));
		}
		if (now >= nextScan) {
			auto selected=connection;
			std::erase_if(peers,[&](const auto& peer){ return now-peer.second>10s; });
			for (auto& [peer,last] : peers) {
				auto* proxy=RE::TESForm::LookupByID<RE::Actor>(Net::ResolveProxy(peer));
				selected=BetaRules::SelectSource(selected,peer,Nearby(proxy,4000),now-last<=10s);
			}
			if (selected!=source) {
				source=selected;
				captions.clear();
				SKSE::log::info("Automatic NPC reference connection {}",source);
			}
		}
		if (now >= nextHello) {
			QuestSync::SendHello();
			ItemSync::SendHello();
			nextHello = now + 90s;
		}
		QuestSync::Tick();
		if (now >= nextBreakables && IsSource() && Settings::Get().destruction) {
			nextBreakables = now + 10s;
			ShareBroken();
		}
		if (now >= nextLine && IsSource() && Settings::Get().dialogue) {
			nextLine = now + 500ms;
			ShareLines();
		}
		if (now >= nextScan) {
			nextScan = now + 2s;
			Scan();
		}
	}
}
