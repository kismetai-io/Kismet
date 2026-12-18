// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0
//
// The open-run ledger: a run whose start was sent keeps a record until its
// runs/end is answered, so an editor exit or crash mid-run still produces a
// final status on the next start instead of a row left 'running'.

#include "KismetAITelemetryInternal.h"
#include "KismetAIDiagnostics.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "Misc/AutomationTest.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"

namespace KismetAIOpenRunsTest
{
	constexpr uint32 DeadPid = 0x7ffffff0;
	constexpr uint32 LivePid = 0x7ffffff1;

	bool IsAlive(uint32 Pid) { return Pid == LivePid; }

	FString NewRunId() { return FGuid::NewGuid().ToString(EGuidFormats::DigitsWithHyphensLower); }

	FString PathOf(const FString& ClientRunId)
	{
		return KismetAITelemetryInternal::OpenRunsDirectory() / (ClientRunId + TEXT(".json"));
	}

	TSharedPtr<FJsonObject> Replay(const FString& ClientRunId)
	{
		return KismetAITelemetryInternal::ReplayBodyFor(PathOf(ClientRunId), FPlatformProcess::GetCurrentProcessId(),
			[](uint32 Pid) { return IsAlive(Pid); });
	}

	// Points the ledger at a temporary folder for the test's lifetime.
	struct FScopedLedger
	{
		FString Original = FPlatformMisc::GetEnvironmentVariable(TEXT("KISMET_TELEMETRY_OPEN_RUNS_DIR"));
		FString Root = FPaths::Combine(FPlatformProcess::UserTempDir(), TEXT("KismetOpenRuns"), FGuid::NewGuid().ToString(EGuidFormats::Digits));
		FScopedLedger() { FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_TELEMETRY_OPEN_RUNS_DIR"), *Root); }
		~FScopedLedger()
		{
			FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_TELEMETRY_OPEN_RUNS_DIR"), *Original);
			IFileManager::Get().DeleteDirectory(*Root, false, true);
		}
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_OpenRuns_CrashedRunIsAbandoned, "KismetAI.Telemetry.OpenRuns.CrashedRunIsAbandoned",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FTelemetry_OpenRuns_CrashedRunIsAbandoned::RunTest(const FString& Parameters)
{
	using namespace KismetAIOpenRunsTest;
	using namespace KismetAITelemetryInternal;
	FScopedLedger Ledger;

	// A run started by an editor process that is gone and never sent its end.
	const FString Crashed = NewRunId();
	RecordOpenRun(Crashed, DeadPid);
	const FDateTime LastActivity = FDateTime::UtcNow() - FTimespan::FromMinutes(42);
	IFileManager::Get().SetTimeStamp(*PathOf(Crashed), LastActivity);

	const TSharedPtr<FJsonObject> Body = Replay(Crashed);
	TestTrue(TEXT("a crashed run is replayed"), Body.IsValid());
	if (!Body.IsValid()) return false;
	TestEqual(TEXT("its status is abandoned"), Body->GetStringField(TEXT("status")), FString(TEXT("abandoned")));
	TestEqual(TEXT("its stop reason is interrupted"), Body->GetStringField(TEXT("stop_reason")), FString(TEXT("interrupted")));
	TestEqual(TEXT("it names the run"), Body->GetStringField(TEXT("client_run_id")), Crashed);
	FDateTime EndedAt;
	TestTrue(TEXT("ended_at parses"), FDateTime::ParseIso8601(*Body->GetStringField(TEXT("ended_at")), EndedAt));
	TestTrue(TEXT("ended_at is the last recorded activity"), FMath::Abs((EndedAt - LastActivity).GetTotalSeconds()) < 5.0);

	// The upload boundary keeps every field the backend needs.
	const TSharedPtr<FJsonObject> Projected = KismetAIDiagnostics::SafeProjection(Body);
	TestEqual(TEXT("abandoned survives the projection"), Projected->GetStringField(TEXT("status")), FString(TEXT("abandoned")));
	TestEqual(TEXT("interrupted survives the projection"), Projected->GetStringField(TEXT("stop_reason")), FString(TEXT("interrupted")));
	TestEqual(TEXT("client_run_id survives the projection"), Projected->GetStringField(TEXT("client_run_id")), Crashed);
	TestTrue(TEXT("ended_at survives the projection"), Projected->HasField(TEXT("ended_at")));

	// Settled by a 2xx: nothing is replayed again.
	SettleOpenRun(Crashed, 200);
	TestFalse(TEXT("a settled run leaves no record"), IFileManager::Get().FileExists(*PathOf(Crashed)));
	return true;
}

// The backend can see an abandoned end without ever seeing the run's start
// (the start request was lost). The end then has to name the model itself.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_OpenRuns_AbandonedRunKeepsItsModel, "KismetAI.Telemetry.OpenRuns.AbandonedRunKeepsItsModel",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FTelemetry_OpenRuns_AbandonedRunKeepsItsModel::RunTest(const FString& Parameters)
{
	using namespace KismetAIOpenRunsTest;
	using namespace KismetAITelemetryInternal;
	FScopedLedger Ledger;

	for (const TCHAR* Model : {TEXT("qwen3:8b"), TEXT("openrouter/deepseek/deepseek-chat"), TEXT("claude-opus-5-5")})
	{
		const FString Crashed = NewRunId();
		TSharedRef<FJsonObject> Start = MakeShared<FJsonObject>();
		SetRunIdentity(Start, Model, TEXT("settings"), TEXT("0.10.5"));
		Start->SetStringField(TEXT("initial_prompt"), TEXT("make the door open"));
		RecordOpenRun(Crashed, DeadPid, Start);

		const TSharedPtr<FJsonObject> Body = Replay(Crashed);
		TestTrue(TEXT("the crashed run is replayed"), Body.IsValid());
		if (!Body.IsValid()) return false;
		const TSharedPtr<FJsonObject> Sent = KismetAIDiagnostics::SafeProjection(Body);
		TestEqual(FString::Printf(TEXT("the abandoned end names %s"), Model), Sent->GetStringField(TEXT("model")), FString(Model));
		TestEqual(TEXT("it names the model's source"), Sent->GetStringField(TEXT("model_id_source")), FString(TEXT("settings")));
		TestEqual(TEXT("it names the version that ran"), Sent->GetStringField(TEXT("plugin_version")), FString(TEXT("0.10.5")));
		TestFalse(TEXT("the record keeps nothing else of the start"), Body->HasField(TEXT("initial_prompt")));
	}

	// A record written by an older plugin has no model; its end still replays.
	const FString Old = NewRunId();
	RecordOpenRun(Old, DeadPid);
	const TSharedPtr<FJsonObject> OldBody = Replay(Old);
	TestTrue(TEXT("a record without a model is replayed"), OldBody.IsValid());
	TestFalse(TEXT("and invents no model"), OldBody.IsValid() && OldBody->HasField(TEXT("model")));

	// A value that is not a model identifier never reaches the file.
	const FString Bad = NewRunId();
	TSharedRef<FJsonObject> BadStart = MakeShared<FJsonObject>();
	SetRunIdentity(BadStart, TEXT("my private model"), TEXT("typed by hand"), TEXT("0.10.5"));
	RecordOpenRun(Bad, DeadPid, BadStart);
	const TSharedPtr<FJsonObject> BadBody = Replay(Bad);
	TestTrue(TEXT("the run is still replayed"), BadBody.IsValid());
	TestFalse(TEXT("without the rejected model"), BadBody.IsValid() && BadBody->HasField(TEXT("model")));
	TestFalse(TEXT("or the rejected source"), BadBody.IsValid() && BadBody->HasField(TEXT("model_id_source")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_OpenRuns_RecordedEndIsReplayed, "KismetAI.Telemetry.OpenRuns.RecordedEndIsReplayed",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FTelemetry_OpenRuns_RecordedEndIsReplayed::RunTest(const FString& Parameters)
{
	using namespace KismetAIOpenRunsTest;
	using namespace KismetAITelemetryInternal;
	FScopedLedger Ledger;

	// The editor quit mid-run: the run finished as cancelled, but engine exit
	// skipped the network, so the end is only on disk.
	const FString Quit = NewRunId();
	RecordOpenRun(Quit, DeadPid);
	TSharedPtr<FJsonObject> End = MakeShared<FJsonObject>();
	End->SetStringField(TEXT("client_run_id"), Quit);
	End->SetStringField(TEXT("status"), TEXT("cancelled"));
	End->SetStringField(TEXT("stop_reason"), TEXT("aborted"));
	End->SetNumberField(TEXT("num_steps"), 3);
	TestTrue(TEXT("the end is recorded"), RecordOpenRunEnd(Quit, End));
	TestFalse(TEXT("a run without a record stores no end"), RecordOpenRunEnd(NewRunId(), End));

	const TSharedPtr<FJsonObject> Body = Replay(Quit);
	TestTrue(TEXT("the recorded end is replayed"), Body.IsValid());
	if (Body.IsValid())
	{
		TestEqual(TEXT("with its own status"), Body->GetStringField(TEXT("status")), FString(TEXT("cancelled")));
		TestEqual(TEXT("and its own counts"), Body->GetIntegerField(TEXT("num_steps")), 3);
	}

	// No answer, 429 and 5xx keep the record for the next start; 4xx settles it.
	for (const int32 Code : { 0, 429, 500, 503 })
	{
		SettleOpenRun(Quit, Code);
		TestTrue(FString::Printf(TEXT("HTTP %d keeps the record"), Code), IFileManager::Get().FileExists(*PathOf(Quit)));
	}
	SettleOpenRun(Quit, 400);
	TestFalse(TEXT("HTTP 400 settles the record"), IFileManager::Get().FileExists(*PathOf(Quit)));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_OpenRuns_LiveOwnersAreLeftAlone, "KismetAI.Telemetry.OpenRuns.LiveOwnersAreLeftAlone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FTelemetry_OpenRuns_LiveOwnersAreLeftAlone::RunTest(const FString& Parameters)
{
	using namespace KismetAIOpenRunsTest;
	using namespace KismetAITelemetryInternal;
	FScopedLedger Ledger;

	// This process's own run is in flight; a second editor on the same project
	// owns its run. Neither is closed.
	const FString Own = NewRunId();
	RecordOpenRun(Own, FPlatformProcess::GetCurrentProcessId());
	const FString OtherEditor = NewRunId();
	RecordOpenRun(OtherEditor, LivePid);
	TestFalse(TEXT("this process's run is not replayed"), Replay(Own).IsValid());
	TestFalse(TEXT("a live editor's run is not replayed"), Replay(OtherEditor).IsValid());
	TestTrue(TEXT("both records stay"), IFileManager::Get().FileExists(*PathOf(Own)) && IFileManager::Get().FileExists(*PathOf(OtherEditor)));

	// A week-old record is dropped: the backend has long closed that run.
	const FString Old = NewRunId();
	RecordOpenRun(Old, DeadPid);
	IFileManager::Get().SetTimeStamp(*PathOf(Old), FDateTime::UtcNow() - FTimespan::FromDays(8));
	TestFalse(TEXT("a week-old record is not replayed"), Replay(Old).IsValid());
	TestFalse(TEXT("and is removed"), IFileManager::Get().FileExists(*PathOf(Old)));

	// Messages keep a run's last-activity time current.
	const FString Active = NewRunId();
	RecordOpenRun(Active, DeadPid);
	IFileManager::Get().SetTimeStamp(*PathOf(Active), FDateTime::UtcNow() - FTimespan::FromHours(2));
	TouchOpenRun(Active);
	TestTrue(TEXT("a message moves the last activity to now"),
		(FDateTime::UtcNow() - IFileManager::Get().GetTimeStamp(*PathOf(Active))).GetTotalMinutes() < 1.0);

	// Ids that are not plugin GUIDs never become file names.
	RecordOpenRun(TEXT("../../escape"), DeadPid);
	TestFalse(TEXT("a path-like id writes nothing"),
		IFileManager::Get().FileExists(*FPaths::Combine(KismetAITelemetryInternal::OpenRunsDirectory(), TEXT("../../escape.json"))));
	return true;
}
