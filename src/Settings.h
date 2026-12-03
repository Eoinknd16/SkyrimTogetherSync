#pragma once

namespace TS
{
	struct Settings
	{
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

		// [PartyChest]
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

		void Load();
	};
}
