#include "NewsFeed.h"

#include "Net.h"
#include "Notify.h"
#include "Settings.h"
#include "State.h"

// Wire format on channel "togethersync.news.v1":
//   NEWS|<text>     receiver shows "<sender name> <text>", e.g. "Eoin" + "reached level 20"

namespace TS::NewsFeed
{
	namespace
	{
		constexpr char kChannel[] = "togethersync.news.v1";

		std::mutex           g_lock;
		std::set<RE::FormID> g_knownSpells;
		RE::FormID           g_lastLocation{ 0 };
		std::chrono::steady_clock::time_point g_lastLocationTime{};

		void Send(const std::string& a_text)
		{
			if (Settings::Get().newsFeed && State::inGame) {
				Net::Broadcast(kChannel, "NEWS|" + a_text);
			}
		}

		bool IsLearnableSpell(RE::SpellItem* a_spell)
		{
			if (!a_spell || a_spell->GetSpellType() != RE::MagicSystem::SpellType::kSpell) {
				return false;
			}
			if (a_spell->GetCastingType() == RE::MagicSystem::CastingType::kConstantEffect) {
				return false;
			}
			const char* name = a_spell->GetName();
			return name && *name;
		}

		// Spells the player currently knows, out of the castable spells in the game.
		std::set<RE::FormID> CurrentSpells()
		{
			std::set<RE::FormID> result;
			auto*                player = RE::PlayerCharacter::GetSingleton();
			auto*                handler = RE::TESDataHandler::GetSingleton();
			if (!player || !handler) {
				return result;
			}
			for (auto* spell : handler->GetFormArray<RE::SpellItem>()) {
				if (IsLearnableSpell(spell) && player->HasSpell(spell)) {
					result.insert(spell->GetFormID());
				}
			}
			return result;
		}

		void CheckNewSpells()
		{
			auto current = CurrentSpells();
			std::vector<RE::FormID> learned;
			{
				std::scoped_lock lock(g_lock);
				std::ranges::set_difference(current, g_knownSpells, std::back_inserter(learned));
				g_knownSpells = std::move(current);
			}
			// More than a handful at once is a mod or console command, not a spell tome.
			if (learned.empty() || learned.size() > 3) {
				return;
			}
			for (const auto id : learned) {
				if (auto* spell = RE::TESForm::LookupByID<RE::SpellItem>(id)) {
					Send(std::format("learned {}", FormName(spell)));
				}
			}
		}

		void OnMessage(Net::Incoming&& a_in)
		{
			SKSE::GetTaskInterface()->AddTask([in = std::move(a_in)]() {
				if (!State::inGame || !Settings::Get().newsFeed) {
					return;
				}
				std::string_view payload = in.payload;
				if (!payload.starts_with("NEWS|")) {
					return;
				}
				payload.remove_prefix(5);
				if (payload.empty() || payload.size() > 200) {
					return;
				}
				Notify(std::format("{} {}", DisplayName(in.senderName), payload));
			});
		}

		class EventSink final :
			public RE::BSTEventSink<RE::LevelIncrease::Event>,
			public RE::BSTEventSink<RE::SpellsLearned::Event>,
			public RE::BSTEventSink<RE::TESActorLocationChangeEvent>,
			public RE::BSTEventSink<RE::LocationCleared::Event>
		{
		public:
			static EventSink* Get()
			{
				static EventSink singleton;
				return &singleton;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::LevelIncrease::Event* a_event, RE::BSTEventSource<RE::LevelIncrease::Event>*) override
			{
				if (a_event && Settings::Get().newsLevels) {
					Send(std::format("reached level {}", a_event->newLevel));
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::SpellsLearned::Event*, RE::BSTEventSource<RE::SpellsLearned::Event>*) override
			{
				if (Settings::Get().newsSpells && State::inGame) {
					// The event carries no data; diff once the spell has been added.
					SKSE::GetTaskInterface()->AddTask([]() { CheckNewSpells(); });
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::TESActorLocationChangeEvent* a_event, RE::BSTEventSource<RE::TESActorLocationChangeEvent>*) override
			{
				if (!a_event || !a_event->newLoc || !Settings::Get().newsLocations ||
					a_event->actor.get() != RE::PlayerCharacter::GetSingleton()) {
					return RE::BSEventNotifyControl::kContinue;
				}
				auto* location = a_event->newLoc;
				const char* name = location->GetName();
				if (!name || !*name) {
					return RE::BSEventNotifyControl::kContinue;
				}

				std::string text;
				if (location->HasKeywordString("LocTypeClearable") || location->HasKeywordString("LocTypeDungeon")) {
					text = std::format("entered {}", name);
				} else if (location->HasKeywordString("LocTypeCity") || location->HasKeywordString("LocTypeTown")) {
					text = std::format("arrived in {}", name);
				} else {
					return RE::BSEventNotifyControl::kContinue;
				}

				// Walking back and forth over a boundary shouldn't spam the party.
				const auto now = std::chrono::steady_clock::now();
				{
					std::scoped_lock lock(g_lock);
					if (location->GetFormID() == g_lastLocation && now - g_lastLocationTime < std::chrono::minutes(3)) {
						return RE::BSEventNotifyControl::kContinue;
					}
					g_lastLocation = location->GetFormID();
					g_lastLocationTime = now;
				}
				Send(text);
				return RE::BSEventNotifyControl::kContinue;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::LocationCleared::Event*, RE::BSTEventSource<RE::LocationCleared::Event>*) override
			{
				if (!Settings::Get().newsCleared) {
					return RE::BSEventNotifyControl::kContinue;
				}
				auto* player = RE::PlayerCharacter::GetSingleton();
				auto* location = player ? player->GetCurrentLocation() : nullptr;
				const char* name = location ? location->GetName() : nullptr;
				if (name && *name) {
					Send(std::format("cleared {}", name));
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
		RE::ScriptEventSourceHolder::GetSingleton()->AddEventSink<RE::TESActorLocationChangeEvent>(sink);
		if (auto* source = RE::LevelIncrease::GetEventSource()) {
			source->AddEventSink(sink);
		}
		if (auto* source = RE::SpellsLearned::GetEventSource()) {
			source->AddEventSink(sink);
		}
		if (auto* source = RE::LocationCleared::GetEventSource()) {
			source->AddEventSink(sink);
		}
		SKSE::log::info("News feed installed");
	}

	void OnGameReady()
	{
		auto current = CurrentSpells();
		std::scoped_lock lock(g_lock);
		g_knownSpells = std::move(current);
		g_lastLocation = 0;
	}
}
