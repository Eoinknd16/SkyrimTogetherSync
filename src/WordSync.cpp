#include "WordSync.h"

#include "FormKey.h"
#include "Net.h"
#include "Notify.h"
#include "Papyrus.h"
#include "Settings.h"
#include "State.h"

// Wire format on channel "togethersync.words.v1":
//   WORD|<plugin>|<localFormIdHex>          sender just learned this word
//   WORDS\n<plugin>|<hex>\n...              catch-up: every word the sender knows
//   HELLO                                   sender loaded in; please send WORDS
//
// The game has no "word learned" event, so known words are compared every two
// seconds. Learning uses the game's own Game.TeachWord, the same call quests use.

namespace TS::WordSync
{
	namespace
	{
		constexpr char kChannel[] = "togethersync.words.v1";
		constexpr auto kCheckInterval = std::chrono::seconds(2);

		std::set<RE::FormID> g_known;    // words we knew at the last check
		std::set<RE::FormID> g_taught;   // words we taught from a remote message (don't re-send)

		bool IsKnown(const RE::TESWordOfPower* a_word)
		{
			return a_word && (a_word->GetFormFlags() & RE::TESForm::RecordFlags::kKnown) != 0;
		}

		std::set<RE::FormID> KnownWords()
		{
			std::set<RE::FormID> result;
			if (auto* handler = RE::TESDataHandler::GetSingleton()) {
				for (auto* word : handler->GetFormArray<RE::TESWordOfPower>()) {
					if (IsKnown(word)) {
						result.insert(word->GetFormID());
					}
				}
			}
			return result;
		}

		// "Fus (Force) - Unrelenting Force"
		std::string Describe(RE::TESWordOfPower* a_word)
		{
			std::string text = FormName(a_word);
			if (!a_word->translation.empty()) {
				text += std::format(" ({})", a_word->translation.c_str());
			}
			if (auto* handler = RE::TESDataHandler::GetSingleton()) {
				for (auto* shout : handler->GetFormArray<RE::TESShout>()) {
					if (!shout) {
						continue;
					}
					for (const auto& variation : shout->variations) {
						if (variation.word == a_word) {
							return text + " - " + FormName(shout);
						}
					}
				}
			}
			return text;
		}

		bool Teach(RE::TESWordOfPower* a_word)
		{
			if (!a_word || IsKnown(a_word)) {
				return false;
			}
			g_taught.insert(a_word->GetFormID());
			if (!Papyrus::CallGlobal("Game", "TeachWord", a_word)) {
				g_taught.erase(a_word->GetFormID());
				SKSE::log::warn("Could not teach word {}", FormName(a_word));
				return false;
			}
			SKSE::log::info("Taught word {}", FormName(a_word));
			return true;
		}

		void HandleSnapshot(std::string_view a_payload, const std::string& a_sender)
		{
			std::size_t learned = 0;
			std::size_t start = a_payload.find('\n');
			while (start != std::string_view::npos) {
				const auto end = a_payload.find('\n', start + 1);
				const auto line = a_payload.substr(start + 1, end == std::string_view::npos ? std::string_view::npos : end - start - 1);
				start = end;
				const auto fields = SplitFields(line);
				const auto key = fields.size() >= 2 ? FormKey::Parse(fields[0], fields[1]) : std::nullopt;
				if (key && Teach(key->Resolve<RE::TESWordOfPower>())) {
					++learned;
				}
			}
			if (learned > 0) {
				Notify(std::format("Learned {} word(s) of power from {}", learned, DisplayName(a_sender)));
			}
		}

		void OnMessage(Net::Incoming&& a_in)
		{
			SKSE::GetTaskInterface()->AddTask([in = std::move(a_in)]() {
				if (!State::inGame || !Settings::Get().syncWords) {
					return;
				}
				const std::string_view payload = in.payload;
				if (payload == "HELLO") {
					BroadcastSnapshot();
				} else if (payload.starts_with("WORDS")) {
					HandleSnapshot(payload, in.senderName);
				} else if (payload.starts_with("WORD|")) {
					const auto fields = SplitFields(payload);
					const auto key = fields.size() >= 3 ? FormKey::Parse(fields[1], fields[2]) : std::nullopt;
					auto*      word = key ? key->Resolve<RE::TESWordOfPower>() : nullptr;
					if (Teach(word)) {
						Notify(std::format("{} learned a word of power: {}", DisplayName(in.senderName), Describe(word)));
					}
				}
			});
		}
	}

	void Install()
	{
		Net::RegisterChannel(kChannel, &OnMessage);
		SKSE::log::info("Word sync installed");
	}

	void OnGameReady()
	{
		g_known = KnownWords();
		g_taught.clear();
	}

	void Tick()
	{
		if (!State::inGame || !Settings::Get().syncWords) {
			return;
		}
		static std::chrono::steady_clock::time_point last{};
		const auto                                   now = std::chrono::steady_clock::now();
		if (now - last < kCheckInterval) {
			return;
		}
		last = now;

		auto current = KnownWords();
		for (const auto id : current) {
			if (g_known.contains(id)) {
				continue;
			}
			if (g_taught.erase(id) > 0) {
				continue;  // we learned it from someone else
			}
			auto* word = RE::TESForm::LookupByID<RE::TESWordOfPower>(id);
			if (auto key = FormKey::From(word)) {
				if (Net::Broadcast(kChannel, std::format("WORD|{}", key->ToString()))) {
					SKSE::log::info("Shared word {}", FormName(word));
				}
			}
		}
		g_known = std::move(current);
	}

	void SendHello()
	{
		if (Settings::Get().syncWords && Settings::Get().catchUpOnJoin) {
			Net::Broadcast(kChannel, "HELLO");
		}
	}

	void BroadcastSnapshot()
	{
		if (!State::inGame || !Settings::Get().syncWords || !Settings::Get().catchUpOnJoin) {
			return;
		}
		static std::chrono::steady_clock::time_point last{};
		const auto                                   now = std::chrono::steady_clock::now();
		if (last != std::chrono::steady_clock::time_point{} && now - last < std::chrono::seconds(5)) {
			return;
		}
		last = now;

		std::string message = "WORDS";
		std::size_t count = 0;
		for (const auto id : KnownWords()) {
			if (auto key = FormKey::From(RE::TESForm::LookupByID(id))) {
				message += "\n" + key->ToString();
				++count;
			}
		}
		if (count > 0) {
			Net::Broadcast(kChannel, message);
		}
	}
}
