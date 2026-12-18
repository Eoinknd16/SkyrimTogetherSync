#include "ItemSync.h"
#include "Beta.h"
#include "BetaRules.h"

#include "FormKey.h"
#include "ItemCodec.h"
#include "NameTags.h"
#include "Net.h"
#include "Notify.h"
#include "Papyrus.h"
#include "Settings.h"
#include "State.h"

// Two kinds of world item:
//   - Placed by a plugin (most loot and clutter): every game has the same reference,
//     so it is identified by FormKey.
//   - Created at runtime (dropped items): every game has its own reference with its
//     own FormID, so each one gets a random 64-bit network ID, and every game keeps a
//     map from network ID to its local copy.
//
// Wire format on channel "togethersync.items.v1":
//   TAKE|<plugin>|<refHex>                 a placed item was picked up
//   TAKEID|<id>                            a shared dropped item was picked up
//   DROP|<id>|<item key: 2 fields, see ItemCodec.h>|<count>|<place>|<x>|<y>|<z>|<ax>|<ay>|<az>
//   MOVE|<plugin>|<refHex>|<x>|<y>|<z>|<ax>|<ay>|<az>      (angles in radians)
//   MOVEID|<id>|<x>|<y>|<z>|<ax>|<ay>|<az>
//   TAKES\n<plugin>|<refHex>\n...          catch-up: placed items already taken
//   HELLO                                  sender loaded in; send DROPs + TAKES
// <place> is "W|<plugin>|<worldspaceHex>" outdoors or "C|<plugin>|<cellHex>" indoors.

namespace TS::ItemSync
{
	namespace
	{
		constexpr char          kChannel[] = "togethersync.items.v1";
		constexpr std::uint32_t kRecordVersion = 1;
		constexpr RE::FormID    kPlayerID = 0x14;
		constexpr auto          kTickInterval = std::chrono::milliseconds(500);
		constexpr auto          kMinSettle = std::chrono::milliseconds(1500);
		constexpr auto          kMaxSettle = std::chrono::seconds(8);

		struct Transform
		{
			RE::NiPoint3 pos;
			RE::NiPoint3 angle;
		};

		struct SharedItem
		{
			RE::FormID  localRef{ 0 };  // our copy (or the original, if we dropped it)
			bool        dropper{ false };
			std::string itemKey;
			std::int32_t count{ 1 };
			std::string place;
		};

		// A loose item the player just activated. By the time the "picked up" event arrives
		// the world reference is often gone, so we note who it was while it still exists.
		struct Activated
		{
			RE::FormID                            refID{ 0 };
			std::string                           refKey;
			std::chrono::steady_clock::time_point when;
		};
		std::map<RE::FormID, Activated> g_activated;  // by base object

		// A dropped or released object we're waiting on to stop moving.
		struct Settling
		{
			RE::ObjectRefHandle                   ref;
			std::optional<std::uint64_t>          id;      // dropped item
			std::string                           refKey;  // or placed object being moved
			bool                                  isDrop{ false };
			std::chrono::steady_clock::time_point since;
			RE::NiPoint3                          lastPos;
		};

		std::mutex g_lock;
		std::map<std::uint64_t, SharedItem> g_items;      // network ID -> item
		std::map<RE::FormID, std::uint64_t> g_byRef;      // local copy -> network ID
		std::set<std::string>               g_taken;      // placed items picked up (FormKeys)
		std::map<std::uint64_t, std::string> g_pendingDrops;  // DROPs for places we aren't in
		std::map<std::string, Transform>    g_pendingMoves;   // MOVEs for objects not loaded
		std::vector<Settling>               g_settling;

		// Physics: where each nearby loose item was last known to rest (scan baseline),
		// and where it was on the previous scan (to tell when it has stopped moving).
		constexpr float kScanRadius = 2500.0f;  // ~35 m
		constexpr float kMovedDistance = 8.0f;
		constexpr float kStillDistance = 1.0f;
		std::map<RE::FormID, RE::NiPoint3> g_baseline;
		std::map<RE::FormID, RE::NiPoint3> g_lastSeen;
		std::string                        g_scanPlace;

		// ---- helpers ----

		std::uint64_t NewID()
		{
			static std::mt19937_64 rng{ std::random_device{}() ^
										static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) };
			std::uint64_t id = 0;
			while (id == 0) {
				id = rng();
			}
			return id;
		}

