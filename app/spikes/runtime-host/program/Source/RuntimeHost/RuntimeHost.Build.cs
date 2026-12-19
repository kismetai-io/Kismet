using System.IO;
using UnrealBuildTool;

public class RuntimeHost : ModuleRules
{
	public RuntimeHost(ReadOnlyTargetRules Target) : base(Target)
	{
		PublicIncludePathModuleNames.Add("Launch");
		PrivateDependencyModuleNames.AddRange(new string[] { "Core", "CoreUObject", "Json", "Projects", "KismetAIRuntime" });
		PrivateIncludePaths.Add(Path.Combine(ModuleDirectory, "..", "..", ".."));
		PrivateIncludePaths.Add(Path.Combine(ModuleDirectory, "..", "KismetAIRuntime", "Private"));
		PrivateIncludePaths.Add(Path.Combine(ModuleDirectory, "..", "KismetAIRuntime", "Private", "Tests"));
	}
}
