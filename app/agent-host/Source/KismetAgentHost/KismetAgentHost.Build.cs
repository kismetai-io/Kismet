using UnrealBuildTool;

public class KismetAgentHost : ModuleRules
{
	public KismetAgentHost(ReadOnlyTargetRules Target) : base(Target)
	{
		PublicIncludePathModuleNames.Add("Launch");
		PrivateDependencyModuleNames.AddRange(new string[] { "Core", "CoreUObject", "Json", "Projects", "KismetAIRuntime" });
	}
}