		std::string PlaceOf(RE::TESObjectREFR* a_ref)
		{
			auto* cell = a_ref ? a_ref->GetParentCell() : nullptr;
			if (!cell) {
				return {};
			}
			if (cell->IsInteriorCell()) {
				auto key = FormKey::From(cell);
				return key ? "C|" + key->ToString() : std::string{};
			}
			auto key = FormKey::From(a_ref->GetWorldspace());
			return key ? "W|" + key->ToString() : std::string{};
		}

		std::string OurPlace()
		{
			return PlaceOf(RE::PlayerCharacter::GetSingleton());
		}

		Transform TransformOf(RE::TESObjectREFR* a_ref)
		{
			return { a_ref->GetPosition(), a_ref->GetAngle() };
		}

		std::string Format(const Transform& a_t)
		{
			return std::format("{:.1f}|{:.1f}|{:.1f}|{:.4f}|{:.4f}|{:.4f}", a_t.pos.x, a_t.pos.y, a_t.pos.z, a_t.angle.x, a_t.angle.y, a_t.angle.z);
		}

		std::optional<Transform> ParseTransform(const std::vector<std::string_view>& a_fields, std::size_t a_first)
		{
			if (a_fields.size() < a_first + 6) {
				return std::nullopt;
			}
			float v[6]{};
			for (std::size_t i = 0; i < 6; ++i) {
				const auto& f = a_fields[a_first + i];
				if (!BetaRules::Read(f, v[i]) || std::abs(v[i]) > (i < 3 ? 10000000.f : 100.f)) {
					return std::nullopt;
				}
			}
			return Transform{ { v[0], v[1], v[2] }, { v[3], v[4], v[5] } };
		}

		std::optional<std::uint64_t> ParseID(std::string_view a_text)
		{
			std::uint64_t id{};
			if (!BetaRules::Read(a_text, id) || id == 0) {
				return std::nullopt;
			}
			return id;
		}

		// Only loose items lying in the world may be removed or moved because of another
		// player. Anything else (an NPC, a container, a door, furniture...) is left alone,
		// so a bad or mismatched key can never delete part of the world.
		bool IsLooseItem(RE::TESObjectREFR* a_ref)
		{
			if (!a_ref || a_ref->IsDeleted() || a_ref->As<RE::Actor>()) {
				return false;
			}
			auto* base = a_ref->GetBaseObject();
			return base && base->IsInventoryObject();
		}

		bool IsMovableObject(RE::TESObjectREFR* a_ref)
		{
			if (IsLooseItem(a_ref)) {
				return true;
			}
			auto* base = a_ref && !a_ref->IsDeleted() && !a_ref->As<RE::Actor>() ? a_ref->GetBaseObject() : nullptr;
			return base && base->Is(RE::FormType::MovableStatic);
		}

		void RemoveFromWorld(RE::TESObjectREFR* a_ref)
		{
			if (!IsLooseItem(a_ref)) {
				if (a_ref) {
					SKSE::log::warn("Refused to remove {:08X}: not a loose item", a_ref->GetFormID());
				}
				return;
			}
			a_ref->Disable();
			// Only references created at runtime are deleted. Ones placed by a plugin are
			// just disabled: marking those deleted is what corrupts saves.
			if (a_ref->IsDynamicForm()) {
				a_ref->SetDelete(true);
			}
		}

		void ApplyTransform(RE::TESObjectREFR* a_ref, const Transform& a_t)
		{
			if (!IsMovableObject(a_ref)) {
				return;
			}
			// Where someone else says it rests is the new normal; don't report it back.
			g_baseline[a_ref->GetFormID()] = a_t.pos;
			g_lastSeen[a_ref->GetFormID()] = a_t.pos;
			constexpr float kToDegrees = 57.2957795f;
			// The script versions also move the physics body of an object that's already loaded.
			Papyrus::CallRefMethod(a_ref, "SetPosition", a_t.pos.x, a_t.pos.y, a_t.pos.z);
			Papyrus::CallRefMethod(a_ref, "SetAngle", a_t.angle.x * kToDegrees, a_t.angle.y * kToDegrees, a_t.angle.z * kToDegrees);
		}

		// ---- applying remote changes (game thread) ----

		#include "Motion.inl"

