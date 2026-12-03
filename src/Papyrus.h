#pragma once

namespace TS::Papyrus
{
	// Calls an ObjectReference script function (e.g. AddToMap, Lock) on a reference,
	// exactly as a quest script would, so the game handles saving and side effects.
	// Game thread only. Returns false if the call could not be queued.
	template <class... Args>
	bool CallRefMethod(RE::TESObjectREFR* a_ref, std::string_view a_function, Args... a_args)
	{
		auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
		if (!vm || !a_ref) {
			return false;
		}
		auto* policy = vm->GetObjectHandlePolicy1();
		if (!policy) {
			return false;
		}
		const auto handle = policy->GetHandleForObject(RE::TESObjectREFR::FORMTYPE, a_ref);
		if (handle == policy->EmptyHandle()) {
			return false;
		}
		RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> callback;
		auto* args = RE::MakeFunctionArguments(std::move(a_args)...);
		return vm->DispatchMethodCall(handle, RE::BSFixedString("ObjectReference"), RE::BSFixedString(a_function), args, callback);
	}
}

namespace TS::Papyrus
{
	// Calls a global script function such as Game.TeachWord. Game thread only.
	template <class... Args>
	bool CallGlobal(std::string_view a_class, std::string_view a_function, Args... a_args)
	{
		auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
		if (!vm) {
			return false;
		}
		RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> callback;
		auto* args = RE::MakeFunctionArguments(std::move(a_args)...);
		return vm->DispatchStaticCall(RE::BSFixedString(a_class), RE::BSFixedString(a_function), args, callback);
	}
}
