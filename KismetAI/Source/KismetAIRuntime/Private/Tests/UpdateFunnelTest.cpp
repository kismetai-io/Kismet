// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#include "KismetAITelemetryInternal.h"
#include "KismetAITelemetry.h"
#include "KismetAIDiagnostics.h"
#include "KismetAIVersion.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"

constexpr auto KismetAIUpdateFunnelTestFlags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FUpdateFunnel_VersionCompare, "KismetAI.UpdateFunnel.VersionCompare", KismetAIUpdateFunnelTestFlags)

bool FUpdateFunnel_VersionCompare::RunTest(const FString& Parameters)
{
	using KismetAIVersion::Compare;
	TestEqual(TEXT("0.10.10 is newer than 0.10.9"), Compare(TEXT("0.10.10"), TEXT("0.10.9")), 1);
	TestEqual(TEXT("0.10.9 is older than 0.10.10"), Compare(TEXT("0.10.9"), TEXT("0.10.10")), -1);
	TestEqual(TEXT("0.11.0 is newer than 0.10.99"), Compare(TEXT("0.11.0"), TEXT("0.10.99")), 1);
	TestEqual(TEXT("1.0.0 is newer than 0.99.99"), Compare(TEXT("1.0.0"), TEXT("0.99.99")), 1);
	TestEqual(TEXT("equal versions"), Compare(TEXT("0.10.4"), TEXT("0.10.4")), 0);
	TestEqual(TEXT("a leading v is ignored"), Compare(TEXT("v0.10.4"), TEXT("0.10.4")), 0);
	TestEqual(TEXT("missing parts count as 0"), Compare(TEXT("0.10"), TEXT("0.10.0")), 0);
	TestEqual(TEXT("a pre-release suffix is ignored"), Compare(TEXT("0.11.0-beta.1"), TEXT("0.11.0")), 0);
	TestEqual(TEXT("an empty current version is older than any release"), Compare(TEXT("0.10.4"), TEXT("")), 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FUpdateFunnel_Category, "KismetAI.UpdateFunnel.Category", KismetAIUpdateFunnelTestFlags)

bool FUpdateFunnel_Category::RunTest(const FString& Parameters)
{
	using KismetAITelemetryInternal::CategoryForEventType;
	using KismetAITelemetryInternal::ECategory;
	for (const TCHAR* Type : { TEXT("update_available_shown"), TEXT("update_accepted"), TEXT("update_dismissed"),
		TEXT("update_installed"), TEXT("update_failed"), TEXT("plugin_version_changed") })
	{
		TestEqual(FString::Printf(TEXT("%s is usage telemetry (Runs)"), Type),
			(uint8)CategoryForEventType(Type), (uint8)ECategory::Runs);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FUpdateFunnel_RejectsOpenVocabulary, "KismetAI.UpdateFunnel.RejectsOpenVocabulary", KismetAIUpdateFunnelTestFlags)

bool FUpdateFunnel_RejectsOpenVocabulary::RunTest(const FString& Parameters)
{
	TestFalse(TEXT("unknown step is refused"),
		KismetAITelemetry::ReportUpdateStep(TEXT("update_clicked_somewhere"), TEXT("launch_banner"), TEXT("0.10.4")));
	TestFalse(TEXT("unknown source is refused"),
		KismetAITelemetry::ReportUpdateStep(TEXT("update_accepted"), TEXT("C:/Users/someone"), TEXT("0.10.4")));
	TestFalse(TEXT("empty source is refused"),
		KismetAITelemetry::ReportUpdateStep(TEXT("update_dismissed"), TEXT(""), TEXT("0.10.4")));
	TestTrue(TEXT("update_installed is a step"), KismetAITelemetryInternal::IsUpdateStep(TEXT("update_installed")));
	TestTrue(TEXT("editor_notification is a source"), KismetAITelemetryInternal::IsUpdateSource(TEXT("editor_notification")));
	return true;
}

// Every update event field survives SafeProjection; free text does not.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FUpdateFunnel_SafeProjection, "KismetAI.UpdateFunnel.SafeProjection", KismetAIUpdateFunnelTestFlags)

bool FUpdateFunnel_SafeProjection::RunTest(const FString& Parameters)
{
	auto Event = [](const FString& Type, const TSharedRef<FJsonObject>& Payload)
	{
		TSharedPtr<FJsonObject> Body = MakeShared<FJsonObject>();
		Body->SetStringField(TEXT("type"), Type);
		Body->SetObjectField(TEXT("payload"), Payload);
		return KismetAIDiagnostics::SafeProjection(Body);
	};

	for (const TCHAR* Step : { TEXT("update_available_shown"), TEXT("update_accepted"), TEXT("update_dismissed"), TEXT("update_installed") })
	{
		for (const TCHAR* Source : { TEXT("launch_banner"), TEXT("update_command"), TEXT("editor_notification") })
		{
			TSharedRef<FJsonObject> Payload = MakeShared<FJsonObject>();
			Payload->SetStringField(TEXT("source"), Source);
			Payload->SetStringField(TEXT("latest_version"), TEXT("0.10.4"));
			Payload->SetStringField(TEXT("plugin_version"), TEXT("0.10.2"));
			const TSharedPtr<FJsonObject> Out = Event(Step, Payload);
			const TSharedPtr<FJsonObject> Kept = Out->GetObjectField(TEXT("payload"));
			TestEqual(FString::Printf(TEXT("%s type kept"), Step), Out->GetStringField(TEXT("type")), FString(Step));
			TestEqual(FString::Printf(TEXT("%s/%s source kept"), Step, Source), Kept->GetStringField(TEXT("source")), FString(Source));
			TestEqual(TEXT("latest_version kept"), Kept->GetStringField(TEXT("latest_version")), FString(TEXT("0.10.4")));
			TestEqual(TEXT("plugin_version kept"), Kept->GetStringField(TEXT("plugin_version")), FString(TEXT("0.10.2")));
		}
	}

	{
		TSharedRef<FJsonObject> Payload = MakeShared<FJsonObject>();
		Payload->SetStringField(TEXT("source"), TEXT("launch_banner"));
		Payload->SetStringField(TEXT("failure_code"), TEXT("download_http_error"));
		const TSharedPtr<FJsonObject> Kept = Event(TEXT("update_failed"), Payload)->GetObjectField(TEXT("payload"));
		TestEqual(TEXT("closed failure_code kept"), Kept->GetStringField(TEXT("failure_code")), FString(TEXT("download_http_error")));
	}
	{
		TSharedRef<FJsonObject> Payload = MakeShared<FJsonObject>();
		Payload->SetStringField(TEXT("failure_code"), TEXT("Could not write /Users/someone/Project/pending.zip"));
		Payload->SetStringField(TEXT("latest_version"), TEXT("see /Users/someone"));
		const TSharedPtr<FJsonObject> Kept = Event(TEXT("update_failed"), Payload)->GetObjectField(TEXT("payload"));
		TestFalse(TEXT("free-text failure_code dropped"), Kept->HasField(TEXT("failure_code")));
		TestFalse(TEXT("non-version latest_version dropped"), Kept->HasField(TEXT("latest_version")));
	}
	{
		TSharedRef<FJsonObject> Payload = MakeShared<FJsonObject>();
		Payload->SetStringField(TEXT("previous_version"), TEXT("0.10.2"));
		Payload->SetStringField(TEXT("outcome"), TEXT("upgraded"));
		Payload->SetStringField(TEXT("source"), TEXT("self_update"));
		const TSharedPtr<FJsonObject> Out = Event(TEXT("plugin_version_changed"), Payload);
		const TSharedPtr<FJsonObject> Kept = Out->GetObjectField(TEXT("payload"));
		TestEqual(TEXT("plugin_version_changed type kept"), Out->GetStringField(TEXT("type")), FString(TEXT("plugin_version_changed")));
		TestEqual(TEXT("previous_version kept"), Kept->GetStringField(TEXT("previous_version")), FString(TEXT("0.10.2")));
		TestEqual(TEXT("outcome kept"), Kept->GetStringField(TEXT("outcome")), FString(TEXT("upgraded")));
		TestEqual(TEXT("source kept"), Kept->GetStringField(TEXT("source")), FString(TEXT("self_update")));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FUpdateFunnel_VersionChange, "KismetAI.UpdateFunnel.VersionChange", KismetAIUpdateFunnelTestFlags)

bool FUpdateFunnel_VersionChange::RunTest(const FString& Parameters)
{
	using namespace KismetAITelemetryInternal;
	const FString Dir = FPaths::ConvertRelativePathToFull(FPaths::AutomationTransientDir()
		/ (TEXT("KismetAIUpdateFunnel-") + FGuid::NewGuid().ToString(EGuidFormats::Digits)));
	const FString State = Dir / TEXT("plugin-version.json");

	FPluginVersionChange Change = ObservePluginVersion(State, TEXT("0.10.2"));
	TestFalse(TEXT("first run records the version without an event"), Change.bChanged);
	TestTrue(TEXT("state file written"), IFileManager::Get().FileExists(*State));

	Change = ObservePluginVersion(State, TEXT("0.10.2"));
	TestFalse(TEXT("same version: no event"), Change.bChanged);

	Change = ObservePluginVersion(State, TEXT("0.10.3"));
	TestTrue(TEXT("upgrade seen"), Change.bChanged);
	TestEqual(TEXT("previous version"), Change.PreviousVersion, FString(TEXT("0.10.2")));
	TestEqual(TEXT("upgraded"), Change.Outcome, FString(TEXT("upgraded")));
	TestEqual(TEXT("no pending install: external"), Change.Source, FString(TEXT("external")));

	// In-panel install of 0.10.10, editor not restarted yet: the pending mark survives.
	RecordPendingUpdate(State, TEXT("0.10.10"));
	Change = ObservePluginVersion(State, TEXT("0.10.3"));
	TestFalse(TEXT("not restarted: no event"), Change.bChanged);

	Change = ObservePluginVersion(State, TEXT("0.10.10"));
	TestTrue(TEXT("self-update seen after restart"), Change.bChanged);
	TestEqual(TEXT("previous version after self-update"), Change.PreviousVersion, FString(TEXT("0.10.3")));
	TestEqual(TEXT("0.10.10 > 0.10.3 is an upgrade"), Change.Outcome, FString(TEXT("upgraded")));
	TestEqual(TEXT("pending install matched: self_update"), Change.Source, FString(TEXT("self_update")));

	// The pending mark is consumed: a later version change is external.
	Change = ObservePluginVersion(State, TEXT("0.10.9"));
	TestTrue(TEXT("downgrade seen"), Change.bChanged);
	TestEqual(TEXT("downgraded"), Change.Outcome, FString(TEXT("downgraded")));
	TestEqual(TEXT("pending consumed: external"), Change.Source, FString(TEXT("external")));

	// A pending mark for another version than the one that arrived is external.
	RecordPendingUpdate(State, TEXT("0.11.0"));
	Change = ObservePluginVersion(State, TEXT("0.12.0"));
	TestEqual(TEXT("different version than installed: external"), Change.Source, FString(TEXT("external")));
	Change = ObservePluginVersion(State, TEXT("0.12.0"));
	TestFalse(TEXT("pending mark cleared once passed"), Change.bChanged);

	IFileManager::Get().DeleteDirectory(*Dir, /*RequireExists=*/false, /*Tree=*/true);
	return true;
}
