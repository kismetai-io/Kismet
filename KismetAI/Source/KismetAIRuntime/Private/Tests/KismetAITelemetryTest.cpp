// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#include "KismetAITelemetryInternal.h"
#include "KismetAITelemetry.h"
#include "KismetAIAgent.h"
#include "KismetAIDiagnostics.h"
#include "KismetAIProviderProfile.h"
#include "Dom/JsonObject.h"
#include "Misc/AutomationTest.h"

constexpr auto KismetAITelemetryTestFlags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

// ─────────────────────────────────────────────────────────────────────────────
// CategoryForEventType — must stay in sync with categoryFor() in
// app/api/v1/telemetry/events/route.ts. If you add an event.type on the
// plugin side, add it both here AND in the backend mapping.
// ─────────────────────────────────────────────────────────────────────────────

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_CategoryForEventType, "KismetAI.Telemetry.CategoryForEventType", KismetAITelemetryTestFlags)

bool FTelemetry_CategoryForEventType::RunTest(const FString& Parameters)
{
	using KismetAITelemetryInternal::CategoryForEventType;
	using KismetAITelemetryInternal::ECategory;

	TestEqual(TEXT("tool_call routes to ToolCalls"),
		(uint8)CategoryForEventType(TEXT("tool_call")), (uint8)ECategory::ToolCalls);

	TestEqual(TEXT("log_warning routes to Errors"),
		(uint8)CategoryForEventType(TEXT("log_warning")), (uint8)ECategory::Errors);
	TestEqual(TEXT("log_error routes to Errors"),
		(uint8)CategoryForEventType(TEXT("log_error")), (uint8)ECategory::Errors);
	TestEqual(TEXT("api_error routes to Errors"),
		(uint8)CategoryForEventType(TEXT("api_error")), (uint8)ECategory::Errors);
	TestEqual(TEXT("t3d_inject_error routes to Errors"),
		(uint8)CategoryForEventType(TEXT("t3d_inject_error")), (uint8)ECategory::Errors);
	TestEqual(TEXT("compile_error routes to Errors"),
		(uint8)CategoryForEventType(TEXT("compile_error")), (uint8)ECategory::Errors);

	// Heartbeats must remain Always — privacy claim depends on these being
	// the only events that flow with all four categories off.
	TestEqual(TEXT("plugin_loaded routes to Always"),
		(uint8)CategoryForEventType(TEXT("plugin_loaded")), (uint8)ECategory::Always);
	TestEqual(TEXT("plugin_unloaded routes to Always"),
		(uint8)CategoryForEventType(TEXT("plugin_unloaded")), (uint8)ECategory::Always);

	// Activation funnel events are usage telemetry: consent-gated, never Always.
	for (const TCHAR* Type : { TEXT("panel_opened"), TEXT("provider_configured"), TEXT("run_blocked") })
	{
		TestEqual(FString::Printf(TEXT("%s routes to Runs"), Type),
			(uint8)CategoryForEventType(Type), (uint8)ECategory::Runs);
	}

	// Unknown event types fall through to Always. Server-side categoryFor()
	// does the same — both sides default to letting unknown events through.
	TestEqual(TEXT("unknown event type defaults to Always"),
		(uint8)CategoryForEventType(TEXT("future_event_type_xyz")), (uint8)ECategory::Always);
	TestEqual(TEXT("empty event type defaults to Always"),
		(uint8)CategoryForEventType(TEXT("")), (uint8)ECategory::Always);

	return true;
}

// ─────────────────────────────────────────────────────────────────────────────
// SanitizeForTelemetryWithRoots — defence-in-depth scrubber that strips
// absolute filesystem paths, home dirs, and ../-traversal patterns from
// diagnostic strings before they enter the telemetry stream.
//
// Tests pin ProjectDir + HomeDir to fixed values so behaviour is
// reproducible across machines and CI.
// ─────────────────────────────────────────────────────────────────────────────

namespace
{
	const FString kProject = TEXT("/Users/alice/projects/MyProject/");
	const FString kHome    = TEXT("/Users/alice");
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_Sanitize_Passthrough, "KismetAI.Telemetry.Sanitize.Passthrough", KismetAITelemetryTestFlags)
bool FTelemetry_Sanitize_Passthrough::RunTest(const FString& Parameters)
{
	using KismetAITelemetryInternal::SanitizeForTelemetryWithRoots;

	TestEqual(TEXT("empty string"),
		SanitizeForTelemetryWithRoots(TEXT(""), kProject, kHome), FString(TEXT("")));

	const FString Innocuous = TEXT("compile failed: pin 'execute' not found on node K2Node_0");
	TestEqual(TEXT("innocuous diagnostic untouched"),
		SanitizeForTelemetryWithRoots(Innocuous, kProject, kHome), Innocuous);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_Sanitize_ProjectDir, "KismetAI.Telemetry.Sanitize.ProjectDir", KismetAITelemetryTestFlags)
