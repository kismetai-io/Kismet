using System.IO;
using UnrealBuildTool;

public class RuntimeHost : ModuleRules
{
	public RuntimeHost(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		PrivateDependencyModuleNames.AddRange(new string[] { "Core", "CoreUObject", "Engine", "Json", "Projects", "KismetAIRuntime" });
		string Runtime = Path.Combine(ModuleDirectory, "..", "..", "Plugins", "KismetAI", "Source", "KismetAIRuntime", "Private");
		PrivateIncludePaths.Add(Path.Combine(ModuleDirectory, "..", "..", ".."));
		PrivateIncludePaths.Add(Runtime);
		PrivateIncludePaths.Add(Path.Combine(Runtime, "Tests"));
	}
}
