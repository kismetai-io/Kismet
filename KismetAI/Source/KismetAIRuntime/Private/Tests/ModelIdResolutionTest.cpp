// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#include "KismetAIRunSetup.h"
#include "KismetAIProviderProfile.h"
#include "KismetAIAgent.h"
#include "KismetAIDiagnostics.h"
#include "KismetAITelemetryInternal.h"
#include "Misc/AutomationTest.h"
#include "Dom/JsonObject.h"

// A run sends the model the user chose, or is refused with a clear reason.
// Before this, an id the catalog did not know was replaced by the default
// model at settings load, so google + "gemini-nope-1" went to Google as
// claude-opus-5-5.

constexpr auto ModelIdResolutionTestFlags =
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

namespace
{
	FKismetAIAgentConfig ModelConfig(const FString& Model, const FString& ProviderId)
	{
		FKismetAIAgentConfig Config;
		Config.Model = Model;
		Config.ProviderId = ProviderId;
		return Config;
	}

	bool Survives(const TCHAR* Key, const TCHAR* Value)
	{
		auto Body = MakeShared<FJsonObject>();
		Body->SetStringField(Key, Value);
		FString Kept;
		return KismetAIDiagnostics::SafeProjection(Body)->TryGetStringField(Key, Kept) && Kept == Value;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FModelIdResolution_CatalogProfileRefusesUnknownId,
	"KismetAI.ModelIdResolution.CatalogProfileRefusesUnknownId", ModelIdResolutionTestFlags)
bool FModelIdResolution_CatalogProfileRefusesUnknownId::RunTest(const FString& Parameters)
{
	FString Error;
	TestFalse(TEXT("google refuses an id it does not offer"),
		KismetAIRunSetup::ValidateModel(ModelConfig(TEXT("gemini-nope-1"), TEXT("google")), Error));
	TestTrue(TEXT("the error names the refused id"), Error.Contains(TEXT("gemini-nope-1")));
	TestTrue(TEXT("the error says nothing was substituted"), Error.Contains(TEXT("No other model was substituted")));
	TestFalse(TEXT("the error does not name the default model"), Error.Contains(FKismetAIAgentConfig().Model));

	TestFalse(TEXT("google refuses another vendor's catalog model"),
		KismetAIRunSetup::ValidateModel(ModelConfig(TEXT("claude-opus-5-5"), TEXT("google")), Error));
	TestTrue(TEXT("the error names the owning provider"), Error.Contains(TEXT("anthropic")));

	TestFalse(TEXT("legacy selection refuses an unknown id too"),
		KismetAIRunSetup::ValidateModel(ModelConfig(TEXT("gemini-nope-1"), FString()), Error));

	FKismetAIAgentConfig Config = ModelConfig(TEXT("gemini-nope-1"), TEXT("google"));
	FString Code;
	TestFalse(TEXT("admission refuses the run"), KismetAIRunSetup::Prepare(Config, Error, &Code));
	TestEqual(TEXT("admission reports unknown_model"), Code, FString(TEXT("unknown_model")));
	TestEqual(TEXT("admission leaves the user's id in place"), Config.Model, FString(TEXT("gemini-nope-1")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FModelIdResolution_CatalogProfileAcceptsItsModels,
	"KismetAI.ModelIdResolution.CatalogProfileAcceptsItsModels", ModelIdResolutionTestFlags)
bool FModelIdResolution_CatalogProfileAcceptsItsModels::RunTest(const FString& Parameters)
{
	FString Error;
	TestTrue(TEXT("google takes its own catalog id"),
		KismetAIRunSetup::ValidateModel(ModelConfig(TEXT("gemini-3.8-flash"), TEXT("google")), Error));
	TestTrue(TEXT("google takes its catalog alias"),
		KismetAIRunSetup::ValidateModel(ModelConfig(TEXT("gemini"), TEXT("google")), Error));
	TestTrue(TEXT("legacy selection takes a catalog id"),
		KismetAIRunSetup::ValidateModel(ModelConfig(TEXT("claude-opus-5-5"), FString()), Error));

	const FKismetAIAgentConfig Config = ModelConfig(TEXT("gemini-3.8-flash"), TEXT("google"));
	TestEqual(TEXT("the wire id is the chosen id"),
		KismetAIProviders::WireModelId(Config, KismetAIProviders::ResolveProfile(Config)), FString(TEXT("gemini-3.8-flash")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FModelIdResolution_CustomProfileSendsUserId,
	"KismetAI.ModelIdResolution.CustomProfileSendsUserId", ModelIdResolutionTestFlags)
bool FModelIdResolution_CustomProfileSendsUserId::RunTest(const FString& Parameters)
{
	struct FCase { const TCHAR* Provider; const TCHAR* Model; };
	for (const FCase& Case : {
		FCase{TEXT("openrouter"), TEXT("meta/muse-ember-1.1:free")},
		FCase{TEXT("ollama"), TEXT("qwen3:8b")},
		FCase{TEXT("lmstudio"), TEXT("unsloth/gpt-oss-20b-GGUF:UD-Q4_K_X")},
		FCase{TEXT("custom-openai"), TEXT("my-private-model")}})
	{
		const FKismetAIAgentConfig Config = ModelConfig(Case.Model, Case.Provider);
		FString Error;
		TestTrue(FString::Printf(TEXT("%s takes %s"), Case.Provider, Case.Model), KismetAIRunSetup::ValidateModel(Config, Error));
		TestEqual(FString::Printf(TEXT("%s sends %s as typed"), Case.Provider, Case.Model),
			KismetAIProviders::WireModelId(Config, KismetAIProviders::ResolveProfile(Config)), FString(Case.Model));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FModelIdResolution_RefusesNonIds,
	"KismetAI.ModelIdResolution.RefusesNonIds", ModelIdResolutionTestFlags)
bool FModelIdResolution_RefusesNonIds::RunTest(const FString& Parameters)
{
	// Seen in production run rows: a server address typed into the model field.
	FString Error;
	TestFalse(TEXT("a URL is not a model id"),
		KismetAIRunSetup::ValidateModel(ModelConfig(TEXT("http://127.0.0.1:1234"), TEXT("lmstudio")), Error));
	TestTrue(TEXT("the error points at the base URL"), Error.Contains(TEXT("base URL")));
	TestFalse(TEXT("an address glued to an id is not a model id"),
		KismetAIRunSetup::ValidateModel(ModelConfig(TEXT("http://localhost:8888/v1unsloth/gpt-oss-20b"), TEXT("custom-openai")), Error));
	TestFalse(TEXT("an id with spaces is refused"),
		KismetAIRunSetup::ValidateModel(ModelConfig(TEXT("my model"), TEXT("custom-openai")), Error));
	TestFalse(TEXT("an empty id is refused"),
		KismetAIRunSetup::ValidateModel(ModelConfig(TEXT(" "), TEXT("custom-openai")), Error));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FModelIdResolution_RunStartProjection,
	"KismetAI.ModelIdResolution.RunStartProjection", ModelIdResolutionTestFlags)
bool FModelIdResolution_RunStartProjection::RunTest(const FString& Parameters)
{
	// Colon, slash and long ids survive the telemetry allowlist; the model's
	// source and the running plugin version do too; anything else is dropped.
	for (const TCHAR* Model : {TEXT("qwen3:8b"), TEXT("openrouter/deepseek/deepseek-chat"),
		TEXT("unsloth/gpt-oss-20b-GGUF:UD-Q4_K_X"), TEXT("meta/muse-ember-1.1:free"), TEXT("claude-opus-5-5")})
	{
		TestTrue(FString::Printf(TEXT("model %s survives"), Model), Survives(TEXT("model"), Model));
	}
	for (const TCHAR* Source : {TEXT("default"), TEXT("settings"), TEXT("alias"), TEXT("picker"), TEXT("plan"), TEXT("custom"), TEXT("env")})
	{
		TestTrue(FString::Printf(TEXT("model_id_source %s survives"), Source), Survives(TEXT("model_id_source"), Source));
	}
	TestFalse(TEXT("an unknown source is dropped"), Survives(TEXT("model_id_source"), TEXT("typed by hand")));

	auto Body = MakeShared<FJsonObject>();
	Body->SetStringField(TEXT("model"), TEXT("qwen3:8b"));
	Body->SetStringField(TEXT("model_id_source"), TEXT("settings"));
	Body->SetStringField(TEXT("plugin_version"), TEXT("0.10.5"));
	const TSharedPtr<FJsonObject> Projected = KismetAIDiagnostics::SafeProjection(Body);
	TestEqual(TEXT("model is kept"), Projected->GetStringField(TEXT("model")), FString(TEXT("qwen3:8b")));
	TestEqual(TEXT("model_id_source is kept"), Projected->GetStringField(TEXT("model_id_source")), FString(TEXT("settings")));
	TestEqual(TEXT("plugin_version is kept"), Projected->GetStringField(TEXT("plugin_version")), FString(TEXT("0.10.5")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FModelIdResolution_RunEndNamesTheModel,
	"KismetAI.ModelIdResolution.RunEndNamesTheModel", ModelIdResolutionTestFlags)
bool FModelIdResolution_RunEndNamesTheModel::RunTest(const FString& Parameters)
{
	// runs/end is the only request of a run that is refused before its start
	// is reported, and the only one left when the start request is lost. The
	// backend recorded those runs with model 'unknown'. Every final status
	// names the model, whatever characters the id has.
	for (const TCHAR* Status : {TEXT("completed"), TEXT("failed"), TEXT("cancelled")})
	{
		for (const TCHAR* Model : {TEXT("qwen3:8b"), TEXT("openrouter/deepseek/deepseek-chat"),
			TEXT("unsloth/gpt-oss-20b-GGUF:UD-Q4_K_X"), TEXT("claude-opus-5-5")})
		{
			KismetAITelemetry::FRunEndPayload P;
			P.ClientRunId = TEXT("0f8fad5b-d9cb-469f-a165-70867728950e");
			P.EndedAt = FDateTime::UtcNow();
			P.Status = Status;
			P.StopReason = TEXT("aborted");
			P.Model = Model;
			P.ModelIdSource = TEXT("custom");
			P.PluginVersion = TEXT("0.10.6");
			const TSharedPtr<FJsonObject> Sent = KismetAIDiagnostics::SafeProjection(KismetAITelemetryInternal::BuildRunEndBody(P));
			const FString What = FString::Printf(TEXT("%s run on %s"), Status, Model);
			TestEqual(What + TEXT(": model"), Sent->GetStringField(TEXT("model")), FString(Model));
			TestEqual(What + TEXT(": model_id_source"), Sent->GetStringField(TEXT("model_id_source")), FString(TEXT("custom")));
			TestEqual(What + TEXT(": plugin_version"), Sent->GetStringField(TEXT("plugin_version")), FString(TEXT("0.10.6")));
			TestEqual(What + TEXT(": status"), Sent->GetStringField(TEXT("status")), FString(Status));
		}
	}

	// No model known: the field is left out, never sent empty.
	KismetAITelemetry::FRunEndPayload Bare;
	Bare.ClientRunId = TEXT("0f8fad5b-d9cb-469f-a165-70867728950e");
	Bare.Status = TEXT("failed");
	TestFalse(TEXT("an unset model is not sent"), KismetAITelemetryInternal::BuildRunEndBody(Bare)->HasField(TEXT("model")));
	return true;
}