bool FTelemetry_Sanitize_ProjectDir::RunTest(const FString& Parameters)
{
	using KismetAITelemetryInternal::SanitizeForTelemetryWithRoots;

	const FString Input  = TEXT("Failed to read /Users/alice/projects/MyProject/Saved/Logs/foo.log");
	const FString Output = SanitizeForTelemetryWithRoots(Input, kProject, kHome);

	TestFalse(TEXT("alice gone from output"), Output.Contains(TEXT("alice")));
	TestTrue(TEXT("ProjectDir marker present"), Output.Contains(TEXT("<ProjectDir>/")));
	TestTrue(TEXT("relative tail preserved"), Output.Contains(TEXT("Saved/Logs/foo.log")));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_Sanitize_HomeDir, "KismetAI.Telemetry.Sanitize.HomeDir", KismetAITelemetryTestFlags)
bool FTelemetry_Sanitize_HomeDir::RunTest(const FString& Parameters)
{
	using KismetAITelemetryInternal::SanitizeForTelemetryWithRoots;

	// HomeDir prefix replacement triggers when the path does not start with
	// ProjectDir (which is a longer match). Use a sibling path under the
	// user's home that is NOT inside the project.
	const FString Input  = TEXT("Cannot open /Users/alice/Downloads/sample.uasset");
	const FString Output = SanitizeForTelemetryWithRoots(Input, kProject, kHome);

	TestFalse(TEXT("alice gone from output"), Output.Contains(TEXT("alice")));
	TestTrue(TEXT("Home marker present"), Output.Contains(TEXT("<Home>")));
	TestTrue(TEXT("relative tail preserved"), Output.Contains(TEXT("Downloads/sample.uasset")));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_Sanitize_RelativeTraversal, "KismetAI.Telemetry.Sanitize.RelativeTraversal", KismetAITelemetryTestFlags)
bool FTelemetry_Sanitize_RelativeTraversal::RunTest(const FString& Parameters)
{
	using KismetAITelemetryInternal::SanitizeForTelemetryWithRoots;

	// The pattern UE actually emitted in the original session leak. Note the
	// inputs deliberately use a username different from kHome so we can be
	// sure the traversal rule fires (not the HomeDir prefix rule).
	const FString Input  = TEXT("Failed to load session file: ../../../../../../bob/projects/Foo/Saved/KismetAI/sessions/abc.jsonl");
	const FString Output = SanitizeForTelemetryWithRoots(Input, kProject, kHome);

	TestFalse(TEXT("traversal segment removed"),
		Output.Contains(TEXT("../../../../../../bob")));
	TestTrue(TEXT("home marker substituted"), Output.Contains(TEXT("<Home>")));
	TestTrue(TEXT("relative tail preserved"),
		Output.Contains(TEXT("/projects/Foo/Saved/KismetAI/sessions/abc.jsonl")));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_Sanitize_AbsoluteUsersFallback, "KismetAI.Telemetry.Sanitize.AbsoluteUsersFallback", KismetAITelemetryTestFlags)
bool FTelemetry_Sanitize_AbsoluteUsersFallback::RunTest(const FString& Parameters)
{
	using KismetAITelemetryInternal::SanitizeForTelemetryWithRoots;

	// Path for a DIFFERENT user, so neither ProjectDir nor HomeDir prefix
	// matches. The /Users/<name> absolute-fallback rule should still fire.
	const FString Input  = TEXT("Cannot read /Users/bob/secret/file.txt");
	const FString Output = SanitizeForTelemetryWithRoots(Input, kProject, kHome);

	TestFalse(TEXT("bob gone"), Output.Contains(TEXT("bob")));
	TestTrue(TEXT("Home marker present"), Output.Contains(TEXT("<Home>")));
	TestTrue(TEXT("tail preserved"), Output.Contains(TEXT("/secret/file.txt")));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_Sanitize_LinuxHome, "KismetAI.Telemetry.Sanitize.LinuxHome", KismetAITelemetryTestFlags)
