// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

// Golden request bodies for the Claude 5.5 models.
//
// The bodies below were recorded from requests the Messages API accepted (HTTP 200) for
// claude-opus-5-5, claude-sonnet-5-5 and claude-haiku-5-5 on 2026-12-23, with the system
// prompt, tools and messages replaced by small fixed ones. A request that differs from them
// in any field, including one that is added, fails here before it can fail at the provider.
// Field-by-field tests of the same shape live in KismetAI.ModelCatalog.*; this file pins the
// whole body, so an unexpected extra parameter is caught too.

#include "KismetAIAgent.h"
#include "KismetAIAgentTypes.h"
#include "KismetAIAnthropicProvider.h"
#include "KismetAILLMProvider.h"
#include "KismetAIProviderProfile.h"
#include "Misc/AutomationTest.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

constexpr auto AnthropicRequestGoldenTestFlags =
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

namespace
{
	// One tool turn with a signed thinking block: what every request after the first carries.
	const TCHAR* GoldenMessages = TEXT(R"JSON([
		{"role":"user","content":"Add a Print String node."},
		{"role":"assistant","content":[
			{"type":"thinking","thinking":"Read the graph first.","signature":"sig-1"},
			{"type":"text","text":"Reading the graph."},
			{"type":"tool_use","id":"toolu_1","name":"read_blueprint","input":{"blueprint":"/Game/BP_Test"}}]},
		{"role":"user","content":[
			{"type":"tool_result","tool_use_id":"toolu_1","content":"EventGraph: 1 node"}]}
	])JSON");

	const TCHAR* GoldenTools = TEXT(R"JSON([
		{"name":"read_blueprint","description":"Read a Blueprint graph.",
		 "input_schema":{"type":"object","properties":{"blueprint":{"type":"string"}},"required":["blueprint"]},
		 "cache_control":{"type":"ephemeral"}}
	])JSON");

	// %MODEL%, %EFFORT% and %EXTRA% are filled in per case. Everything else is fixed.
	const TCHAR* GoldenClaudeBody = TEXT(R"JSON({
		"model":"%MODEL%",
		"max_tokens":16384,
		"stream":true,
		"thinking":{"type":"adaptive","display":"summarized","block_binding":{"prefix_mismatch_behavior":"drop_block"}},
		%EXTRA%
		"output_config":{"effort":"%EFFORT%"},
		"system":[{"type":"text","text":"You edit Blueprints.","cache_control":{"type":"ephemeral"}}],
		"tools":[
			{"name":"read_blueprint","description":"Read a Blueprint graph.",
			 "input_schema":{"type":"object","properties":{"blueprint":{"type":"string"}},"required":["blueprint"]},
			 "cache_control":{"type":"ephemeral"}}],
		"messages":[
			{"role":"user","content":"Add a Print String node."},
			{"role":"assistant","content":[
				{"type":"thinking","thinking":"Read the graph first.","signature":"sig-1"},
				{"type":"text","text":"Reading the graph."},
				{"type":"tool_use","id":"toolu_1","name":"read_blueprint","input":{"blueprint":"/Game/BP_Test"}}]},
			{"role":"user","content":[
				{"type":"tool_result","tool_use_id":"toolu_1","content":"EventGraph: 1 node","cache_control":{"type":"ephemeral"}}]}
		]
	})JSON");

	// A compatible host with a model the catalog does not know gets no Claude-only field.
	const TCHAR* GoldenUnknownCustomBody = TEXT(R"JSON({
		"model":"my-local-model",
		"max_tokens":16384,
		"stream":true,
		"system":[{"type":"text","text":"You edit Blueprints."}],
		"tools":[
			{"name":"read_blueprint","description":"Read a Blueprint graph.",
			 "input_schema":{"type":"object","properties":{"blueprint":{"type":"string"}},"required":["blueprint"]},
			 "cache_control":{"type":"ephemeral"}}],
		"messages":[
			{"role":"user","content":"Add a Print String node."},
			{"role":"assistant","content":[
				{"type":"thinking","thinking":"Read the graph first.","signature":"sig-1"},
				{"type":"text","text":"Reading the graph."},
				{"type":"tool_use","id":"toolu_1","name":"read_blueprint","input":{"blueprint":"/Game/BP_Test"}}]},
			{"role":"user","content":[
				{"type":"tool_result","tool_use_id":"toolu_1","content":"EventGraph: 1 node"}]}
		]
	})JSON");

	TArray<TSharedPtr<FJsonValue>> ParseArray(const TCHAR* Json)
	{
		TArray<TSharedPtr<FJsonValue>> Out;
		FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(FString(Json)), Out);
		return Out;
	}

	FString Condensed(const TSharedPtr<FJsonObject>& Object)
	{
		FString Out;
		const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
			TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Out);
		FJsonSerializer::Serialize(Object.ToSharedRef(), Writer);
		return Out;
	}

	FString ClaudeGolden(const TCHAR* Model, const TCHAR* Effort, const TCHAR* Extra = TEXT(""))
	{
		return FString(GoldenClaudeBody)
			.Replace(TEXT("%MODEL%"), Model)
			.Replace(TEXT("%EFFORT%"), Effort)
			.Replace(TEXT("%EXTRA%"), Extra);
	}

	FKismetAIAgentConfig GoldenConfig(const TCHAR* Model, const TCHAR* ProviderId)
	{
		FKismetAIAgentConfig Cfg;
		Cfg.Model = Model;
		Cfg.ProviderId = ProviderId;
		Cfg.ApiKey = TEXT("golden-test-key");
		Cfg.ProviderKeys.Add(TEXT("custom-anthropic"), TEXT("golden-test-key"));
		Cfg.MaxTokens = 16384;
		Cfg.ThinkingMode = EThinkingMode::Adaptive;
		Cfg.EffortLevel = EEffortLevel::Medium;
		return Cfg;
	}

	struct FGoldenRequest
	{
		TSharedPtr<FJsonObject> Body;
		TArray<FString> Headers;
	};

	FGoldenRequest BuildRequest(const FKismetAIAgentConfig& Cfg)
	{
		const FAnthropicProvider Provider(KismetAIProviders::ResolveProfile(Cfg));
		FGoldenRequest Out;
		FLLMRequestShape Shape;
		Out.Body = Provider.BuildRequestBody(Cfg, KismetAIAgentCodec::FromAnthropicArray(ParseArray(GoldenMessages)),
			ParseArray(GoldenTools), TEXT("You edit Blueprints."), Shape);
		Out.Headers = Provider.GetExtraCurlHeaders(Cfg, Shape);
		return Out;
	}

	// The API compares parsed JSON, so key order is not part of the contract.
	void ExpectBody(FAutomationTestBase& Test, const FString& Label, const TSharedPtr<FJsonObject>& Actual, const FString& GoldenJson)
	{
		TSharedPtr<FJsonObject> Golden;
		if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(GoldenJson), Golden) || !Golden.IsValid())
		{
			Test.AddError(Label + TEXT(": the golden body is not valid JSON"));
			return;
		}
		if (!Actual.IsValid() || !FJsonValue::CompareEqual(FJsonValueObject(Actual), FJsonValueObject(Golden)))
		{
			Test.AddError(FString::Printf(TEXT("%s: request body differs from the golden body.\n  actual: %s\n  golden: %s"),
				*Label, Actual.IsValid() ? *Condensed(Actual) : TEXT("<null>"), *Condensed(Golden)));
		}
	}

	void ExpectHeader(FAutomationTestBase& Test, const FString& Label, const TArray<FString>& Headers, const TCHAR* Header, bool bExpected = true)
	{
		Test.TestEqual(FString::Printf(TEXT("%s: header '%s'"), *Label, Header), Headers.Contains(FString(Header)), bExpected);
	}

	bool HasHeaderNamed(const TArray<FString>& Headers, const TCHAR* Name)
	{
		return Headers.ContainsByPredicate([Name](const FString& H) { return H.StartsWith(FString(Name) + TEXT(":")); });
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAnthropicRequestGolden_Claude55,
	"KismetAI.Provider.AnthropicRequestGolden.Claude55", AnthropicRequestGoldenTestFlags)
