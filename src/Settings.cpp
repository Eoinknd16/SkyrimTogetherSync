#include "Settings.h"

namespace TS
{
	namespace
	{
		std::filesystem::path DllPath()
		{
			wchar_t buffer[MAX_PATH]{};
			HMODULE self = nullptr;
			GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&DllPath),
				&self);
			GetModuleFileNameW(self, buffer, MAX_PATH);
			return std::filesystem::path(buffer);
		}

		// Data/SKSE/Plugins/TogetherSync.dll -> Data
		std::filesystem::path DataDir()
		{
			return DllPath().parent_path().parent_path().parent_path();
		}

		// Read in this order; each file only overrides the keys it actually contains.
		std::vector<std::filesystem::path> SettingsFiles()
		{
			return {
				DataDir() / L"MCM" / L"Config" / L"TogetherSync" / L"settings.ini",  // defaults (shipped)
				DllPath().replace_extension(L".ini"),                              // SKSE/Plugins/TogetherSync.ini from 0.1-0.9, if still there
				Settings::UserFile(),                                              // changes made in the Esc menu
			};
		}

		constexpr wchar_t kMissing[] = L"\x01";

		std::optional<std::string> ReadRaw(const std::wstring& a_path, const wchar_t* a_section, const wchar_t* a_key)
		{
			wchar_t buffer[8192]{};
			GetPrivateProfileStringW(a_section, a_key, kMissing, buffer, static_cast<DWORD>(std::size(buffer)), a_path.c_str());
			if (std::wstring_view(buffer) == kMissing) {
				return std::nullopt;
			}
			const int   len = WideCharToMultiByte(CP_UTF8, 0, buffer, -1, nullptr, 0, nullptr, nullptr);
			std::string out(len > 0 ? len - 1 : 0, '\0');
			if (len > 1) {
				WideCharToMultiByte(CP_UTF8, 0, buffer, -1, out.data(), len, nullptr, nullptr);
			}
			// Strip trailing comments/whitespace ("1 ; comment").
			if (const auto semi = out.find(';'); semi != std::string::npos) {
				out.erase(semi);
			}
			while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back()))) {
				out.pop_back();
			}
			return out;
		}

		void Read(const std::wstring& a_path, const wchar_t* a_section, const wchar_t* a_key, bool& a_value)
		{
			if (auto raw = ReadRaw(a_path, a_section, a_key)) {
				a_value = !raw->empty() && raw != "0" && raw != "false";
			}
		}

		void Read(const std::wstring& a_path, const wchar_t* a_section, const wchar_t* a_key, int& a_value)
		{
			if (auto raw = ReadRaw(a_path, a_section, a_key)) {
				int v{};
				if (std::from_chars(raw->data(), raw->data() + raw->size(), v).ec == std::errc{}) {
					a_value = v;
				}
			}
		}

		void Read(const std::wstring& a_path, const wchar_t* a_section, const wchar_t* a_key, std::int64_t& a_value)
		{
			if (auto raw = ReadRaw(a_path, a_section, a_key)) {
				std::int64_t v{};
				if (std::from_chars(raw->data(), raw->data() + raw->size(), v).ec == std::errc{}) {
					a_value = v;
				}
			}
		}

		void Read(const std::wstring& a_path, const wchar_t* a_section, const wchar_t* a_key, std::string& a_value)
		{
			if (auto raw = ReadRaw(a_path, a_section, a_key)) {
				a_value = *raw;
			}
		}

		void Read(const std::wstring& a_path, const wchar_t* a_section, const wchar_t* a_key, std::unordered_set<std::string>& a_value)
		{
			auto raw = ReadRaw(a_path, a_section, a_key);
			if (!raw) {
				return;
			}
			a_value.clear();
			std::string item;
			for (const char c : *raw + ",") {
				if (c == ',') {
					if (!item.empty()) {
						const auto first = item.find_first_not_of(" \t");
						if (first != std::string::npos) a_value.insert(item.substr(first, item.find_last_not_of(" \t") - first + 1));
					}
					item.clear();
				} else {
					item.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
				}
			}
		}

		std::map<std::filesystem::path, std::filesystem::file_time_type> g_fileTimes;

		std::map<std::filesystem::path, std::filesystem::file_time_type> CurrentFileTimes()
		{
			std::map<std::filesystem::path, std::filesystem::file_time_type> times;
			for (const auto& file : SettingsFiles()) {
				std::error_code ec;
				const auto      time = std::filesystem::last_write_time(file, ec);
				times[file] = ec ? std::filesystem::file_time_type{} : time;
			}
			return times;
		}
	}

	std::filesystem::path Settings::UserFile()
	{
		return DataDir() / L"MCM" / L"Settings" / L"TogetherSync.ini";
	}

	void Settings::Load()
	{
		Settings fresh;  // start from built-in defaults so removed keys fall back properly
		for (const auto& file : SettingsFiles()) {
			if (!std::filesystem::exists(file)) {
				continue;
			}
			const auto p = file.wstring();
			Read(p, L"Beta", L"bLiveMotion", fresh.liveMotion);
			Read(p, L"Beta", L"bDialogue", fresh.dialogue);
			Read(p, L"Beta", L"bDiagnostics", fresh.diagnostics);
			Read(p, L"Beta", L"bActorSource", fresh.actorSource);
			Read(p, L"Beta", L"bSeats", fresh.seats);
			Read(p, L"Beta", L"bCorpses", fresh.corpses);
			Read(p, L"Beta", L"bRecovery", fresh.recovery);
			Read(p, L"Beta", L"bDestruction", fresh.destruction);
			Read(p, L"Beta", L"sBreakables", fresh.breakables);
			Read(p, L"Beta", L"bInteractions", fresh.interactions);
			Read(p, L"Beta", L"bObjectives", fresh.objectives);
			Read(p, L"Beta", L"bNativeFirst", fresh.nativeFirst);
			Read(p, L"Beta", L"sQuestAllowlist", fresh.questAllowlist);
			Read(p, L"Beta", L"sRecoveryRefs", fresh.recoveryRefs);
			Read(p, L"Beta", L"sActivators", fresh.activators);
			Read(p, L"Beta", L"sActorSourceName", fresh.actorSourceName);
			Read(p, L"General", L"bSyncQuests", fresh.syncQuests);
			Read(p, L"General", L"bSyncQuestStarts", fresh.syncQuestStarts);
			Read(p, L"General", L"bSyncKeys", fresh.syncKeys);
			Read(p, L"General", L"bCatchUpOnJoin", fresh.catchUpOnJoin);
			Read(p, L"General", L"bShowNotifications", fresh.showNotifications);
			Read(p, L"General", L"bSyncMapMarkers", fresh.syncMapMarkers);
			Read(p, L"General", L"bSyncLocks", fresh.syncLocks);
			Read(p, L"General", L"bSyncAlchemy", fresh.syncAlchemy);
			Read(p, L"General", L"bSyncWordsOfPower", fresh.syncWords);
			Read(p, L"General", L"bShareHouses", fresh.syncHouses);

			Read(p, L"Houses", L"sOwner", fresh.houseOwner);
			Read(p, L"Houses", L"iOwnerChanged", fresh.houseOwnerChanged);

			Read(p, L"WorldItems", L"bSyncPickupsAndDrops", fresh.syncItems);
			Read(p, L"WorldItems", L"bSyncMovedObjects", fresh.syncMovedObjects);

			Read(p, L"NewsFeed", L"bEnabled", fresh.newsFeed);
			Read(p, L"NewsFeed", L"bLevels", fresh.newsLevels);
			Read(p, L"NewsFeed", L"bSpells", fresh.newsSpells);
			Read(p, L"NewsFeed", L"bLocations", fresh.newsLocations);
			Read(p, L"NewsFeed", L"bCleared", fresh.newsCleared);

			Read(p, L"NameTags", L"bEnabled", fresh.nameTags);
			Read(p, L"NameTags", L"bShowDistance", fresh.nameTagDistance);
			int maxMeters = static_cast<int>(fresh.nameTagMaxMeters);
			Read(p, L"NameTags", L"iMaxDistanceMeters", maxMeters);
			fresh.nameTagMaxMeters = static_cast<float>(std::max(0, maxMeters));
			Read(p, L"NameTags", L"iFontSize", fresh.nameTagFontSize);

			Read(p, L"PartyHUD", L"bEnabled", fresh.partyHud);
			Read(p, L"PartyHUD", L"iFontSize", fresh.partyHudFontSize);

			Read(p, L"Pings", L"bEnabled", fresh.pings);
			Read(p, L"Pings", L"iHotkey", fresh.pingKey);

			Read(p, L"PartyChest", L"bEnabled", fresh.partyChest);
			Read(p, L"PartyChest", L"iHotkey", fresh.partyChestKey);

			Read(p, L"Quests", L"bAllowLowerStages", fresh.allowLowerStages);
			Read(p, L"Quests", L"bIncludeMiscQuests", fresh.includeMiscQuests);
			Read(p, L"Quests", L"sBlocklist", fresh.questBlocklist);

			Read(p, L"Keys", L"sBlocklist", fresh.keyBlocklist);
		}
		if (fresh.houseOwner == kEveryone) {
			fresh.houseOwner.clear();
		}
		fresh.nameTagFontSize = std::clamp(fresh.nameTagFontSize, 10, 48);
		fresh.partyHudFontSize = std::clamp(fresh.partyHudFontSize, 10, 48);

		*this = std::move(fresh);
		g_fileTimes = CurrentFileTimes();

		SKSE::log::info(
			"Settings: quests={} questStarts={} keys={} catchUp={} notify={} lowerStages={} misc={} questBlock={} keyBlock={}",
			syncQuests, syncQuestStarts, syncKeys, catchUpOnJoin, showNotifications,
			allowLowerStages, includeMiscQuests, questBlocklist.size(), keyBlocklist.size());
		SKSE::log::info(
			"Settings: words={} houses={} houseOwner='{}' map={} locks={} alchemy={} news={} (levels={} spells={} locations={} cleared={})",
			syncWords, syncHouses, houseOwner, syncMapMarkers, syncLocks, syncAlchemy, newsFeed, newsLevels, newsSpells, newsLocations, newsCleared);
		SKSE::log::info("Settings: nameTags={} distance={} maxMeters={} fontSize={} partyHud={} pings={} pingKey={}",
			nameTags, nameTagDistance, nameTagMaxMeters, nameTagFontSize, partyHud, pings, pingKey);
		SKSE::log::info("Settings: chest={} hotkey={} items={} movedObjects={}", partyChest, partyChestKey,
			syncItems, syncMovedObjects);
	}

	bool Settings::ReloadIfChanged()
	{
		if (CurrentFileTimes() == g_fileTimes) {
			return false;
		}
		Load();
		return true;
	}

	void Settings::WriteUser(const wchar_t* a_section, const wchar_t* a_key, const std::string& a_value)
	{
		const auto file = UserFile();
		std::error_code ec;
		std::filesystem::create_directories(file.parent_path(), ec);
		const int    len = MultiByteToWideChar(CP_UTF8, 0, a_value.c_str(), -1, nullptr, 0);
		std::wstring wide(len > 0 ? len - 1 : 0, L'\0');
		if (len > 1) {
			MultiByteToWideChar(CP_UTF8, 0, a_value.c_str(), -1, wide.data(), len);
		}
		WritePrivateProfileStringW(a_section, a_key, wide.c_str(), file.wstring().c_str());
	}
}
