// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0
//
// Every KismetAI automation test writes its session journals and run
// checkpoints into a private temporary folder, never into the project's
// Saved/KismetAI. It also reads its config from that folder, never from the
// user's ~/.kismet.
//
// Before this, each test that started an agent run left a journal in
// Saved/KismetAI/sessions (over a thousand after a few gate runs), and every
// run that touched an asset left a pending checkpoint manifest in
// Saved/KismetAI/checkpoints that startup recovery then offered back as a
// pending Reject. The folder is chosen when a test starts and deleted when it
// ends, so a test that forgets its own cleanup cannot leak either.
//
// Only tests whose path starts with "KismetAI" (this plugin and KismetAIEval)
// are sandboxed. Other plugins' tests, and the editor outside a test, keep the
// default folders.

#include "KismetAIModule.h"
#include "KismetAISessionStorage.h"
#include "Misc/AutomationTest.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "Modules/ModuleManager.h"

DEFINE_LOG_CATEGORY_STATIC(LogKismetAITestSandbox, Log, All);

namespace KismetAITestSandbox
{
	class FSandbox
	{
	public:
		FSandbox()
		{
			FAutomationTestFramework& Framework = FAutomationTestFramework::Get();
			StartHandle = Framework.OnTestStartEvent.AddRaw(this, &FSandbox::OnTestStart);
			EndHandle = Framework.OnTestEndEvent.AddRaw(this, &FSandbox::OnTestEnd);
		}

		~FSandbox()
		{
			// The framework singleton was constructed before this object (the
			// constructor called Get()), so it is still alive here.
			FAutomationTestFramework& Framework = FAutomationTestFramework::Get();
			Framework.OnTestStartEvent.Remove(StartHandle);
			Framework.OnTestEndEvent.Remove(EndHandle);
		}

	private:
		static bool IsKismetTest(const FAutomationTestBase* Test)
		{
			return Test && Test->GetTestFullName().StartsWith(TEXT("KismetAI"));
		}

		static FKismetAIModule* LoadedModule()
		{
			return FModuleManager::Get().IsModuleLoaded(TEXT("KismetAI"))
				? &FModuleManager::GetModuleChecked<FKismetAIModule>(TEXT("KismetAI"))
				: nullptr;
		}

		void OnTestStart(FAutomationTestBase* Test)
		{
			if (!IsKismetTest(Test) || !IsInGameThread())
			{
				return;
			}
			Restore();
			Root = FPaths::ConvertRelativePathToFull(FPaths::Combine(FPlatformProcess::UserTempDir(),
				TEXT("KismetAITests"), FString::Printf(TEXT("%u-%s"), FPlatformProcess::GetCurrentProcessId(),
					*FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(12))));
			IFileManager::Get().MakeDirectory(*(Root / TEXT("sessions")), true);
			FKismetAISessionStorage::SetSessionsDirectoryOverrideForTests(Root / TEXT("sessions"));
			if (FKismetAIModule* Module = LoadedModule())
			{
				Module->SetCheckpointRootForTests(Root / TEXT("checkpoints"));
			}
			// Runs started by a test on a signed-in machine record their open
			// telemetry run (KismetAITelemetryInternal::RecordOpenRun); keep
			// those records out of the project's Saved folder.
			// The user's ~/.kismet must not reach a test: a settings.json there that
			// names a model this build no longer lists refuses every run a test
			// starts. Point the config folder at the sandbox, then drop the
			// settings the module loaded from the real one at startup.
			OriginalConfigDir = FPlatformMisc::GetEnvironmentVariable(TEXT("KISMET_CONFIG_DIR"));
			IFileManager::Get().MakeDirectory(*(Root / TEXT("config")), true);
			FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_CONFIG_DIR"), *(Root / TEXT("config")));
			if (FKismetAIModule* Module = LoadedModule())
			{
				Module->SetSettingsIsolatedForTests(true);
			}
			OriginalOpenRunsDir = FPlatformMisc::GetEnvironmentVariable(TEXT("KISMET_TELEMETRY_OPEN_RUNS_DIR"));
			FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_TELEMETRY_OPEN_RUNS_DIR"), *(Root / TEXT("open-runs")));
		}

		void OnTestEnd(FAutomationTestBase* Test)
		{
			if (IsKismetTest(Test) && IsInGameThread())
			{
				Restore();
			}
		}

		void Restore()
		{
			if (Root.IsEmpty())
			{
				return;
			}
			FKismetAISessionStorage::SetSessionsDirectoryOverrideForTests(FString());
			if (FKismetAIModule* Module = LoadedModule())
			{
				Module->SetCheckpointRootForTests(FString());
				Module->SetSettingsIsolatedForTests(false);
			}
			FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_CONFIG_DIR"), *OriginalConfigDir);
			FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_TELEMETRY_OPEN_RUNS_DIR"), *OriginalOpenRunsDir);
			if (!IFileManager::Get().DeleteDirectory(*Root, false, true))
			{
				UE_LOG(LogKismetAITestSandbox, Warning, TEXT("Could not delete the test sandbox %s"), *Root);
			}
			Root.Empty();
		}

		FDelegateHandle StartHandle;
		FDelegateHandle EndHandle;
		FString Root;
		FString OriginalOpenRunsDir;
		FString OriginalConfigDir;
	};

	static FSandbox Sandbox;
}