		bool SpawnCopy(std::uint64_t a_id, const std::vector<std::string_view>& a_f)
		{
			// DROP|id|plugin|itemHex|count|place(3 fields)|x|y|z|ax|ay|az
			const auto itemKey = std::format("{}|{}", a_f[2], a_f[3]);
			auto*      item = ItemCodec::DecodeBase(itemKey);
			std::int32_t count{ 1 };
			std::from_chars(a_f[4].data(), a_f[4].data() + a_f[4].size(), count);
			const auto t = ParseTransform(a_f, 8);
			auto*      player = RE::PlayerCharacter::GetSingleton();
			if (!item || !t || !player) {
				return false;
			}
			auto copy = player->PlaceObjectAtMe(item, false);
			if (!copy) {
				return false;
			}
			if (count > 1) {
				copy->extraList.SetCount(static_cast<std::uint16_t>(std::min(count, 65535)));
			}
			// Enchantment, improvement, custom name, poison...
			ItemCodec::ApplyExtras(itemKey, item, copy->extraList);
			// Positioned before its 3D loads, so it simply appears where it landed.
			copy->SetPosition(t->pos.x, t->pos.y, t->pos.z + 2.0f);
			copy->SetAngle(t->angle);

			std::scoped_lock lock(g_lock);
			g_items[a_id] = SharedItem{ copy->GetFormID(), false, itemKey, count,
				std::format("{}|{}|{}", a_f[5], a_f[6], a_f[7]) };
			g_byRef[copy->GetFormID()] = a_id;
			return true;
		}

		void HandleDrop(std::string_view a_payload)
		{
			const auto f = SplitFields(a_payload);
			if (f.size() < 14) {
				return;
			}
			const auto id = ParseID(f[1]);
			if (!id) {
				return;
			}
			{
				std::scoped_lock lock(g_lock);
				if (g_items.contains(*id)) {
					return;
				}
			}
			const auto place = std::format("{}|{}|{}", f[5], f[6], f[7]);
			if (place == OurPlace()) {
				SpawnCopy(*id, f);
			} else {
				std::scoped_lock lock(g_lock);
				g_pendingDrops[*id] = std::string(a_payload);
			}
		}

		void HandleTakeID(std::uint64_t a_id)
		{
			RE::FormID local = 0;
			{
				std::scoped_lock lock(g_lock);
				g_pendingDrops.erase(a_id);
				if (auto it = g_items.find(a_id); it != g_items.end()) {
					local = it->second.localRef;
					g_items.erase(it);
					g_byRef.erase(local);
				}
			}
			if (local) {
				RemoveFromWorld(RE::TESForm::LookupByID<RE::TESObjectREFR>(local));
			}
		}

		void HandleTake(const std::string& a_refKey)
		{
			{
				std::scoped_lock lock(g_lock);
				g_taken.insert(a_refKey);
				g_pendingMoves.erase(a_refKey);
			}
			const auto f = SplitFields(a_refKey);
			const auto key = f.size() >= 2 ? FormKey::Parse(f[0], f[1]) : std::nullopt;
			// Not loaded right now: removed when its area loads (see Tick).
			RemoveFromWorld(key ? key->Resolve<RE::TESObjectREFR>() : nullptr);
		}

		void HandleMove(const std::string& a_refKey, const Transform& a_t)
		{
			const auto f = SplitFields(a_refKey);
			const auto key = f.size() >= 2 ? FormKey::Parse(f[0], f[1]) : std::nullopt;
			auto*      ref = key ? key->Resolve<RE::TESObjectREFR>() : nullptr;
			if (ref && ref->Is3DLoaded()) {
				Settle(ref, a_t);
			} else {
				std::scoped_lock lock(g_lock);
				g_pendingMoves[a_refKey] = a_t;
			}
		}

		void HandleMoveID(std::uint64_t a_id, const Transform& a_t)
		{
			RE::FormID local = 0;
			{
				std::scoped_lock lock(g_lock);
				if (auto it = g_items.find(a_id); it != g_items.end()) {
					local = it->second.localRef;
				} else if (auto pending = g_pendingDrops.find(a_id); pending != g_pendingDrops.end()) {
					// Not spawned here yet: update where it should appear.
					auto f = SplitFields(pending->second);
					if (f.size() >= 14) {
						pending->second = std::format("DROP|{}|{}|{}|{}|{}|{}|{}|{}", f[1], f[2], f[3], f[4], f[5], f[6], f[7], Format(a_t));
					}
					return;
				}
			}
			if (auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(local)) {
				Settle(ref, a_t);
			}
		}

