Scriptname TogetherSync_MCM extends MCM_ConfigBase
{TogetherSync's page in Mod Configuration. The controls are defined in
MCM/Config/TogetherSync/config.json; this script only fills the house owner list
with the current party, which can't be known in advance.}

Event OnConfigOpen()
	RefreshHouseOwners()
EndEvent

Event OnPageSelect(string a_page)
	RefreshHouseOwners()
EndEvent

Function RefreshHouseOwners()
	string[] options = TogetherSync_Native.GetHouseOwnerOptions()
	SetMenuOptions("sOwner:Houses", options, options)
EndFunction
