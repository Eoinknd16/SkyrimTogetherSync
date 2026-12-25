#include "WaitSync.h"

#include <bit>

#include "Net.h"
#include "Notify.h"
#include "Settings.h"

namespace TS::WaitSync
{
	namespace
	{
		// Messages (tab-separated):
		//   WAITASK  id hours requester   ask the party to wait
		//   WAITVOTE id voter yes reason  an answer, to the requester
		//   WAITGO   id hours             everyone agreed: wait now
		//   WAITCANCEL id reason          someone said no, or not everyone answered
		//   OFFSET   rev hours            the party's clock offset (newest rev wins)
		constexpr char kChannel[] = "togethersync.wait.v1";
		constexpr std::uint32_t kRecordVersion = 1;

		// Skyrim Together's own hook on the Papyrus VM update (address library ID, 1.6.629+).
		// STR sets the clock from the server inside it, every frame.
		constexpr std::uint64_t kVMUpdateID = 53926;

		constexpr auto kVoteTimeout = std::chrono::seconds(30);
		constexpr auto kOffsetHeartbeat = std::chrono::seconds(60);
		constexpr auto kWaitKeyWindow = std::chrono::milliseconds(2000);

		using Clock = std::chrono::steady_clock;

		// ---- the party's clock offset (main thread) ----
		double        g_offset{ 0.0 };    // hours added to the server's clock
		std::uint64_t g_rev{ 0 };         // when it was last changed; newest wins
		std::uint32_t g_revSeq{ 0 };

		// What Skyrim Together last wrote, and what we last wrote over it.
		float         g_rawHour{ -1.0f };
		float         g_rawDay{ 1.0f }, g_rawMonth{ 0.0f }, g_rawYear{ 201.0f };
		std::uint32_t g_lastWrittenHour{ 0xFFFFFFFF };
		bool          g_hookInstalled{ false };

		// ---- a wait in progress ----
		struct Animation
		{
			bool              active{ false };
			double            from{ 0.0 };
			double            to{ 0.0 };
			double            applied{ 0.0 };   // offset reached so far (for the day counter)
			double            seconds{ 2.0 };
			Clock::time_point start{};
			int               hours{ 0 };
			bool              finishQueued{ false };
		} g_anim;

		// ---- asking and answering ----
		struct PendingRequest
		{
			std::uint64_t         id{ 0 };
			int                   hours{ 0 };
			std::set<std::string> voters;  // who has to agree
			std::set<std::string> agreed;
			Clock::time_point     start{};
		};
		std::optional<PendingRequest> g_request;          // ours, waiting for answers
		std::uint64_t          g_deciding{ 0 };    // someone else's we've been asked about
		std::set<std::uint64_t> g_started;         // waits already run, so a resent GO does nothing
		Clock::time_point      g_waitKeyPressed{};
		Clock::time_point      g_lastOffsetSent{};
		bool                   g_timeoutQueued{ false };

		std::uint64_t NewId()
		{
			static std::mt19937_64 rng{ std::random_device{}() ^ static_cast<std::uint64_t>(Clock::now().time_since_epoch().count()) };
			std::uint64_t id = 0;
			while (id == 0) {
				id = rng();
			}
			return id;
		}

		std::uint64_t NewRev()
		{
			return (static_cast<std::uint64_t>(std::time(nullptr)) << 16) | (g_revSeq++ & 0xFFFF);
		}

		std::uint32_t Bits(float a_value)
		{
			return std::bit_cast<std::uint32_t>(a_value);
		}

		bool Enabled()
		{
			return Settings::Get().sharedWaiting && g_hookInstalled && Net::IsConnected();
		}

		std::vector<std::string_view> Split(std::string_view a_text)
		{
			std::vector<std::string_view> out;
			std::size_t                   start = 0;
			while (true) {
				const auto pos = a_text.find('\t', start);
				out.push_back(a_text.substr(start, pos == std::string_view::npos ? std::string_view::npos : pos - start));
				if (pos == std::string_view::npos) {
					return out;
				}
				start = pos + 1;
			}
		}