		void OnMessage(Net::Incoming&& a_in)
		{
			SKSE::GetTaskInterface()->AddTask([in = std::move(a_in), generation = Beta::epoch.load()]() {
				if (!State::inGame || generation != Beta::epoch || !Net::IsConnected() || !Settings::Get().syncItems) {
					return;
				}
				const std::string_view payload = in.payload;
				if (payload == "HELLO") {
					BroadcastSnapshot();
					return;
				}
				if (payload.starts_with("TAKES")) {
					std::size_t start = payload.find('\n');
					while (start != std::string_view::npos) {
						const auto end = payload.find('\n', start + 1);
						const auto line = payload.substr(start + 1, end == std::string_view::npos ? std::string_view::npos : end - start - 1);
						start = end;
						if (!line.empty()) {
							HandleTake(std::string(line));
						}
					}
					return;
				}
				const auto f = SplitFields(payload);
				if (f.empty()) {
					return;
				}
				if (f[0] != "HELLO") {
					SKSE::log::info("Item sync: received {}{}{}", f[0], f.size() >= 3 ? " " : "", f.size() >= 3 ? std::format("{}|{}", f[1], f[2]) : std::string{});
				}
				if (f[0] == "DROP") {
					HandleDrop(payload);
				} else if (f[0] == "TAKEID" && f.size() >= 2) {
					if (auto id = ParseID(f[1])) {
						HandleTakeID(*id);
					}
				} else if (f[0] == "TAKE" && f.size() >= 3) {
					HandleTake(std::format("{}|{}", f[1], f[2]));
				} else if (f[0] == "MOVE" && f.size() >= 9 && Settings::Get().syncMovedObjects) {
					if (auto t = ParseTransform(f, 3)) {
						HandleMove(std::format("{}|{}", f[1], f[2]), *t);
					}
				} else if (f[0] == "MOVEID" && f.size() >= 8 && Settings::Get().syncMovedObjects) {
					const auto id = ParseID(f[1]);
					if (auto t = ParseTransform(f, 2); id && t) {
						HandleMoveID(*id, *t);
					}
				}
			});
		}

		// ---- local events ----

