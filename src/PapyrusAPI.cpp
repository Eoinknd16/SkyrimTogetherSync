#include "PapyrusAPI.h"

#include "Net.h"
#include "Settings.h"

namespace TS::PapyrusAPI
{
	namespace
	{
		// "Everyone (merge)", then us, then everyone else heard from recently, and the
		// current owner even if they're offline, so the menu can always show it.
		std::vector<RE::BSFixedString> GetHouseOwnerOptions(RE::StaticFunctionTag*)
		{
			std::vector<std::string> names{ kEveryone };
			const auto               add = [&](const std::string& a_name) {
                if (!a_name.empty() && std::ranges::find(names, a_name) == names.end()) {
                    names.push_back(a_name);
                }
			};
			add(Net::OwnName());
			for (const auto& name : Net::PartyNames()) {
				add(name);
			}
			add(Settings::Get().houseOwner);

			std::vector<RE::BSFixedString> result;
			for (const auto& name : names) {
				result.emplace_back(name);
			}
			return result;
		}

		bool RegisterFunctions(RE::BSScript::IVirtualMachine* a_vm)
		{
			a_vm->RegisterFunction("GetHouseOwnerOptions", "TogetherSync_Native", GetHouseOwnerOptions);
			return true;
		}
	}

	void Register()
	{
		if (!SKSE::GetPapyrusInterface()->Register(RegisterFunctions)) {
			SKSE::log::error("Could not register script functions; the menu's house owner list will be empty");
		}
	}
}