		template <class T>
		bool Parse(std::string_view a_text, T& a_value)
		{
			if constexpr (std::is_floating_point_v<T>) {
				try {
					a_value = static_cast<T>(std::stod(std::string(a_text)));
					return true;
				} catch (...) {
					return false;
				}
			} else {
				return std::from_chars(a_text.data(), a_text.data() + a_text.size(), a_value).ec == std::errc{};
			}
		}

		std::string Clean(std::string_view a_text)
		{
			std::string out(a_text);
			std::ranges::replace_if(out, [](char c) { return c == '\t' || c == '\n' || c == '\r'; }, ' ');
			return out;
		}

		std::string HoursText(int a_hours)
		{
			return a_hours == 1 ? std::string("1 hour") : std::format("{} hours", a_hours);
		}

		// "until 19:00", from the clock as everyone sees it now.
		std::string UntilText(int a_hours)
		{
			const auto* calendar = RE::Calendar::GetSingleton();
			const float now = calendar && calendar->gameHour ? calendar->gameHour->value : 0.0f;
			const auto  end = std::fmod(static_cast<double>(now) + a_hours, 24.0);
			const auto  h = static_cast<int>(end);
			const auto  m = static_cast<int>((end - h) * 60.0);
			return std::format("until {:02}:{:02}", h, m);
		}

		// ---- message boxes ----

		class Callback final : public RE::IMessageBoxCallback
		{
		public:
			explicit Callback(std::function<void(std::uint8_t)> a_fn) :
				_fn(std::move(a_fn))
			{}

			void operator()(std::uint8_t a_button) override
			{
				SKSE::GetTaskInterface()->AddTask([fn = _fn, a_button]() { fn(a_button); });
			}

		private:
			std::function<void(std::uint8_t)> _fn;
		};

		void Ask(const std::string& a_body, const std::vector<std::string>& a_buttons, std::function<void(std::uint8_t)> a_fn)
		{
			RE::BSTArray<RE::BSString> buttons;
			for (const auto& b : a_buttons) {
				buttons.push_back(RE::BSString(b.c_str()));
			}
			const RE::BSTSmartPointer<RE::IMessageBoxCallback> callback{ new Callback(std::move(a_fn)) };
			RE::MessageBoxMenu::Create(RE::BSString(a_body.c_str()), callback, 0, RE::WARNING_TYPES::kDefault, RE::UI_DEPTH_PRIORITY::kMessage, buttons);
		}

		// ---- the wait itself ----

		void SendOffset()
		{
			if (g_rev != 0) {
				Net::Broadcast(kChannel, std::format("OFFSET\t{}\t{:.6f}", g_rev, g_offset));
			}
			g_lastOffsetSent = Clock::now();
		}

		void Start(std::uint64_t a_id, int a_hours)
		{
			if (!g_started.insert(a_id).second || a_hours <= 0) {
				return;
			}
			if (g_anim.active) {
				// Finish the one already running first, so neither is lost.
				g_offset = g_anim.to;
				g_anim.active = false;
			}
			g_anim = {};
			g_anim.active = true;
			g_anim.from = g_offset;
			g_anim.to = g_offset + a_hours;
			g_anim.applied = g_offset;
			g_anim.hours = a_hours;
			// About as long as a vanilla wait feels: a third of a second an hour, 1.5 to 6 seconds.
			g_anim.seconds = std::clamp(a_hours * 0.35, 1.5, 6.0);
			g_anim.start = Clock::now();
			g_rev = NewRev();
			Notify(std::format("Waiting {}...", HoursText(a_hours)));
		}

		void Finish()
		{
			g_offset = g_anim.to;
			const auto hours = g_anim.hours;
			g_anim = {};
			// Waiting heals you, as it would on your own.
			if (auto* player = RE::PlayerCharacter::GetSingleton()) {
				auto* av = player->AsActorValueOwner();
				av->RestoreActorValue(RE::ActorValue::kHealth, 100000.0f);
				av->RestoreActorValue(RE::ActorValue::kMagicka, 100000.0f);
				av->RestoreActorValue(RE::ActorValue::kStamina, 100000.0f);
			}
			Notify(std::format("You waited {}", HoursText(hours)));
			SendOffset();
		}