bool FTelemetry_Sanitize_LinuxHome::RunTest(const FString& Parameters)
{
	using KismetAITelemetryInternal::SanitizeForTelemetryWithRoots;

	const FString Input  = TEXT("stat failed on /home/dev/code/MyProject/Saved/foo");
	const FString Output = SanitizeForTelemetryWithRoots(Input, kProject, kHome);

	TestFalse(TEXT("dev gone"), Output.Contains(TEXT("dev/code")));
	TestTrue(TEXT("Home marker present"), Output.Contains(TEXT("<Home>")));
	TestTrue(TEXT("tail preserved"), Output.Contains(TEXT("/code/MyProject/Saved/foo")));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_Sanitize_WindowsHome, "KismetAI.Telemetry.Sanitize.WindowsHome", KismetAITelemetryTestFlags)
bool FTelemetry_Sanitize_WindowsHome::RunTest(const FString& Parameters)
{
	using KismetAITelemetryInternal::SanitizeForTelemetryWithRoots;

	const FString Input  = TEXT("Win path: C:\\Users\\carol\\Projects\\Foo\\Saved\\log.txt");
	const FString Output = SanitizeForTelemetryWithRoots(Input, kProject, kHome);

	TestFalse(TEXT("carol gone"), Output.Contains(TEXT("carol")));
	TestTrue(TEXT("Home marker present"), Output.Contains(TEXT("<Home>")));
	// Tail after the user segment is preserved (backslash-separated).
	TestTrue(TEXT("tail preserved"), Output.Contains(TEXT("Projects\\Foo\\Saved\\log.txt")));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_Sanitize_WindowsForwardSlashHome, "KismetAI.Telemetry.Sanitize.WindowsForwardSlashHome", KismetAITelemetryTestFlags)
bool FTelemetry_Sanitize_WindowsForwardSlashHome::RunTest(const FString& Parameters)
{
	using KismetAITelemetryInternal::SanitizeForTelemetryWithRoots;

	// UE sometimes normalises Windows paths to forward slashes; the rule
	// matches both separators.
	const FString Input  = TEXT("Path C:/Users/carol/AppData/Local/foo");
	const FString Output = SanitizeForTelemetryWithRoots(Input, kProject, kHome);

	TestFalse(TEXT("carol gone"), Output.Contains(TEXT("carol")));
	TestTrue(TEXT("Home marker present"), Output.Contains(TEXT("<Home>")));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_Sanitize_MultipleHits, "KismetAI.Telemetry.Sanitize.MultipleHits", KismetAITelemetryTestFlags)
bool FTelemetry_Sanitize_MultipleHits::RunTest(const FString& Parameters)
{
	using KismetAITelemetryInternal::SanitizeForTelemetryWithRoots;

	const FString Input  = TEXT("copy /Users/bob/a.txt -> /Users/bob/b.txt failed");
	const FString Output = SanitizeForTelemetryWithRoots(Input, kProject, kHome);

	TestFalse(TEXT("no bob anywhere"), Output.Contains(TEXT("bob")));

	// Two replacement sites — count the Home marker.
	int32 Count = 0;
	int32 From = 0;
	while (true)
	{
		const int32 At = Output.Find(TEXT("<Home>"), ESearchCase::CaseSensitive, ESearchDir::FromStart, From);
		if (At == INDEX_NONE) break;
		Count++;
		From = At + 1;
	}
	TestEqual(TEXT("both paths replaced"), Count, 2);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_Sanitize_EmptyRoots, "KismetAI.Telemetry.Sanitize.EmptyRoots", KismetAITelemetryTestFlags)
bool FTelemetry_Sanitize_EmptyRoots::RunTest(const FString& Parameters)
{
	using KismetAITelemetryInternal::SanitizeForTelemetryWithRoots;

	// Empty roots → only the absolute-pattern rules fire. Prefix replacement
	// is skipped (replacing an empty string would corrupt the message).
	const FString Input  = TEXT("read /Users/eve/foo");
	const FString Output = SanitizeForTelemetryWithRoots(Input, FString(), FString());

	TestFalse(TEXT("eve gone via absolute rule"), Output.Contains(TEXT("eve")));
	TestTrue(TEXT("Home marker present"), Output.Contains(TEXT("<Home>")));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_Sanitize_QuotedPathTerminator, "KismetAI.Telemetry.Sanitize.QuotedPathTerminator", KismetAITelemetryTestFlags)
