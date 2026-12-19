using UnrealBuildTool;

public class KismetAgentHostTarget : TargetRules
{
	public KismetAgentHostTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Program;
		LinkType = TargetLinkType.Monolithic;
		LaunchModuleName = "KismetAgentHost";
		DefaultBuildSettings = BuildSettingsVersion.Latest;
		IncludeOrderVersion = EngineIncludeOrderVersion.Latest;
		bBuildDeveloperTools = false;
		bCompileAgainstEngine = false;
		bCompileAgainstCoreUObject = true;
		bCompileAgainstApplicationCore = false;
		bCompileICU = false;
		bIsBuildingConsoleApplication = true;
		bForceDisableAutomationTests = true;
		// Editor-only data links the derived data cache, Zen and analytics, which the runtime does not use.
		bBuildWithEditorOnlyData = false;
		WindowsPlatform.bPixProfilingEnabled = false;
	}
}