		void CancelRequest(const std::string& a_reason)
		{
			if (!g_request) {
				return;
			}
			Net::Broadcast(kChannel, std::format("WAITCANCEL\t{}\t{}", g_request->id, Clean(a_reason)));
			g_request.reset();
			Notify(std::format("Not waiting: {}", a_reason));
		}

		void Request(int a_hours)
		{
			if (g_request || g_deciding || g_anim.active) {
				Notify("The party is already deciding on a wait");
				return;
			}
			const auto id = NewId();
			auto       voters = Net::PartyNames();
			if (voters.empty()) {
				// Alone on the server: nobody to ask.
				Net::Broadcast(kChannel, std::format("WAITGO\t{}\t{}", id, a_hours));
				Start(id, a_hours);
				return;
			}
			PendingRequest request;
			request.id = id;
			request.hours = a_hours;
			request.voters = { voters.begin(), voters.end() };
			request.start = Clock::now();
			g_request = std::move(request);
			Net::Broadcast(kChannel, std::format("WAITASK\t{}\t{}\t{}", id, a_hours, Clean(Net::OwnName())));
			Notify(std::format("Asking the party to wait {}...", HoursText(a_hours)));
		}

		void ChooseHours()
		{
			const auto* calendar = RE::Calendar::GetSingleton();
			const float now = calendar && calendar->gameHour ? calendar->gameHour->value : 12.0f;
			const int   untilMorning = std::max(1, static_cast<int>(std::ceil(std::fmod(30.0 - now, 24.0))));
			const int   untilEvening = std::max(1, static_cast<int>(std::ceil(std::fmod(42.0 - now, 24.0))));
			static constexpr std::array<int, 6> kHours{ 1, 2, 4, 8, 12, 24 };
			std::vector<std::string> buttons;
			for (const auto h : kHours) {
				buttons.push_back(HoursText(h));
			}
			buttons.push_back(std::format("Until morning ({})", HoursText(untilMorning)));
			buttons.push_back(std::format("Until evening ({})", HoursText(untilEvening)));
			buttons.emplace_back("Cancel");
			Ask("Wait with the party\n\nHow long? Everyone in the party has to agree, then you all wait together.", buttons,
				[untilMorning, untilEvening](std::uint8_t a_button) {
					if (a_button < kHours.size()) {
						Request(kHours[a_button]);
					} else if (a_button == kHours.size()) {
						Request(untilMorning);
					} else if (a_button == kHours.size() + 1) {
						Request(untilEvening);
					}
				});
		}

		// ---- incoming (game thread) ----

		void OnAsk(std::uint64_t a_id, int a_hours, std::string a_requester)
		{
			const auto vote = [a_id](bool a_yes, const std::string& a_reason) {
				Net::Broadcast(kChannel, std::format("WAITVOTE\t{}\t{}\t{}\t{}", a_id, Clean(Net::OwnName()), a_yes ? 1 : 0, Clean(a_reason)));
			};
			if (!Settings::Get().sharedWaiting) {
				vote(false, "they have shared waiting turned off");
				return;
			}
			if (g_request || g_deciding || g_anim.active) {
				vote(false, "they're already deciding on another wait");
				return;
			}
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (player && player->IsInCombat()) {
				vote(false, "they're in combat");
				return;
			}
			g_deciding = a_id;
			const auto who = DisplayName(a_requester);
			Ask(std::format("{} wants the party to wait {}, {}.", who, HoursText(a_hours), UntilText(a_hours)), { "Wait", "Not now" },
				[a_id, vote, who](std::uint8_t a_button) {
					if (g_deciding != a_id) {
						return;  // cancelled while the question was up
					}
					g_deciding = 0;
					vote(a_button == 0, a_button == 0 ? "" : "they'd rather not wait");
					if (a_button == 0) {
						Notify(std::format("Waiting for the rest of the party to agree with {}", who));
					}
				});
		}

