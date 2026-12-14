// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0
//
// A run refused before any model request reports run_blocked with the
// refusal's code and where it was asked for: the panel or the HTTP run routes. Observed through the local safe diagnostics JSONL, which
// receives the same projected body as the telemetry upload.

#include "RunEntryHarness.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"

namespace KismetAIActivationTelemetryTest
{
	// "failure_code@entry_point" of every run_blocked event in the safe
	// diagnostics file under Root.
	TArray<FString> BlockedCodes(const FString& Root)
	{
		TArray<FString> Codes;
		FString Contents;
		FFileHelper::LoadFileToString(Contents, *(Root / FString::Printf(TEXT("safe-%u.jsonl"), FPlatformProcess::GetCurrentProcessId())));
		TArray<FString> Lines;
		Contents.ParseIntoArrayLines(Lines);
		for (const FString& Line : Lines)
		{
			TSharedPtr<FJsonObject> Entry;
			const TSharedPtr<FJsonObject>* Body = nullptr;
			const TSharedPtr<FJsonObject>* Payload = nullptr;
			FString Type;
			if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Line), Entry) || !Entry.IsValid()) continue;
			if (!Entry->TryGetObjectField(TEXT("payload"), Body) || !Body || !(*Body)->TryGetStringField(TEXT("type"), Type)) continue;
			if (Type != TEXT("run_blocked")) continue;
			FString Code;
			FString EntryPoint;
			if ((*Body)->TryGetObjectField(TEXT("payload"), Payload) && Payload)
			{
				(*Payload)->TryGetStringField(TEXT("failure_code"), Code);
				(*Payload)->TryGetStringField(TEXT("entry_point"), EntryPoint);
			}
			Codes.Add(Code + TEXT("@") + EntryPoint);
		}
		return Codes;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FActivationTelemetry_PanelRunBlocked,
	"KismetAI.Telemetry.Activation.PanelRunBlocked", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FActivationTelemetry_PanelRunBlocked::RunTest(const FString& Parameters)
{
	using namespace KismetAIRunEntryHarness;
	using namespace KismetAIActivationTelemetryTest;
	FScopedModuleSeams Seams;
	const FKismetAIAgentConfig Original = FAccess::Config(Seams.Module);
	const FString OriginalRoot = FPlatformMisc::GetEnvironmentVariable(TEXT("KISMET_DIAGNOSTICS_ROOT"));
	const FString OriginalDisable = FPlatformMisc::GetEnvironmentVariable(TEXT("KISMET_DIAGNOSTICS_DISABLE"));
	const FString Root = FPaths::Combine(FPlatformProcess::UserTempDir(), TEXT("KismetActivationTelemetry"), FGuid::NewGuid().ToString(EGuidFormats::Digits));
	FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_DIAGNOSTICS_ROOT"), *Root);
	FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_DIAGNOSTICS_DISABLE"), TEXT("0"));
	ON_SCOPE_EXIT
	{
		Seams.Seams->Model.Unblock();
		FAccess::Session(Seams.Module).CancelActive();
		PumpUntil([&Seams]() { return !FAccess::Session(Seams.Module).IsRunning(); });
		FAccess::Config(Seams.Module) = Original;
		FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_DIAGNOSTICS_ROOT"), *OriginalRoot);
		FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_DIAGNOSTICS_DISABLE"), *OriginalDisable);
		IFileManager::Get().DeleteDirectory(*Root, false, true);
	};

	// An explicit provider that no profile defines.
	FKismetAIAgentConfig Unavailable;
	Unavailable.ProviderId = TEXT("misspelled-provider");
	Unavailable.Model = TEXT("claude-opus-5-5");
	FAccess::Config(Seams.Module) = Unavailable;
	Seams.Module.LaunchAgent(TEXT("must refuse before model dispatch"), FString(), FString(), FString());

	// A retired hosted route that still needs the user's confirmation.
	FKismetAIAgentConfig Unconfirmed;
	Unconfirmed.Model = TEXT("claude-opus-5-5");
	Unconfirmed.bProviderConfirmationRequired = true;
	FAccess::Config(Seams.Module) = Unconfirmed;
	Seams.Module.LaunchAgent(TEXT("must refuse before model dispatch"), FString(), FString(), FString());

	const TArray<FString> Codes = BlockedCodes(Root);
	TestEqual(TEXT("each refused launch reports run_blocked once"), Codes.Num(), 2);
	if (Codes.Num() == 2)
	{
		TestEqual(TEXT("unknown provider reports provider_unavailable"), Codes[0], FString(TEXT("provider_unavailable@panel")));
		TestEqual(TEXT("unconfirmed route reports provider_confirmation_required"), Codes[1], FString(TEXT("provider_confirmation_required@panel")));
	}
	TestFalse(TEXT("no run lease was taken"), FAccess::Session(Seams.Module).IsRunning());
	TestEqual(TEXT("no model request was sent"), Seams.Seams->Model.Calls.load(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FActivationTelemetry_HttpRunBlocked,
	"KismetAI.Telemetry.Activation.HttpRunBlocked", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FActivationTelemetry_HttpRunBlocked::RunTest(const FString& Parameters)
{
	using namespace KismetAIRunEntryHarness;
	using namespace KismetAIActivationTelemetryTest;
	FScopedModuleSeams Seams;
	const FKismetAIAgentConfig Original = FAccess::Config(Seams.Module);
	const FString OriginalRoot = FPlatformMisc::GetEnvironmentVariable(TEXT("KISMET_DIAGNOSTICS_ROOT"));
	const FString OriginalDisable = FPlatformMisc::GetEnvironmentVariable(TEXT("KISMET_DIAGNOSTICS_DISABLE"));
	const FString Root = FPaths::Combine(FPlatformProcess::UserTempDir(), TEXT("KismetActivationTelemetry"), FGuid::NewGuid().ToString(EGuidFormats::Digits));
	FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_DIAGNOSTICS_ROOT"), *Root);
	FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_DIAGNOSTICS_DISABLE"), TEXT("0"));
	ON_SCOPE_EXIT
	{
		Seams.Seams->Model.Unblock();
		FAccess::Session(Seams.Module).CancelActive();
		PumpUntil([&Seams]() { return !FAccess::Session(Seams.Module).IsRunning(); });
		FAccess::Config(Seams.Module) = Original;
		FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_DIAGNOSTICS_ROOT"), *OriginalRoot);
		FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_DIAGNOSTICS_DISABLE"), *OriginalDisable);
		IFileManager::Get().DeleteDirectory(*Root, false, true);
	};

	// The same two refusals as the panel test, through /api/v1/agent/runs and
	// the legacy /api/v1/agent/run: both share SubmitExternalRun.
	FKismetAIAgentConfig Unavailable;
	Unavailable.ProviderId = TEXT("misspelled-provider");
	Unavailable.Model = TEXT("claude-opus-5-5");
	FAccess::Config(Seams.Module) = Unavailable;
	const FRunReply Submitted = Call(&FAccess::Submit, MakeRequest(TEXT("{\"input\":\"must refuse before model dispatch\"}")));
	TestEqual(TEXT("/agent/runs refuses the unavailable provider"), Submitted.ErrorCode(), FString(TEXT("run_setup_failed")));

	FKismetAIAgentConfig Unconfirmed;
	Unconfirmed.Model = TEXT("claude-opus-5-5");
	Unconfirmed.bProviderConfirmationRequired = true;
	FAccess::Config(Seams.Module) = Unconfirmed;
	const FRunReply Legacy = Call(&FAccess::Run, MakeRequest(TEXT("{\"input\":\"must refuse before model dispatch\"}")));
	TestEqual(TEXT("/agent/run refuses the unconfirmed route"), Legacy.Code, 400);

	const TArray<FString> Codes = BlockedCodes(Root);
	TestEqual(TEXT("each refused submission reports run_blocked once"), Codes.Num(), 2);
	if (Codes.Num() == 2)
	{
		TestEqual(TEXT("unknown provider reports provider_unavailable from http"), Codes[0], FString(TEXT("provider_unavailable@http")));
		TestEqual(TEXT("unconfirmed route reports provider_confirmation_required from http"), Codes[1], FString(TEXT("provider_confirmation_required@http")));
	}
	TestFalse(TEXT("no run lease was taken"), FAccess::Session(Seams.Module).IsRunning());
	TestEqual(TEXT("no model request was sent"), Seams.Seams->Model.Calls.load(), 0);
	return true;
}
