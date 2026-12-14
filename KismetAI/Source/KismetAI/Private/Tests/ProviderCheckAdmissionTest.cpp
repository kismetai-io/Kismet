// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0
//
// The pre-run provider check at both launch paths: a refusing result stops
// the panel launch and /api/v1/agent/runs before any model request, says why
// and what to do, and reports run_blocked with the check's code; a rate
// limit, an unfinished check or no answer yet lets the run start.

#include "RunEntryHarness.h"
#include "KismetAIProviderCheck.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"

namespace KismetAIProviderCheckAdmissionTest
{
	FKismetAIProviderCheckResult Result(EKismetAIProviderCheckStatus Status)
	{
		FKismetAIProviderCheckResult R;
		R.Status = Status;
		R.ProviderId = TEXT("anthropic");
		R.ProviderName = TEXT("Anthropic");
		R.Model = TEXT("claude-opus-5-5");
		R.HttpStatus = Status == EKismetAIProviderCheckStatus::NoCredit ? 402 : Status == EKismetAIProviderCheckStatus::KeyRejected ? 401 : 200;
		R.Message = TEXT("Scripted check message.");
		R.ActionUrl = TEXT("https://example.invalid/billing");
		R.ActionLabel = TEXT("Open billing");
		return R;
	}

	// failure_code of every run_blocked event in the safe diagnostics file under Root.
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
			if ((*Body)->TryGetObjectField(TEXT("payload"), Payload) && Payload) (*Payload)->TryGetStringField(TEXT("failure_code"), Code);
			Codes.Add(Code);
		}
		return Codes;
	}

	// Diagnostics go to a temporary root for the test's lifetime.
	struct FScopedDiagnosticsRoot
	{
		FString Root;
		FString OriginalRoot;
		FString OriginalDisable;
		FScopedDiagnosticsRoot()
		{
			OriginalRoot = FPlatformMisc::GetEnvironmentVariable(TEXT("KISMET_DIAGNOSTICS_ROOT"));
			OriginalDisable = FPlatformMisc::GetEnvironmentVariable(TEXT("KISMET_DIAGNOSTICS_DISABLE"));
			Root = FPaths::Combine(FPlatformProcess::UserTempDir(), TEXT("KismetProviderCheck"), FGuid::NewGuid().ToString(EGuidFormats::Digits));
			FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_DIAGNOSTICS_ROOT"), *Root);
			FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_DIAGNOSTICS_DISABLE"), TEXT("0"));
		}
		~FScopedDiagnosticsRoot()
		{
			FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_DIAGNOSTICS_ROOT"), *OriginalRoot);
			FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_DIAGNOSTICS_DISABLE"), *OriginalDisable);
			IFileManager::Get().DeleteDirectory(*Root, false, true);
		}
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FProviderCheckAdmission_Panel,
	"KismetAI.ProviderCheck.Admission.Panel", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FProviderCheckAdmission_Panel::RunTest(const FString& Parameters)
{
	using namespace KismetAIRunEntryHarness;
	using namespace KismetAIProviderCheckAdmissionTest;
	FScopedModuleSeams Seams;
	FScopedDiagnosticsRoot Diagnostics;
	const FKismetAIAgentConfig Original = FAccess::Config(Seams.Module);
	const FString OriginalSession = FAccess::Session(Seams.Module).GetSessionId();
	TOptional<FKismetAIProviderCheckResult> Scripted;
	FAccess::SetProviderCheck(Seams.Module, [&Scripted](const FKismetAIAgentConfig&) { return Scripted; });
	ON_SCOPE_EXIT
	{
		FAccess::SetProviderCheck(Seams.Module, nullptr);
		Seams.Seams->Model.Unblock();
		FAccess::Session(Seams.Module).CancelActive();
		PumpUntil([&Seams]() { return !FAccess::Session(Seams.Module).IsRunning(); });
		FAccess::Config(Seams.Module) = Original;
		FAccess::Session(Seams.Module).SetSessionId(OriginalSession);
	};
	FKismetAIAgentConfig Config;
	Config.Model = TEXT("claude-opus-5-5");
	FAccess::Config(Seams.Module) = Config;
	Seams.Seams->Model.Script = { TextTurn(TEXT("done")) };

	// Each refusing status stops the launch before a lease or a model request.
	const TArray<EKismetAIProviderCheckStatus> Refusing = {
		EKismetAIProviderCheckStatus::KeyRejected, EKismetAIProviderCheckStatus::NoCredit,
		EKismetAIProviderCheckStatus::ModelNotFound, EKismetAIProviderCheckStatus::ServerDown };
	for (const EKismetAIProviderCheckStatus Status : Refusing)
	{
		Scripted = Result(Status);
		Seams.Module.LaunchAgent(TEXT("must refuse before model dispatch"), FString(), FString(), FString());
		TestFalse(*FString::Printf(TEXT("%s: no run lease"), *Scripted->Code()), FAccess::Session(Seams.Module).IsRunning());
	}
	TestEqual(TEXT("no refused launch sent a model request"), Seams.Seams->Model.Calls.load(), 0);
	TestEqual(TEXT("no refused launch admitted editor work"), Seams.Policy.Admissions.load(), 0);
	const TArray<FString> Codes = BlockedCodes(Diagnostics.Root);
	TestEqual(TEXT("each refusal reports run_blocked once, with the check's code"), FString::Join(Codes, TEXT(",")),
		FString(TEXT("provider_key_rejected,provider_no_credit,model_unavailable,local_server_down")));

	// A rate limit is a warning; an unfinished check and no answer yet proceed.
	int32 Expected = 0;
	for (const TOptional<FKismetAIProviderCheckResult>& Proceeding : {
		TOptional<FKismetAIProviderCheckResult>(Result(EKismetAIProviderCheckStatus::RateLimited)),
		TOptional<FKismetAIProviderCheckResult>(Result(EKismetAIProviderCheckStatus::Unchecked)),
		TOptional<FKismetAIProviderCheckResult>(Result(EKismetAIProviderCheckStatus::Ok)),
		TOptional<FKismetAIProviderCheckResult>() })
	{
		Scripted = Proceeding;
		// A new chat each time: an earlier test's session id must not be resumed.
		FAccess::Session(Seams.Module).SetSessionId(FString());
		Seams.Module.LaunchAgent(TEXT("may run"), FString(), FString(), FString());
		++Expected;
		TestTrue(TEXT("the run reaches the model"), PumpUntil([&Seams, Expected]() { return Seams.Seams->Model.Calls.load() >= Expected; }));
		TestTrue(TEXT("the run finishes"), PumpUntil([&Seams]() { return !FAccess::Session(Seams.Module).IsRunning(); }));
	}
	TestEqual(TEXT("proceeding launches report no run_blocked"), BlockedCodes(Diagnostics.Root).Num(), 4);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FProviderCheckAdmission_Rest,
	"KismetAI.ProviderCheck.Admission.Rest", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FProviderCheckAdmission_Rest::RunTest(const FString& Parameters)
{
	using namespace KismetAIRunEntryHarness;
	using namespace KismetAIProviderCheckAdmissionTest;
	FScopedModuleSeams Seams;
	FScopedDiagnosticsRoot Diagnostics;
	const FKismetAIAgentConfig Original = FAccess::Config(Seams.Module);
	TOptional<FKismetAIProviderCheckResult> Scripted = Result(EKismetAIProviderCheckStatus::NoCredit);
	FAccess::SetProviderCheck(Seams.Module, [&Scripted](const FKismetAIAgentConfig&) { return Scripted; });
	FString StartedRun;
	ON_SCOPE_EXIT
	{
		FAccess::SetProviderCheck(Seams.Module, nullptr);
		if (!StartedRun.IsEmpty()) SettleRun(Seams.Module, StartedRun, Seams.Seams->Model);
		FAccess::Config(Seams.Module) = Original;
	};
	FKismetAIAgentConfig Config;
	Config.Model = TEXT("claude-opus-5-5");
	FAccess::Config(Seams.Module) = Config;
	Seams.Seams->Model.Script = { TextTurn(TEXT("done")) };

	const FRunReply Refused = Call(&FAccess::Submit, MakeRequest(TEXT(R"({"input":"must refuse before model dispatch"})")));
	TestEqual(TEXT("a refusing check answers 424"), Refused.Code, 424);
	TestEqual(TEXT("the error code is the check's code"), Refused.ErrorCode(), FString(TEXT("provider_no_credit")));
	const TSharedPtr<FJsonObject> Data = Refused.Data();
	if (TestTrue(TEXT("the refusal carries the check's detail"), Data.IsValid()))
	{
		TestEqual(TEXT("data names the provider"), Data->GetStringField(TEXT("provider")), FString(TEXT("anthropic")));
		TestEqual(TEXT("data names the model"), Data->GetStringField(TEXT("model")), FString(TEXT("claude-opus-5-5")));
		TestEqual(TEXT("data links the billing page"), Data->GetStringField(TEXT("action_url")), FString(TEXT("https://example.invalid/billing")));
		TestEqual(TEXT("data carries the provider's HTTP status"), static_cast<int32>(Data->GetNumberField(TEXT("http_status"))), 402);
	}
	const FRunReply Legacy = Call(&FAccess::Run, MakeRequest(TEXT(R"({"input":"must refuse on the legacy route too"})")));
	TestEqual(TEXT("the legacy route refuses the same way"), Legacy.ErrorCode(), FString(TEXT("provider_no_credit")));
	TestFalse(TEXT("no run lease"), FAccess::Session(Seams.Module).IsRunning());
	TestEqual(TEXT("no model request"), Seams.Seams->Model.Calls.load(), 0);
	TestEqual(TEXT("each REST refusal reports run_blocked"), FString::Join(BlockedCodes(Diagnostics.Root), TEXT(",")),
		FString(TEXT("provider_no_credit,provider_no_credit")));

	Scripted = Result(EKismetAIProviderCheckStatus::Unchecked);
	const FRunReply Accepted = Call(&FAccess::Submit, MakeRequest(TEXT(R"({"input":"may run"})")));
	TestEqual(TEXT("an unfinished check lets the run start"), Accepted.Code, 202);
	if (Accepted.Code == 202 && Accepted.Data().IsValid())
	{
		StartedRun = Accepted.Data()->GetStringField(TEXT("run_id"));
		SettleRun(Seams.Module, StartedRun, Seams.Seams->Model);
		StartedRun.Empty();
		TestEqual(TEXT("the accepted run reached the model"), Seams.Seams->Model.Calls.load(), 1);
	}
	return true;
}