		void OnVote(std::uint64_t a_id, std::string a_voter, bool a_yes, std::string a_reason)
		{
			if (!g_request || g_request->id != a_id || !g_request->voters.contains(a_voter)) {
				return;
			}
			if (!a_yes) {
				CancelRequest(std::format("{} {}", DisplayName(a_voter), a_reason.empty() ? std::string("said no") : a_reason));
				return;
			}
			g_request->agreed.insert(a_voter);
			if (g_request->agreed.size() >= g_request->voters.size()) {
				const auto id = g_request->id;
				const auto hours = g_request->hours;
				g_request.reset();
				Net::Broadcast(kChannel, std::format("WAITGO\t{}\t{}", id, hours));
				Start(id, hours);
			}
		}

		void OnCancel(std::uint64_t a_id, std::string a_reason)
		{
			if (g_deciding == a_id) {
				g_deciding = 0;
				Notify(std::format("Not waiting: {}", a_reason));
			}
		}

		void OnOffset(std::uint64_t a_rev, double a_offset)
		{
			if (a_rev <= g_rev || g_anim.active) {
				return;
			}
			const auto diff = a_offset - g_offset;
			g_offset = a_offset;
			g_rev = a_rev;
			if (std::abs(diff) >= 0.5) {
				SKSE::log::info("Shared waiting: matched the party's clock ({:+.1f} hours)", diff);
			}
		}

		void OnMessage(Net::Incoming&& a_in)
		{
			SKSE::GetTaskInterface()->AddTask([in = std::move(a_in)]() {
				const auto f = Split(in.payload);
				if (f.empty()) {
					return;
				}
				std::uint64_t id{};
				if (f[0] == "WAITASK" && f.size() >= 4) {
					int hours{};
					if (Parse(f[1], id) && Parse(f[2], hours) && hours > 0 && hours <= 48) {
						OnAsk(id, hours, in.senderName.empty() ? std::string(f[3]) : in.senderName);
					}
				} else if (f[0] == "WAITVOTE" && f.size() >= 4) {
					int yes{};
					if (Parse(f[1], id) && Parse(f[3], yes)) {
						const auto voter = in.senderName.empty() ? std::string(f[2]) : in.senderName;
						OnVote(id, voter, yes != 0, f.size() >= 5 ? std::string(f[4]) : std::string{});
					}
				} else if (f[0] == "WAITGO" && f.size() >= 3) {
					int hours{};
					if (Parse(f[1], id) && Parse(f[2], hours) && hours > 0 && hours <= 48) {
						if (g_deciding == id) {
							g_deciding = 0;
						}
						Start(id, hours);
					}
				} else if (f[0] == "WAITCANCEL" && f.size() >= 2) {
					if (Parse(f[1], id)) {
						OnCancel(id, f.size() >= 3 ? std::string(f[2]) : std::string("the wait was cancelled"));
					}
				} else if (f[0] == "OFFSET" && f.size() >= 3) {
					std::uint64_t rev{};
					double        offset{};
					if (Parse(f[1], rev) && Parse(f[2], offset) && std::isfinite(offset)) {
						OnOffset(rev, offset);
					}
				}
			});
		}

		// ---- every frame, right after Skyrim Together sets the clock ----

