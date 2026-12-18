// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0
//
// The test sandbox keeps the user's ~/.kismet out of every KismetAI test.
// Without it, a settings.json naming a model this build no longer lists made
// every test that starts a run fail with run_setup_failed.

#include "KismetAIModule.h"
#include "KismetAIAgent.h"
#include "KismetAIPaths.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FKismetAITestSandbox_SettingsAreIsolated,
	"KismetAI.TestSandbox.SettingsAreIsolated",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FKismetAITestSandbox_SettingsAreIsolated::RunTest(const FString& Parameters)
{
	FKismetAIModule& Module = FKismetAIModule::Get();
	const FString ConfigDir = KismetAIPaths::GetConfigDir();
	const FString SandboxRoot = FPaths::ConvertRelativePathToFull(
		FPaths::Combine(FPlatformProcess::UserTempDir(), TEXT("KismetAITests")));
	TestTrue(TEXT("config folder is inside the test sandbox"), FPaths::IsUnderDirectory(ConfigDir, SandboxRoot));
	TestNotEqual(TEXT("no settings file chose the model"), Module.GetAgentConfig().ModelIdSource, FString(TEXT("settings")));

	// A settings file in the sandbox folder is the one the seam reads.
	const TCHAR* StaleModel = TEXT("kismet-test-retired-model");
	const FString SettingsPath = ConfigDir / TEXT("settings.json");
	AddExpectedError(TEXT("is not in the model catalog"), EAutomationExpectedErrorFlags::Contains, 1);
	if (!TestTrue(TEXT("stale settings written"), FFileHelper::SaveStringToFile(
		FString::Printf(TEXT("{\"model\":\"%s\"}"), StaleModel), *SettingsPath)))
	{
		return false;
	}
	Module.SetSettingsIsolatedForTests(false);
	Module.SetSettingsIsolatedForTests(true);
	TestEqual(TEXT("settings in the sandbox folder are loaded"), Module.GetAgentConfig().Model, FString(StaleModel));

	// Once the file is gone, nothing of it survives in the config.
	IFileManager::Get().Delete(*SettingsPath);
	Module.SetSettingsIsolatedForTests(false);
	Module.SetSettingsIsolatedForTests(true);
	TestNotEqual(TEXT("a removed settings file leaves no model behind"), Module.GetAgentConfig().Model, FString(StaleModel));
	TestNotEqual(TEXT("model source is reset with it"), Module.GetAgentConfig().ModelIdSource, FString(TEXT("settings")));
	return true;
}