		class EventSink final :
			public RE::BSTEventSink<RE::TESContainerChangedEvent>,
			public RE::BSTEventSink<RE::TESGrabReleaseEvent>,
			public RE::BSTEventSink<RE::TESActivateEvent>
		{
		public:
			static EventSink* Get()
			{
				static EventSink singleton;
				return &singleton;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::TESContainerChangedEvent* a_event, RE::BSTEventSource<RE::TESContainerChangedEvent>*) override
			{
				if (!a_event || !State::inGame || !Settings::Get().syncItems) {
					return RE::BSEventNotifyControl::kContinue;
				}
				// 0 means "the world": picked up from the ground, or dropped onto it.
				if (a_event->oldContainer == 0 && a_event->newContainer == kPlayerID) {
					OnPickUp(a_event->reference, a_event->baseObj);
				} else if (a_event->oldContainer == kPlayerID && a_event->newContainer == 0) {
					OnDrop(a_event->reference, a_event->baseObj, a_event->itemCount);
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::TESActivateEvent* a_event, RE::BSTEventSource<RE::TESActivateEvent>*) override
			{
				if (!a_event || !State::inGame || !Settings::Get().syncItems) {
					return RE::BSEventNotifyControl::kContinue;
				}
				auto* who = a_event->actionRef.get();
				auto* ref = a_event->objectActivated.get();
				if (!who || who->GetFormID() != kPlayerID || !ref || ref->IsDeleted()) {
					return RE::BSEventNotifyControl::kContinue;
				}
				auto* base = ref->GetBaseObject();
				if (!base || !base->IsInventoryObject()) {
					return RE::BSEventNotifyControl::kContinue;
				}
				Activated a;
				a.refID = ref->GetFormID();
				a.when = std::chrono::steady_clock::now();
				if (auto key = FormKey::From(ref)) {
					a.refKey = key->ToString();
				}
				std::scoped_lock lock(g_lock);
				g_activated[base->GetFormID()] = std::move(a);
				return RE::BSEventNotifyControl::kContinue;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::TESGrabReleaseEvent* a_event, RE::BSTEventSource<RE::TESGrabReleaseEvent>*) override
			{
				if (!a_event || !a_event->ref || !State::inGame || !Settings::Get().syncMovedObjects) {
					return RE::BSEventNotifyControl::kContinue;
				}
				auto* ref = a_event->ref.get();
				GrabMotion(ref, a_event->grabbed);
				if (a_event->grabbed) return RE::BSEventNotifyControl::kContinue;
				Settling s;
				s.ref = ref->CreateRefHandle();
				s.since = std::chrono::steady_clock::now();
				s.lastPos = ref->GetPosition();
				{
					std::scoped_lock lock(g_lock);
					if (auto it = g_byRef.find(ref->GetFormID()); it != g_byRef.end()) {
						s.id = it->second;
					}
				}
				if (!s.id) {
					auto key = FormKey::From(ref);
					if (!key) {
						return RE::BSEventNotifyControl::kContinue;
					}
					s.refKey = key->ToString();
				}
				std::scoped_lock lock(g_lock);
				g_settling.push_back(std::move(s));
				return RE::BSEventNotifyControl::kContinue;
			}

		private:
			EventSink() = default;

			static void OnPickUp(const RE::ObjectRefHandle& a_handle, RE::FormID a_base)
			{
				auto ref = a_handle.get();
				if (!ref) {
					// The world reference is already gone: use what we noted when it was activated.
					std::optional<Activated> noted;
					{
						std::scoped_lock lock(g_lock);
						if (auto it = g_activated.find(a_base); it != g_activated.end()) {
							if (std::chrono::steady_clock::now() - it->second.when < std::chrono::seconds(3)) {
								noted = it->second;
							}
							g_activated.erase(it);
						}
					}
					if (noted) {
						ShareTake(noted->refID, noted->refKey, RE::TESForm::LookupByID(a_base));
					}
					return;
				}
				{
					std::scoped_lock lock(g_lock);
					g_activated.erase(a_base);
				}
				auto* base = ref->GetBaseObject();
				if (!base || !base->IsInventoryObject()) {
					return;
				}
				auto key = FormKey::From(ref.get());
				ShareTake(ref->GetFormID(), key ? key->ToString() : std::string{}, base);
			}

			static void ShareTake(RE::FormID a_refID, const std::string& a_refKey, RE::TESForm* a_base)
			{
				std::optional<std::uint64_t> id;
				{
					std::scoped_lock lock(g_lock);
					if (auto it = g_byRef.find(a_refID); it != g_byRef.end()) {
						id = it->second;
						g_byRef.erase(it);
						g_items.erase(*id);
					}
				}
				if (id) {
					if (Net::Broadcast(kChannel, std::format("TAKEID|{}", *id))) {
						SKSE::log::info("Shared pickup of dropped item #{}", *id);
					}
					return;
				}
				// Runtime-created references (FF...) have no stable key to share.
				if (a_refKey.empty()) {
					return;
				}
				{
					std::scoped_lock lock(g_lock);
					g_taken.insert(a_refKey);
				}
				if (Net::Broadcast(kChannel, std::format("TAKE|{}", a_refKey))) {
					SKSE::log::info("Shared pickup of {} ({})", a_refKey, a_base ? FormName(a_base) : std::string{"?"});
				}
			}

			static void OnDrop(const RE::ObjectRefHandle& a_handle, RE::FormID a_base, std::int32_t a_count)
			{
				auto  ref = a_handle.get();
				auto* base = RE::TESForm::LookupByID<RE::TESBoundObject>(a_base);
				if (!ref || !base) {
					return;
				}
				auto itemKey = ItemCodec::Encode(base, &ref->extraList);
				if (itemKey.empty()) {
					SKSE::log::info("Not sharing drop of {}: can't be described", FormName(base));
					return;
				}
				const auto id = NewID();
				Settling   s;
				s.ref = a_handle;
				s.id = id;
				s.isDrop = true;
				std::string earlyPlace;
				if (EnabledMotion() && Net::IsConnected()) {
					earlyPlace = PlaceOf(ref.get());
					if (!earlyPlace.empty() && Net::Broadcast(kChannel, std::format("DROP|{}|{}|{}|{}|{}", id, itemKey, std::max(1,a_count), earlyPlace, Format(TransformOf(ref.get()))))) {
						s.isDrop = false;
						GrabMotion(ref.get(), false);
					}
				}
				s.since = std::chrono::steady_clock::now();
				s.lastPos = ref->GetPosition();
				std::scoped_lock lock(g_lock);
				g_items[id] = SharedItem{ ref->GetFormID(), true, std::move(itemKey), std::max(1, a_count), earlyPlace };
				g_byRef[ref->GetFormID()] = id;
				g_settling.push_back(std::move(s));
			}
		};

		// Drops and released objects are sent once they've stopped moving.
		void ProcessSettling()
		{
			std::vector<Settling> settling;
			{
				std::scoped_lock lock(g_lock);
				settling.swap(g_settling);
			}
			const auto            now = std::chrono::steady_clock::now();
			std::vector<Settling> keep;
			for (auto& s : settling) {
				auto ref = s.ref.get();
				if (!ref || ref->IsDeleted() || ref->IsDisabled()) {
					continue;  // picked back up before it landed
				}
				const auto pos = ref->GetPosition();
				const auto age = now - s.since;
				const bool still = pos.GetDistance(s.lastPos) < 2.0f;
				if (!((age >= kMinSettle && still) || age >= kMaxSettle)) {
					s.lastPos = pos;
					keep.push_back(std::move(s));
					continue;
				}

				const auto t = TransformOf(ref.get());
				if (s.isDrop && s.id) {
					SharedItem item;
					{
						std::scoped_lock lock(g_lock);
						auto it = g_items.find(*s.id);
						if (it == g_items.end()) {
							continue;
						}
						it->second.place = PlaceOf(ref.get());
						item = it->second;
					}
					if (item.place.empty()) {
						continue;
					}
					if (Net::Broadcast(kChannel, std::format("DROP|{}|{}|{}|{}|{}", *s.id, item.itemKey, item.count, item.place, Format(t)))) {
						SKSE::log::info("Shared drop of {} x{}", FormName(ref->GetBaseObject()), item.count);
					}
				} else if (s.id) {
					Net::Broadcast(kChannel, std::format("MOVEID|{}|{}", *s.id, Format(t)));
				} else if (!s.refKey.empty()) {
					if (Net::Broadcast(kChannel, std::format("MOVE|{}|{}", s.refKey, Format(t)))) {
						SKSE::log::info("Shared released object {}", s.refKey);
					}
				}
			}
			std::scoped_lock lock(g_lock);
			for (auto& s : keep) {
				g_settling.push_back(std::move(s));
			}
		}

		// Objects knocked around by fights, spells and shouts: once one comes to rest
		// somewhere new, the party member closest to it reports where it ended up.
		void ScanPhysics()
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* tes = RE::TES::GetSingleton();
			if (!player || !tes) {
				return;
			}
			const auto place = PlaceOf(player);
			if (place != g_scanPlace) {
				g_scanPlace = place;
				g_baseline.clear();
				g_lastSeen.clear();
			}
			if (place.empty()) {
				return;
			}

			std::vector<std::pair<RE::TESObjectREFR*, RE::NiPoint3>> settled;
			tes->ForEachReferenceInRange(player, kScanRadius, [&](RE::TESObjectREFR* a_ref) {
				if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted() || a_ref->As<RE::Actor>() || !a_ref->Is3DLoaded()) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				auto* base = a_ref->GetBaseObject();
				if (!base || !IsMovableObject(a_ref)) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
				const auto id = a_ref->GetFormID();
				const auto pos = a_ref->GetPosition();
				auto       baseline = g_baseline.find(id);
				if (baseline == g_baseline.end()) {
					g_baseline[id] = pos;
				} else if (pos.GetDistance(baseline->second) > kMovedDistance) {
					auto last = g_lastSeen.find(id);
					if (last != g_lastSeen.end() && pos.GetDistance(last->second) < kStillDistance) {
						settled.emplace_back(a_ref, pos);
						baseline->second = pos;
					}
				}
				g_lastSeen[id] = pos;
				return RE::BSContainer::ForEachResult::kContinue;
			});