		void AddDays(float& a_day, float& a_month, float& a_year, long long a_days)
		{
			static constexpr std::array<int, 12> kDaysIn{ 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
			auto day = static_cast<long long>(a_day);
			auto month = std::clamp(static_cast<long long>(a_month), 0LL, 11LL);
			auto year = static_cast<long long>(a_year);
			day += a_days;
			while (day > kDaysIn.at(static_cast<std::size_t>(month))) {
				day -= kDaysIn.at(static_cast<std::size_t>(month));
				if (++month > 11) {
					month = 0;
					++year;
				}
			}
			a_day = static_cast<float>(day);
			a_month = static_cast<float>(month);
			a_year = static_cast<float>(year);
		}

		void ApplyClock()
		{
			if (!Enabled()) {
				g_rawHour = -1.0f;
				return;
			}
			auto* calendar = RE::Calendar::GetSingleton();
			if (!calendar || !calendar->gameHour || !calendar->gameDay || !calendar->gameMonth || !calendar->gameYear || !calendar->gameDaysPassed) {
				return;
			}
			const auto now = Clock::now();

			// A wait in progress: move the offset along, and the day counter with it.
			double offset = g_offset;
			if (g_anim.active) {
				const double t = std::clamp(std::chrono::duration<double>(now - g_anim.start).count() / g_anim.seconds, 0.0, 1.0);
				const double eased = t * t * (3.0 - 2.0 * t);
				const double current = g_anim.from + (g_anim.to - g_anim.from) * eased;
				calendar->gameDaysPassed->value += static_cast<float>((current - g_anim.applied) / 24.0);
				g_anim.applied = current;
				offset = current;
				if (t >= 1.0 && !g_anim.finishQueued) {
					g_anim.finishQueued = true;
					SKSE::GetTaskInterface()->AddTask([]() { Finish(); });
				}
			}

			// Did Skyrim Together set the clock since we last wrote it? Then that's the base.
			const float hour = calendar->gameHour->value;
			if (g_rawHour < 0.0f || Bits(hour) != g_lastWrittenHour) {
				g_rawHour = hour;
				g_rawDay = calendar->gameDay->value;
				g_rawMonth = calendar->gameMonth->value;
				g_rawYear = calendar->gameYear->value;
			}
			if (offset != 0.0) {
				const double total = static_cast<double>(g_rawHour) + offset;
				const auto   carry = static_cast<long long>(std::floor(total / 24.0));
				const auto   newHour = static_cast<float>(total - carry * 24.0);
				float        day = g_rawDay, month = g_rawMonth, year = g_rawYear;
				AddDays(day, month, year, carry);
				calendar->gameHour->value = newHour;
				calendar->gameDay->value = day;
				calendar->gameMonth->value = month;
				calendar->gameYear->value = year;
				g_lastWrittenHour = Bits(newHour);
			} else {
				g_lastWrittenHour = Bits(hour);
			}

			// Timeouts and the offset heartbeat.
			if (g_request && now - g_request->start > kVoteTimeout && !g_timeoutQueued) {
				g_timeoutQueued = true;
				SKSE::GetTaskInterface()->AddTask([]() {
					g_timeoutQueued = false;
					if (!g_request) {
						return;
					}
					std::string missing;
					for (const auto& name : g_request->voters) {
						if (!g_request->agreed.contains(name)) {
							missing += (missing.empty() ? "" : ", ") + name;
						}
					}
					CancelRequest(std::format("no answer from {}", missing));
				});
			}
			if (g_rev != 0 && now - g_lastOffsetSent > kOffsetHeartbeat) {
				g_lastOffsetSent = now;
				SKSE::GetTaskInterface()->AddTask([]() { SendOffset(); });
			}
		}

		// ---- the hook ----

		using VMUpdate_t = int (*)(void*, float);
		VMUpdate_t g_next{ nullptr };

		int VMUpdateThunk(void* a_vm, float a_delta)
		{
			const auto result = g_next(a_vm, a_delta);
			ApplyClock();
			return result;
		}

		// Skyrim Together has already hooked this function (a jump at its start). We take the
		// jump's place, call Skyrim Together's code ourselves, then correct the clock it set.
		void InstallHook()
		{
			REL::Relocation<std::uintptr_t> target{ REL::ID(kVMUpdateID) };
			const auto                      addr = target.address();
			const auto*                     bytes = reinterpret_cast<const std::uint8_t*>(addr);
			if (bytes[0] == 0xE9) {
				const auto disp = *reinterpret_cast<const std::int32_t*>(addr + 1);
				g_next = reinterpret_cast<VMUpdate_t>(addr + 5 + disp);
				SKSE::GetTrampoline().write_branch<5>(addr, &VMUpdateThunk);
			} else if (bytes[0] == 0xFF && bytes[1] == 0x25) {
				const auto disp = *reinterpret_cast<const std::int32_t*>(addr + 2);
				g_next = *reinterpret_cast<VMUpdate_t*>(addr + 6 + disp);
				SKSE::GetTrampoline().write_branch<6>(addr, &VMUpdateThunk);
			} else {
				SKSE::log::warn("Shared waiting: Skyrim Together's clock hook wasn't found (first byte {:02X}); shared waiting is off", bytes[0]);
				return;
			}
			g_hookInstalled = true;
			SKSE::log::info("Shared waiting installed (chained after {:X})", reinterpret_cast<std::uintptr_t>(g_next));
		}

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
				const auto* events = RE::UserEvents::GetSingleton();
				for (auto* e = a_events ? *a_events : nullptr; e && events; e = e->next) {
					if (auto* button = e->AsButtonEvent(); button && button->IsDown() && button->QUserEvent() == events->wait) {
						g_waitKeyPressed = Clock::now();
					}
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
			{
				if (!a_event || !a_event->opening || a_event->menuName != RE::SleepWaitMenu::MENU_NAME) {
					return RE::BSEventNotifyControl::kContinue;
				}
				// Only the Wait key: beds keep the vanilla menu (sleep quests, Well Rested).
				if (!Enabled() || Clock::now() - g_waitKeyPressed > kWaitKeyWindow) {
					return RE::BSEventNotifyControl::kContinue;
				}
				g_waitKeyPressed = {};
				if (auto* queue = RE::UIMessageQueue::GetSingleton()) {
					queue->AddMessage(RE::SleepWaitMenu::MENU_NAME, RE::UI_MESSAGE_TYPE::kHide, nullptr);
				}
				SKSE::GetTaskInterface()->AddTask([]() { ChooseHours(); });
				return RE::BSEventNotifyControl::kContinue;
			}

		private:
			EventSink() = default;
		};
	}