bool FAnthropicRequestGolden_Claude55::RunTest(const FString& Parameters)
{
	for (const TCHAR* Model : { TEXT("claude-opus-5-5"), TEXT("claude-sonnet-5-5"), TEXT("claude-haiku-5-5") })
	{
		const FGoldenRequest Request = BuildRequest(GoldenConfig(Model, TEXT("anthropic")));
		ExpectBody(*this, Model, Request.Body, ClaudeGolden(Model, TEXT("medium")));
		ExpectHeader(*this, Model, Request.Headers, TEXT("x-api-key: golden-test-key"));
		ExpectHeader(*this, Model, Request.Headers, TEXT("anthropic-version: 2023-06-01"));
		ExpectHeader(*this, Model, Request.Headers, TEXT("anthropic-beta: thinking-binding-controls-2026-08-01"));
		TestEqual(FString(Model) + TEXT(": no header beyond key, version and beta"), Request.Headers.Num(), 3);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAnthropicRequestGolden_SettingsThatMustNotChangeTheBody,
	"KismetAI.Provider.AnthropicRequestGolden.ThinkingSettingAndTemperature", AnthropicRequestGoldenTestFlags)
bool FAnthropicRequestGolden_SettingsThatMustNotChangeTheBody::RunTest(const FString& Parameters)
{
	// These models answer 400 to thinking:{type:"disabled"}, to a budget (type:"enabled")
	// and to a non-default temperature. The panel's thinking switch still has Off, a saved
	// setting can still say Budget (run setup refuses that one before any request), and the
	// config still carries a temperature, so none of the three may reach the request.
	for (const TCHAR* Model : { TEXT("claude-opus-5-5"), TEXT("claude-sonnet-5-5"), TEXT("claude-haiku-5-5") })
	{
		for (const EThinkingMode Mode : { EThinkingMode::Disabled, EThinkingMode::Enabled, EThinkingMode::Adaptive })
		{
			FKismetAIAgentConfig Cfg = GoldenConfig(Model, TEXT("anthropic"));
			Cfg.ThinkingMode = Mode;
			Cfg.ThinkingBudgetTokens = 8000;
			Cfg.Temperature = 0.2f;
			const FString Label = FString::Printf(TEXT("%s thinking=%s"), Model, *FKismetAIAgent::ThinkingModeToString(Mode));
			const FGoldenRequest Request = BuildRequest(Cfg);
			ExpectBody(*this, Label, Request.Body, ClaudeGolden(Model, TEXT("medium")));
			ExpectHeader(*this, Label, Request.Headers, TEXT("anthropic-beta: thinking-binding-controls-2026-08-01"));
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAnthropicRequestGolden_EffortAndFastMode,
	"KismetAI.Provider.AnthropicRequestGolden.EffortAndFastMode", AnthropicRequestGoldenTestFlags)
bool FAnthropicRequestGolden_EffortAndFastMode::RunTest(const FString& Parameters)
{
	const TPair<EEffortLevel, const TCHAR*> Efforts[] = {
		{ EEffortLevel::Low, TEXT("low") }, { EEffortLevel::High, TEXT("high") },
		{ EEffortLevel::XHigh, TEXT("xhigh") }, { EEffortLevel::Max, TEXT("max") } };
	for (const TCHAR* Model : { TEXT("claude-opus-5-5"), TEXT("claude-sonnet-5-5"), TEXT("claude-haiku-5-5") })
	{
		for (const TPair<EEffortLevel, const TCHAR*>& Effort : Efforts)
		{
			FKismetAIAgentConfig Cfg = GoldenConfig(Model, TEXT("anthropic"));
			Cfg.EffortLevel = Effort.Key;
			ExpectBody(*this, FString::Printf(TEXT("%s effort=%s"), Model, Effort.Value), BuildRequest(Cfg).Body,
				ClaudeGolden(Model, Effort.Value));
		}

		// Only Opus 5.5 has a fast tier. speed:"fast" on a model without one is a 400.
		FKismetAIAgentConfig Fast = GoldenConfig(Model, TEXT("anthropic"));
		Fast.bFastMode = true;
		const bool bHasFastTier = FString(Model) == TEXT("claude-opus-5-5");
		ExpectBody(*this, FString(Model) + TEXT(" fast mode"), BuildRequest(Fast).Body,
			ClaudeGolden(Model, TEXT("medium"), bHasFastTier ? TEXT("\"speed\":\"fast\",") : TEXT("")));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAnthropicRequestGolden_CustomAnthropicProfile,
	"KismetAI.Provider.AnthropicRequestGolden.CustomAnthropicProfile", AnthropicRequestGoldenTestFlags)
bool FAnthropicRequestGolden_CustomAnthropicProfile::RunTest(const FString& Parameters)
{
	// A Claude model behind a custom Anthropic-compatible endpoint (a gateway or proxy in
	// front of the Messages API) keeps the Claude request shape. Only the prompt-cache
	// markers the plugin adds itself are left out, because the profile does not declare them.
	{
		const FGoldenRequest Request = BuildRequest(GoldenConfig(TEXT("claude-sonnet-5-5"), TEXT("custom-anthropic")));
		const FString Golden = ClaudeGolden(TEXT("claude-sonnet-5-5"), TEXT("medium"))
			.Replace(TEXT("\"text\":\"You edit Blueprints.\",\"cache_control\":{\"type\":\"ephemeral\"}"), TEXT("\"text\":\"You edit Blueprints.\""))
			.Replace(TEXT("\"content\":\"EventGraph: 1 node\",\"cache_control\":{\"type\":\"ephemeral\"}"), TEXT("\"content\":\"EventGraph: 1 node\""));
		ExpectBody(*this, TEXT("custom-anthropic claude-sonnet-5-5"), Request.Body, Golden);
		ExpectHeader(*this, TEXT("custom-anthropic claude-sonnet-5-5"), Request.Headers, TEXT("x-api-key: golden-test-key"));
		ExpectHeader(*this, TEXT("custom-anthropic claude-sonnet-5-5"), Request.Headers, TEXT("anthropic-version: 2023-06-01"));
		ExpectHeader(*this, TEXT("custom-anthropic claude-sonnet-5-5"), Request.Headers,
			TEXT("anthropic-beta: thinking-binding-controls-2026-08-01"));
	}
	{
		FKismetAIAgentConfig Cfg = GoldenConfig(TEXT("my-local-model"), TEXT("custom-anthropic"));
		Cfg.bFastMode = true;
		Cfg.EffortLevel = EEffortLevel::Max;
		const FGoldenRequest Request = BuildRequest(Cfg);
		ExpectBody(*this, TEXT("custom-anthropic unknown model"), Request.Body, GoldenUnknownCustomBody);
		TestFalse(TEXT("custom-anthropic unknown model: no anthropic-beta header"), HasHeaderNamed(Request.Headers, TEXT("anthropic-beta")));
	}
	return true;
}
