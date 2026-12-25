#pragma once

namespace TS
{
	// The house-owner menu option meaning "no owner: everyone's houses merge".
	inline constexpr char kEveryone[] = "Everyone (merge)";

	struct Settings
	{
		bool liveMotion{ true };
		bool dialogue{ true };
		bool diagnostics{ true };
		bool seats{ true };
		bool corpses{ true };
		bool recovery{ false };
		bool destruction{ false };
		bool interactions{ false };
		bool objectives{ false };
		bool nativeFirst{ true };
		std::unordered_set<std::string> questAllowlist;
		std::unordered_set<std::string> recoveryRefs;
		std::unordered_set<std::string> activators, breakables;
		// [General]
		bool syncQuests{ true };
		bool syncQuestStarts{ true };
		bool syncKeys{ true };
		bool catchUpOnJoin{ true };
		bool showNotifications{ true };
		bool syncMapMarkers{ true };
		bool syncLocks{ true };
		bool syncAlchemy{ true };
		bool syncWords{ true };
		bool syncHouses{ true };
		bool syncItems{ true };
		bool syncMovedObjects{ true };
		bool sharedWaiting{ true };   // the Wait key asks the whole party, then everyone waits together

		// [NewsFeed]
		bool newsFeed{ true };
		bool newsLevels{ false };  // Skyrim Together already announces level-ups
		bool newsSpells{ true };
		bool newsLocations{ true };
		bool newsCleared{ true };

		// [NameTags]
		bool  nameTags{ true };
		bool  nameTagDistance{ true };
		float nameTagMaxMeters{ 0.0f };  // 0 = unlimited
		int   nameTagFontSize{ 20 };

		// [PartyHUD]
		bool partyHud{ true };
		int  partyHudFontSize{ 16 };

		// [Pings]
		bool pings{ true };
		int  pingKey{ 0x42 };  // F8

		// [Houses]
		// Whose houses everyone's houses copy. Empty = everyone's houses merge.
		std::string  houseOwner;
		std::int64_t houseOwnerChanged{ 0 };  // when it was last chosen (unix seconds), newest wins

		// [PartyChest] (your own chest; personal since 0.12)
		bool partyChest{ true };
		int  partyChestKey{ 0x41 };  // F7 (DirectInput scan code)

		// [Quests]
		// When false, a remote stage lower than our current stage is ignored, so a late
		// or out-of-order message can't roll a quest backwards.
		bool allowLowerStages{ false };
		// Quests of type "None" are hidden system/radiant controller quests. They start
		// and stop constantly and must never be forced on other players.
		bool includeMiscQuests{ true };
		// Editor IDs that are never sent or applied (lower-case).
		std::unordered_set<std::string> questBlocklist;

		// [Keys]
		// Editor IDs of keys that are never shared (lower-case).
		std::unordered_set<std::string> keyBlocklist;

		static Settings& Get() noexcept
		{
			static Settings singleton;
			return singleton;
		}

		// Reads every settings file (see Settings.cpp for the order).
		void Load();
		// Reloads if any settings file changed on disk (e.g. from the Esc menu). Returns true if so.
		bool ReloadIfChanged();
		// Writes one value to the menu's user settings file (Data/MCM/Settings/TogetherSync.ini).
		static void WriteUser(const wchar_t* a_section, const wchar_t* a_key, const std::string& a_value);
		static std::filesystem::path UserFile();
	};
}