			const auto ourPos = player->GetPosition();
			for (auto& [ref, pos] : settled) {
				// Everyone near it saw it move; only the closest one reports, so games don't disagree.
				const auto nearest = NameTags::NearestPeerDistance(place, pos);
				if (nearest && *nearest < ourPos.GetDistance(pos)) {
					continue;
				}
				const auto                   t = TransformOf(ref);
				std::optional<std::uint64_t> id;
				{
					std::scoped_lock lock(g_lock);
					if (auto it = g_byRef.find(ref->GetFormID()); it != g_byRef.end()) {
						id = it->second;
					}
				}
				if (id) {
					Net::Broadcast(kChannel, std::format("MOVEID|{}|{}", *id, Format(t)));
				} else if (auto key = FormKey::From(ref)) {
					if (Net::Broadcast(kChannel, std::format("MOVE|{}|{}", key->ToString(), Format(t)))) {
						SKSE::log::info("Shared knocked object {}", key->ToString());
					}
				}
			}
		}

		// Applies changes that were waiting for us to reach the right area.
		void ProcessPending()
		{
			const auto place = OurPlace();
			std::vector<std::pair<std::uint64_t, std::string>> drops;
			std::vector<std::string>                            takes;
			std::vector<std::pair<std::string, Transform>>      moves;
			{
				std::scoped_lock lock(g_lock);
				for (const auto& [id, payload] : g_pendingDrops) {
					const auto f = SplitFields(payload);
					if (f.size() >= 14 && std::format("{}|{}|{}", f[5], f[6], f[7]) == place) {
						drops.emplace_back(id, payload);
					}
				}
				takes.assign(g_taken.begin(), g_taken.end());
				moves.assign(g_pendingMoves.begin(), g_pendingMoves.end());
			}
			for (const auto& [id, payload] : drops) {
				{
					std::scoped_lock lock(g_lock);
					g_pendingDrops.erase(id);
				}
				SpawnCopy(id, SplitFields(payload));
			}
			for (const auto& text : takes) {
				const auto f = SplitFields(text);
				const auto key = f.size() >= 2 ? FormKey::Parse(f[0], f[1]) : std::nullopt;
				if (auto* ref = key ? key->Resolve<RE::TESObjectREFR>() : nullptr; ref && !ref->IsDeleted() && !ref->IsDisabled()) {
					RemoveFromWorld(ref);
				}
			}
			for (const auto& [text, t] : moves) {
				const auto f = SplitFields(text);
				const auto key = f.size() >= 2 ? FormKey::Parse(f[0], f[1]) : std::nullopt;
				if (auto* ref = key ? key->Resolve<RE::TESObjectREFR>() : nullptr; ref && ref->Is3DLoaded()) {
					ApplyTransform(ref, t);
					std::scoped_lock lock(g_lock);
					g_pendingMoves.erase(text);
				}
			}
		}
	}

	void ResetMotion() { moving.clear(); motionPlace.clear(); nextDiscovery = {}; }

	void Install()
	{
		Net::RegisterChannel(motionChannel, ReceiveMotion);
		Net::RegisterChannel(kChannel, &OnMessage);
		auto* holder = RE::ScriptEventSourceHolder::GetSingleton();
		holder->AddEventSink<RE::TESContainerChangedEvent>(EventSink::Get());
		holder->AddEventSink<RE::TESGrabReleaseEvent>(EventSink::Get());
		holder->AddEventSink<RE::TESActivateEvent>(EventSink::Get());
		SKSE::log::info("Item sync installed");
	}

	void OnGameReady()
	{
		g_baseline.clear();
		g_lastSeen.clear();
		g_scanPlace.clear();
		std::scoped_lock lock(g_lock);
		g_settling.clear();
	}

	void Tick()
	{
		MotionTick();
		if (!State::inGame || !Settings::Get().syncItems) {
			return;
		}
		static std::chrono::steady_clock::time_point last{};
		const auto                                   now = std::chrono::steady_clock::now();
		if (now - last < kTickInterval) {
			return;
		}
		last = now;
		ProcessSettling();

		static int counter = 0;
		++counter;
		if (Settings::Get().syncMovedObjects && counter % 2 == 0) {
			ScanPhysics();  // once a second
		}
		// Pending work only needs checking every couple of seconds.
		if (counter % 4 == 0) {
			ProcessPending();
		}
	}

	void SendHello()
	{
		if (Settings::Get().syncItems && Settings::Get().catchUpOnJoin) {
			Net::Broadcast(kChannel, "HELLO");
		}
	}

	void BroadcastSnapshot()
	{
		if (!State::inGame || !Settings::Get().syncItems || !Settings::Get().catchUpOnJoin) {
			return;
		}
		static std::chrono::steady_clock::time_point last{};
		const auto                                   now = std::chrono::steady_clock::now();
		if (last != std::chrono::steady_clock::time_point{} && now - last < std::chrono::seconds(5)) {
			return;
		}
		last = now;

		std::vector<std::string> messages;
		std::string              takes = "TAKES";
		{
			std::scoped_lock lock(g_lock);
			// Items we dropped that are still lying where they landed.
			for (const auto& [id, item] : g_items) {
				if (!item.dropper || item.place.empty()) {
					continue;
				}
				auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(item.localRef);
				if (!ref || ref->IsDeleted() || ref->IsDisabled()) {
					continue;
				}
				messages.push_back(std::format("DROP|{}|{}|{}|{}|{}", id, item.itemKey, item.count, item.place, Format(TransformOf(ref))));
			}
			for (const auto& key : g_taken) {
				if (takes.size() + key.size() > 20 * 1024) {
					messages.push_back(takes);
					takes = "TAKES";
				}
				takes += "\n" + key;
			}
		}
		if (takes.size() > 5) {
			messages.push_back(takes);
		}
		for (const auto& message : messages) {
			Net::Broadcast(kChannel, message);
		}
	}

	void Save(SKSE::SerializationInterface* a_intfc)
	{
		std::map<std::uint64_t, SharedItem>  items;
		std::set<std::string>                taken;
		std::map<std::uint64_t, std::string> pending;
		{
			std::scoped_lock lock(g_lock);
			items = g_items;
			taken = g_taken;
			pending = g_pendingDrops;
		}
		if (!a_intfc->OpenRecord(kRecordType, kRecordVersion)) {
			return;
		}
		const auto writeString = [&](const std::string& a_text) {
			const auto len = static_cast<std::uint16_t>(std::min<std::size_t>(a_text.size(), 65535));
			a_intfc->WriteRecordData(len);
			a_intfc->WriteRecordData(a_text.data(), len);
		};
		a_intfc->WriteRecordData(static_cast<std::uint32_t>(items.size()));
		for (const auto& [id, item] : items) {
			a_intfc->WriteRecordData(id);
			a_intfc->WriteRecordData(item.localRef);
			a_intfc->WriteRecordData(static_cast<std::uint8_t>(item.dropper ? 1 : 0));
			writeString(item.itemKey);
			a_intfc->WriteRecordData(item.count);
			writeString(item.place);
		}
		a_intfc->WriteRecordData(static_cast<std::uint32_t>(taken.size()));
		for (const auto& key : taken) {
			writeString(key);
		}
		a_intfc->WriteRecordData(static_cast<std::uint32_t>(pending.size()));
		for (const auto& [id, payload] : pending) {
			a_intfc->WriteRecordData(id);
			writeString(payload);
		}
	}

	void Load(SKSE::SerializationInterface* a_intfc, std::uint32_t a_version)
	{
		if (a_version != kRecordVersion) {
			return;
		}
		const auto readString = [&]() {
			std::uint16_t len{};
			a_intfc->ReadRecordData(len);
			std::string text(len, '\0');
			a_intfc->ReadRecordData(text.data(), len);
			return text;
		};
		std::map<std::uint64_t, SharedItem>  items;
		std::map<RE::FormID, std::uint64_t>  byRef;
		std::set<std::string>                taken;
		std::map<std::uint64_t, std::string> pending;

		std::uint32_t count{};
		a_intfc->ReadRecordData(count);
		for (std::uint32_t i = 0; i < count; ++i) {
			std::uint64_t id{};
			SharedItem    item;
			std::uint8_t  dropper{};
			a_intfc->ReadRecordData(id);
			a_intfc->ReadRecordData(item.localRef);
			a_intfc->ReadRecordData(dropper);
			item.dropper = dropper != 0;
			item.itemKey = readString();
			a_intfc->ReadRecordData(item.count);
			item.place = readString();
			RE::FormID resolved{};
			if (a_intfc->ResolveFormID(item.localRef, resolved)) {
				item.localRef = resolved;
				byRef[resolved] = id;
				items[id] = std::move(item);
			}
		}
		a_intfc->ReadRecordData(count);
		for (std::uint32_t i = 0; i < count; ++i) {
			taken.insert(readString());
		}
		a_intfc->ReadRecordData(count);
		for (std::uint32_t i = 0; i < count; ++i) {
			std::uint64_t id{};
			a_intfc->ReadRecordData(id);
			pending[id] = readString();
		}

		std::scoped_lock lock(g_lock);
		g_items = std::move(items);
		g_byRef = std::move(byRef);
		g_taken = std::move(taken);
		g_pendingDrops = std::move(pending);
	}

	void Revert()
	{
		std::scoped_lock lock(g_lock);
		g_items.clear();
		g_byRef.clear();
		g_taken.clear();
		g_pendingDrops.clear();
		g_pendingMoves.clear();
		g_settling.clear();
	}
}
