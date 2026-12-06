Scriptname MCM_ConfigBase extends SKI_ConfigBase
{Compile-time stand-in for MCM Helper's MCM_ConfigBase (only what TogetherSync uses). Not shipped.}

Event OnSettingChange(string a_ID)
EndEvent

Event OnPageSelect(string a_page)
EndEvent

Function RefreshMenu() native
Function SetMenuOptions(string a_ID, string[] a_options, string[] a_shortNames = None) native
