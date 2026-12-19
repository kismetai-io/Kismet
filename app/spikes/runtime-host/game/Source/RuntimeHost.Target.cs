using UnrealBuildTool;

public class RuntimeHostTarget : TargetRules
{
	public RuntimeHostTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Game;
		DefaultBuildSettings = BuildSettingsVersion.Latest;
		IncludeOrderVersion = EngineIncludeOrderVersion.Latest;
		ExtraModuleNames.Add("RuntimeHost");
	}
}