bool FTelemetry_Sanitize_QuotedPathTerminator::RunTest(const FString& Parameters)
{
	using KismetAITelemetryInternal::SanitizeForTelemetryWithRoots;

	// A JSON-embedded path: the regex must stop at the closing quote rather
	// than swallowing it. The character class in the rule excludes /, \s, ".
	const FString Input  = TEXT("{\"path\":\"/Users/dave/foo.txt\"}");
	const FString Output = SanitizeForTelemetryWithRoots(Input, kProject, kHome);

	TestFalse(TEXT("dave gone"), Output.Contains(TEXT("dave")));
	TestTrue(TEXT("Home marker present"), Output.Contains(TEXT("<Home>")));
	TestTrue(TEXT("JSON quoting preserved"), Output.Contains(TEXT("foo.txt\"}")));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_Sanitize_OriginalLeakRepro, "KismetAI.Telemetry.Sanitize.OriginalLeakRepro", KismetAITelemetryTestFlags)
bool FTelemetry_Sanitize_OriginalLeakRepro::RunTest(const FString& Parameters)
{
	using KismetAITelemetryInternal::SanitizeForTelemetryWithRoots;

	// Verbatim repro of the leak that motivated this work, with username
	// substituted so the test is portable across machines.
	const FString Input  = TEXT("Failed to load session file: ../../../../../../alice/projects/KismetAI/test/ue57/Saved/KismetAI/sessions/f50cc896-4b40-6425-3e11-a1b13aae990e.jsonl");
	const FString Output = SanitizeForTelemetryWithRoots(Input, kProject, kHome);

	TestFalse(TEXT("no traversal prefix"), Output.Contains(TEXT("../../../../../../alice")));
	TestFalse(TEXT("no username"), Output.Contains(TEXT("alice")));
	TestTrue(TEXT("Home marker present"), Output.Contains(TEXT("<Home>")));
	TestTrue(TEXT("session UUID preserved"),
		Output.Contains(TEXT("f50cc896-4b40-6425-3e11-a1b13aae990e.jsonl")));

	return true;
}

// ─────────────────────────────────────────────────────────────────────────────
// Telemetry consent mirror — UpdateConsent makes the state "known" and stores
// the acknowledged value. The tri-state contract (unknown never reads as
// not-consented) is what keeps the UI from gating on an unconfirmed default,
// so both transitions must be observable.
// ─────────────────────────────────────────────────────────────────────────────

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_Consent_UpdateMirror, "KismetAI.Telemetry.Consent.UpdateMirror", KismetAITelemetryTestFlags)
bool FTelemetry_Consent_UpdateMirror::RunTest(const FString& Parameters)
{
	// Server says "acknowledged" → known + consented.
	KismetAITelemetry::UpdateConsent(true);
	TestTrue(TEXT("consent is known after a server-confirmed value"), KismetAITelemetry::IsConsentKnown());
	TestTrue(TEXT("consented mirrors true"), KismetAITelemetry::HasConsented());

	// Server says "not acknowledged" → still known, but not consented (this is
	// the state that triggers the consent notice in the UI).
	KismetAITelemetry::UpdateConsent(false);
	TestTrue(TEXT("consent remains known"), KismetAITelemetry::IsConsentKnown());
	TestFalse(TEXT("consented mirrors false"), KismetAITelemetry::HasConsented());

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_Secrets, "KismetAI.Telemetry.Sanitize.Secrets", KismetAITelemetryTestFlags)
bool FTelemetry_Secrets::RunTest(const FString& Parameters)
{
	const TArray<FString> Inputs = {
		TEXT("Authorization: Bearer fake-header-secret"),
		TEXT("https://user:fake-password@host/v1?api_key=fake-query-secret"),
		TEXT("{\"error\":{\"headers\":{\"x-api-key\":\"fake-nested-secret\"}}}"),
		TEXT("failed /private/tmp/fake-scratch-secret/curl.cfg")
	};
	for (const FString& Input : Inputs)
	{
		const FString Safe = KismetAITelemetryInternal::SanitizeForTelemetryWithRoots(Input, FString(), FString());
		TestFalse(TEXT("credentials, URLs and temporary paths are removed"), Safe.Contains(TEXT("fake-")));
	}
	return true;
}

// ─────────────────────────────────────────────────────────────────────────────
// Activation funnel: panel_opened, provider_configured, run_blocked. The
// server mirrors these types and values; the projection must keep them.
// ─────────────────────────────────────────────────────────────────────────────

