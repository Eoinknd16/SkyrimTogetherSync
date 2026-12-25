#include "Serialization.h"

#include "ItemCodec.h"

#include "HouseSync.h"
#include "ItemSync.h"
#include "PartyChest.h"
#include "WaitSync.h"

namespace TS::Serialization
{
	namespace
	{
		void OnSave(SKSE::SerializationInterface* a_intfc)
		{
			PartyChest::Save(a_intfc);
			HouseSync::Save(a_intfc);
			ItemSync::Save(a_intfc);
			WaitSync::Save(a_intfc);
		}

		void OnLoad(SKSE::SerializationInterface* a_intfc)
		{
			std::uint32_t type{}, version{}, length{};
			while (a_intfc->GetNextRecordInfo(type, version, length)) {
				switch (type) {
				case PartyChest::kRecordType:
					PartyChest::Load(a_intfc, version);
					break;
				case HouseSync::kRecordType:
					HouseSync::Load(a_intfc, version);
					break;
				case ItemSync::kRecordType:
					ItemSync::Load(a_intfc, version);
					break;
				case WaitSync::kRecordType:
					WaitSync::Load(a_intfc, version);
					break;
				default:
					SKSE::log::warn("Unknown save record {:08X}", type);
					break;
				}
			}
		}

		void OnRevert(SKSE::SerializationInterface*)
		{
			ItemCodec::Reset();
			PartyChest::Revert();
			HouseSync::Revert();
			ItemSync::Revert();
			WaitSync::Revert();
		}
	}

	void Register()
	{
		auto* serialization = SKSE::GetSerializationInterface();
		serialization->SetUniqueID('TSYN');
		serialization->SetSaveCallback(OnSave);
		serialization->SetLoadCallback(OnLoad);
		serialization->SetRevertCallback(OnRevert);
	}
}