	void Install()
	{
		InstallHook();
		Net::RegisterChannel(kChannel, OnMessage);
		Net::OnPeerJoined([]() { SKSE::GetTaskInterface()->AddTask([]() { SendOffset(); }); });
		if (auto* input = RE::BSInputDeviceManager::GetSingleton()) {
			input->AddEventSink<RE::InputEvent*>(EventSink::Get());
		}
		if (auto* ui = RE::UI::GetSingleton()) {
			ui->AddEventSink<RE::MenuOpenCloseEvent>(EventSink::Get());
		}
	}

	void OnGameReady()
	{
		g_request.reset();
		g_deciding = 0;
		g_anim = {};
		g_rawHour = -1.0f;
		g_lastWrittenHour = 0xFFFFFFFF;
	}

	void Save(SKSE::SerializationInterface* a_intfc)
	{
		if (!a_intfc->OpenRecord(kRecordType, kRecordVersion)) {
			return;
		}
		const double offset = g_anim.active ? g_anim.to : g_offset;
		a_intfc->WriteRecordData(offset);
		a_intfc->WriteRecordData(g_rev);
	}

	void Load(SKSE::SerializationInterface* a_intfc, std::uint32_t a_version)
	{
		double        offset{};
		std::uint64_t rev{};
		if (a_version != kRecordVersion || !a_intfc->ReadRecordData(offset) || !a_intfc->ReadRecordData(rev) || !std::isfinite(offset)) {
			SKSE::log::warn("Shared waiting: couldn't read the saved clock offset");
			return;
		}
		g_offset = offset;
		g_rev = rev;
		SKSE::log::info("Shared waiting: loaded clock offset {:.2f} hours", g_offset);
	}

	void Revert()
	{
		g_offset = 0.0;
		g_rev = 0;
		g_anim = {};
	}
}
