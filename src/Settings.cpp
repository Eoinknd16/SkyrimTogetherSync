#include "Settings.h"

namespace TS
{
	namespace
	{
		std::filesystem::path IniPath()
		{
			// Data/SKSE/Plugins/TogetherSync.ini, next to this DLL.
			wchar_t buffer[MAX_PATH]{};
			HMODULE self = nullptr;
			GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&IniPath),
				&self);
			GetModuleFileNameW(self, buffer, MAX_PATH);
			return std::filesystem::path(buffer).replace_extension(L".ini");
		}

		bool ReadBool(const std::wstring& a_path, const wchar_t* a_section, const wchar_t* a_key, bool a_default)
		{
			return GetPrivateProfileIntW(a_section, a_key, a_default ? 1 : 0, a_path.c_str()) != 0;
		}

		std::string ReadString(const std::wstring& a_path, const wchar_t* a_section, const wchar_t* a_key)
		{
			wchar_t buffer[8192]{};
			GetPrivateProfileStringW(a_section, a_key, L"", buffer, static_cast<DWORD>(std::size(buffer)), a_path.c_str());
			const int len = WideCharToMultiByte(CP_UTF8, 0, buffer, -1, nullptr, 0, nullptr, nullptr);
			std::string out(len > 0 ? len - 1 : 0, '\0');
			if (len > 1) {
				WideCharToMultiByte(CP_UTF8, 0, buffer, -1, out.data(), len, nullptr, nullptr);
			}
			return out;
		}

		std::unordered_set<std::string> ReadList(const std::wstring& a_path, const wchar_t* a_section, const wchar_t* a_key)
		{
			std::unordered_set<std::string> result;
			std::string                     item;
			for (const char c : ReadString(a_path, a_section, a_key) + ",") {
				if (c == ',' || c == ';') {
					if (!item.empty()) {
						result.insert(item);
					}
					item.clear();
				} else if (!std::isspace(static_cast<unsigned char>(c))) {
					item.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
				}
			}
			return result;
		}
	}

	void Settings::Load()
	{
		const auto path = IniPath().wstring();
		if (!std::filesystem::exists(path)) {
			SKSE::log::warn("Settings file {} not found, using defaults", IniPath().string());
		}

		syncQuests = ReadBool(path, L"General", L"bSyncQuests", syncQuests);
		syncQuestStarts = ReadBool(path, L"General", L"bSyncQuestStarts", syncQuestStarts);
		syncKeys = ReadBool(path, L"General", L"bSyncKeys", syncKeys);
		catchUpOnJoin = ReadBool(path, L"General", L"bCatchUpOnJoin", catchUpOnJoin);
		showNotifications = ReadBool(path, L"General", L"bShowNotifications", showNotifications);
		syncMapMarkers = ReadBool(path, L"General", L"bSyncMapMarkers", syncMapMarkers);
		syncLocks = ReadBool(path, L"General", L"bSyncLocks", syncLocks);
		syncAlchemy = ReadBool(path, L"General", L"bSyncAlchemy", syncAlchemy);
		syncWords = ReadBool(path, L"General", L"bSyncWordsOfPower", syncWords);
		syncHouses = ReadBool(path, L"General", L"bShareHouses", syncHouses);
		syncItems = ReadBool(path, L"WorldItems", L"bSyncPickupsAndDrops", syncItems);
		syncMovedObjects = ReadBool(path, L"WorldItems", L"bSyncMovedObjects", syncMovedObjects);

		newsFeed = ReadBool(path, L"NewsFeed", L"bEnabled", newsFeed);
		newsLevels = ReadBool(path, L"NewsFeed", L"bLevels", newsLevels);
		newsSpells = ReadBool(path, L"NewsFeed", L"bSpells", newsSpells);
		newsLocations = ReadBool(path, L"NewsFeed", L"bLocations", newsLocations);
		newsCleared = ReadBool(path, L"NewsFeed", L"bCleared", newsCleared);

		nameTags = ReadBool(path, L"NameTags", L"bEnabled", nameTags);
		nameTagDistance = ReadBool(path, L"NameTags", L"bShowDistance", nameTagDistance);
		nameTagMaxMeters = static_cast<float>(GetPrivateProfileIntW(L"NameTags", L"iMaxDistanceMeters", static_cast<int>(nameTagMaxMeters), path.c_str()));
		partyChest = ReadBool(path, L"PartyChest", L"bEnabled", partyChest);
		partyChestKey = static_cast<int>(GetPrivateProfileIntW(L"PartyChest", L"iHotkey", partyChestKey, path.c_str()));
		nameTagFontSize = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"NameTags", L"iFontSize", nameTagFontSize, path.c_str())), 10, 48);

		allowLowerStages = ReadBool(path, L"Quests", L"bAllowLowerStages", allowLowerStages);
		includeMiscQuests = ReadBool(path, L"Quests", L"bIncludeMiscQuests", includeMiscQuests);
		questBlocklist = ReadList(path, L"Quests", L"sBlocklist");

		keyBlocklist = ReadList(path, L"Keys", L"sBlocklist");

		SKSE::log::info(
			"Settings: quests={} questStarts={} keys={} catchUp={} notify={} lowerStages={} misc={} questBlock={} keyBlock={}",
			syncQuests, syncQuestStarts, syncKeys, catchUpOnJoin, showNotifications,
			allowLowerStages, includeMiscQuests, questBlocklist.size(), keyBlocklist.size());
		SKSE::log::info(
			"Settings: words={} houses={} map={} locks={} alchemy={} news={} (levels={} spells={} locations={} cleared={})",
			syncWords, syncHouses, syncMapMarkers, syncLocks, syncAlchemy, newsFeed, newsLevels, newsSpells, newsLocations, newsCleared);
		SKSE::log::info("Settings: nameTags={} distance={} maxMeters={} fontSize={}", nameTags, nameTagDistance, nameTagMaxMeters, nameTagFontSize);
		SKSE::log::info("Settings: partyChest={} hotkey={}", partyChest, partyChestKey);
		SKSE::log::info("Settings: items={} movedObjects={}", syncItems, syncMovedObjects);
	}
}
