using UnrealBuildTool;

public class RuntimeHostTarget : TargetRules
{
	public RuntimeHostTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Program;
		LinkType = TargetLinkType.Monolithic;
		LaunchModuleName = "RuntimeHost";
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
		// RUNTIME_HOST_SHARED_ENV=1 gets past the unique-environment refusal, to see the next one.
		if (System.Environment.GetEnvironmentVariable("RUNTIME_HOST_SHARED_ENV") == "1")
		{
			BuildEnvironment = TargetBuildEnvironment.Shared;
		}
	}
}