namespace KismetAIActivationTest
{
	TSharedPtr<FJsonObject> ProjectEvent(const FString& Type, const FString& Key, const FString& Value)
	{
		TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
		if (!Key.IsEmpty()) Payload->SetStringField(Key, Value);
		TSharedPtr<FJsonObject> Body = MakeShared<FJsonObject>();
		Body->SetStringField(TEXT("type"), Type);
		Body->SetObjectField(TEXT("payload"), Payload);
		return KismetAIDiagnostics::SafeProjection(Body);
	}

	FString PayloadString(const TSharedPtr<FJsonObject>& Projected, const FString& Key)
	{
		const TSharedPtr<FJsonObject>* Payload = nullptr;
		FString Value;
		if (Projected.IsValid() && Projected->TryGetObjectField(TEXT("payload"), Payload) && Payload && Payload->IsValid())
		{
			(*Payload)->TryGetStringField(Key, Value);
		}
		return Value;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_Activation_Projection, "KismetAI.Telemetry.Activation.Projection", KismetAITelemetryTestFlags)

bool FTelemetry_Activation_Projection::RunTest(const FString& Parameters)
{
	using namespace KismetAIActivationTest;

	const TSharedPtr<FJsonObject> Opened = ProjectEvent(TEXT("panel_opened"), FString(), FString());
	TestEqual(TEXT("panel_opened keeps its type"), Opened->GetStringField(TEXT("type")), FString(TEXT("panel_opened")));

	// Every shipped provider profile id survives, so a new profile cannot ship unallowlisted.
	const TArray<FKismetAIProviderProfile>& Profiles = FKismetAIProviderRegistry::Get().GetProfiles();
	TestTrue(TEXT("provider registry is loaded"), Profiles.Num() >= 12);
	for (const FKismetAIProviderProfile& Profile : Profiles)
	{
		const TSharedPtr<FJsonObject> Projected = ProjectEvent(TEXT("provider_configured"), TEXT("provider"), Profile.Id);
		TestEqual(FString::Printf(TEXT("provider_configured keeps its type for %s"), *Profile.Id),
			Projected->GetStringField(TEXT("type")), FString(TEXT("provider_configured")));
		TestEqual(FString::Printf(TEXT("provider %s survives"), *Profile.Id), PayloadString(Projected, TEXT("provider")), Profile.Id);
	}

	for (const TCHAR* Code : { TEXT("invalid_settings"), TEXT("provider_unavailable"), TEXT("invalid_run_config"),
		TEXT("provider_confirmation_required"), TEXT("skill_unavailable"), TEXT("missing_api_key"), TEXT("unknown_model") })
	{
		const TSharedPtr<FJsonObject> Projected = ProjectEvent(TEXT("run_blocked"), TEXT("failure_code"), Code);
		TestEqual(FString::Printf(TEXT("run_blocked keeps its type for %s"), Code),
			Projected->GetStringField(TEXT("type")), FString(TEXT("run_blocked")));
		TestEqual(FString::Printf(TEXT("failure_code %s survives"), Code), PayloadString(Projected, TEXT("failure_code")), FString(Code));
	}

	// Free-form or unknown values never pass.
	TestTrue(TEXT("unknown provider is dropped"),
		PayloadString(ProjectEvent(TEXT("provider_configured"), TEXT("provider"), TEXT("my-private-gateway")), TEXT("provider")).IsEmpty());
	TestTrue(TEXT("a base URL in provider is dropped"),
		PayloadString(ProjectEvent(TEXT("provider_configured"), TEXT("provider"), TEXT("https://llm.internal.example")), TEXT("provider")).IsEmpty());
	TestTrue(TEXT("unknown failure code is dropped"),
		PayloadString(ProjectEvent(TEXT("run_blocked"), TEXT("failure_code"), TEXT("No Anthropic API key configured")), TEXT("failure_code")).IsEmpty());
	TestFalse(TEXT("unknown event type is dropped"),
		ProjectEvent(TEXT("panel_closed_xyz"), FString(), FString())->HasField(TEXT("type")));

	// run_blocked says where the run was asked for: the panel or the HTTP run routes.
	for (const TCHAR* EntryPoint : { TEXT("panel"), TEXT("http") })
	{
		TestEqual(FString::Printf(TEXT("entry_point %s survives"), EntryPoint),
			PayloadString(ProjectEvent(TEXT("run_blocked"), TEXT("entry_point"), EntryPoint), TEXT("entry_point")), FString(EntryPoint));
	}
	TestTrue(TEXT("unknown entry_point is dropped"),
		PayloadString(ProjectEvent(TEXT("run_blocked"), TEXT("entry_point"), TEXT("127.0.0.1:8323")), TEXT("entry_point")).IsEmpty());
	return true;
}

// log_warning/log_error keep the plugin log category that produced them, so the
// noisy sources can be told apart server-side. Never the message, never another
// plugin's or the engine's category.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_LogCategory_Projection, "KismetAI.Telemetry.LogCategory.Projection", KismetAITelemetryTestFlags)

bool FTelemetry_LogCategory_Projection::RunTest(const FString& Parameters)
{
	using namespace KismetAIActivationTest;
	for (const TCHAR* Category : { TEXT("LogKismetAI"), TEXT("LogKismetAIHttpTransport"), TEXT("LogKismetAIAgent") })
	{
		const TSharedPtr<FJsonObject> Projected = ProjectEvent(TEXT("log_error"), TEXT("category"), Category);
		TestEqual(FString::Printf(TEXT("log_error keeps its type for %s"), Category),
			Projected->GetStringField(TEXT("type")), FString(TEXT("log_error")));
		TestEqual(FString::Printf(TEXT("category %s survives"), Category), PayloadString(Projected, TEXT("category")), FString(Category));
	}
	for (const TCHAR* Category : { TEXT("LogTemp"), TEXT("LogBlueprint"), TEXT("LogKismetAI Users/someone"), TEXT("LogKismetAI/../x") })
	{
		TestTrue(FString::Printf(TEXT("category '%s' is dropped"), Category),
			PayloadString(ProjectEvent(TEXT("log_error"), TEXT("category"), Category), TEXT("category")).IsEmpty());
	}
	TestTrue(TEXT("the log message is still dropped"),
		PayloadString(ProjectEvent(TEXT("log_error"), TEXT("message"), TEXT("HttpListener unable to bind")), TEXT("message")).IsEmpty());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_Activation_ConfiguredProviders, "KismetAI.Telemetry.Activation.ConfiguredProviders", KismetAITelemetryTestFlags)

bool FTelemetry_Activation_ConfiguredProviders::RunTest(const FString& Parameters)
{
	using KismetAITelemetryInternal::ConfiguredProviders;

	FKismetAIAgentConfig Before;
	Before.Model = TEXT("claude-sonnet-4-6");
	Before.ApiKey = TEXT("fixture-anthropic-key");

	TestEqual(TEXT("no change configures nothing"), ConfiguredProviders(Before, Before).Num(), 0);

	FKismetAIAgentConfig Unrelated = Before;
	Unrelated.MaxSteps = Before.MaxSteps + 1;
	TestEqual(TEXT("unrelated setting configures nothing"), ConfiguredProviders(Before, Unrelated).Num(), 0);

	FKismetAIAgentConfig Local = Before;
	Local.ProviderId = TEXT("ollama");
	Local.Model = TEXT("qwen3:32b");
	TestTrue(TEXT("switching to a keyless local profile configures it"), ConfiguredProviders(Before, Local) == TArray<FString>{ TEXT("ollama") });

	FKismetAIAgentConfig NoKey = Before;
	NoKey.ProviderId = TEXT("custom-openai");
	NoKey.Model = TEXT("fixture-model");
	TestEqual(TEXT("switching to a profile without a key configures nothing"), ConfiguredProviders(Before, NoKey).Num(), 0);

	FKismetAIAgentConfig KeySaved = Before;
	KismetAIProviders::SetApiKey(KeySaved, TEXT("custom-openai"), TEXT("fixture-custom-key"));
	TestTrue(TEXT("saving another profile's key configures that profile"), ConfiguredProviders(Before, KeySaved) == TArray<FString>{ TEXT("custom-openai") });

	FKismetAIAgentConfig KeyCleared = Before;
	KeyCleared.ApiKey.Empty();
	TestEqual(TEXT("clearing a key configures nothing"), ConfiguredProviders(Before, KeyCleared).Num(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTelemetry_Activation_ClaimOnce, "KismetAI.Telemetry.Activation.ClaimOnce", KismetAITelemetryTestFlags)

bool FTelemetry_Activation_ClaimOnce::RunTest(const FString& Parameters)
{
	using namespace KismetAITelemetryInternal;
	const FString Key = TEXT("activation_claim_test:") + FGuid::NewGuid().ToString();
	TestTrue(TEXT("first claim succeeds"), ClaimOnce(Key));
	TestFalse(TEXT("second claim in the same session is refused"), ClaimOnce(Key));
	TestTrue(TEXT("a different key is independent"), ClaimOnce(Key + TEXT("-other")));
	return true;
}
