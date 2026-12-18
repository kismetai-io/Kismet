// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#include "KismetAIRunSetup.h"
#include "KismetAIAgent.h"
#include "KismetAISkill.h"
#include "KismetAIProviderProfile.h"
#include "KismetAIModelClientInterface.h"
#include "KismetAIModelCatalog.h"
#include "Math/UnrealMathUtility.h"
#include "Dom/JsonObject.h"

bool KismetAIRunSetup::ReadOperatingContextLimit(const FJsonObject& Settings, int32& OutLimit, FString& OutError)
{
	const TSharedPtr<FJsonValue> Value = Settings.TryGetField(TEXT("operating_context_limit"));
	if (!Value.IsValid())
	{
		OutLimit = 0;
		return true;
	}
	double Number = 0;
	if (Value->Type != EJson::Number || !Value->TryGetNumber(Number) || !FMath::IsFinite(Number)
		|| Number < 0 || Number > MAX_int32 || FMath::FloorToDouble(Number) != Number)
	{
		OutError = TEXT("operating_context_limit must be zero (unset) or a positive whole number no greater than 2147483647. Correct settings before running.");
		return false;
	}
	OutLimit = static_cast<int32>(Number);
	return true;
}

bool KismetAIRunSetup::ReadLocalIdleTimeout(const FJsonObject& Settings, int32& OutSeconds, FString& OutError)
{
	OutSeconds = FKismetAIAgentConfig::DefaultLocalIdleTimeoutSeconds;
	const TSharedPtr<FJsonValue> Value = Settings.TryGetField(TEXT("local_idle_timeout_seconds"));
	if (!Value.IsValid())
	{
		return true;
	}
	double Number = 0;
	if (Value->Type != EJson::Number || !Value->TryGetNumber(Number) || !FMath::IsFinite(Number)
		|| Number < FKismetAIAgentConfig::MinLocalIdleTimeoutSeconds
		|| Number > FKismetAIAgentConfig::MaxLocalIdleTimeoutSeconds
		|| FMath::FloorToDouble(Number) != Number)
	{
		OutError = FString::Printf(TEXT("local_idle_timeout_seconds must be a whole number of seconds from %d to %d. Correct settings before running."),
			FKismetAIAgentConfig::MinLocalIdleTimeoutSeconds, FKismetAIAgentConfig::MaxLocalIdleTimeoutSeconds);
		return false;
	}
	OutSeconds = static_cast<int32>(Number);
	return true;
}

bool KismetAIRunSetup::ValidateModel(const FKismetAIAgentConfig& Config, FString& OutError)
{
	const FString Model = Config.Model.TrimStartAndEnd();
	if (Model.IsEmpty())
	{
		OutError = TEXT("No model is selected. Pick a model before running.");
		return false;
	}
	for (const TCHAR Char : Model)
	{
		if (FChar::IsWhitespace(Char))
		{
			OutError = FString::Printf(TEXT("'%s' is not a model ID: model IDs contain no spaces. Pick a model from the list."), *Model);
			return false;
		}
	}
	if (Model.Contains(TEXT("://")))
	{
		OutError = FString::Printf(TEXT("'%s' is a server address, not a model ID. Put the address in the provider's base URL and the model's name in the model field."), *Model);
		return false;
	}

	const FKismetAIProviderProfile& Profile = KismetAIProviders::ResolveProfile(Config);
	if (Profile.bCustomModels)
	{
		return true;  // OpenRouter, plans, local runtimes and custom endpoints take the user's id as typed
	}
	// A fixed-catalog provider only runs models from Config/models.json or its
	// own live list. Nothing is substituted: the user sees which id was refused.
	const FKismetAIModelCatalog& Catalog = FKismetAIModelCatalog::Get();
	FString Resolved = Catalog.Resolve(Model);
	if (Resolved.IsEmpty() && Catalog.IsKnownContextSuffix(Model))
	{
		Resolved = Catalog.Resolve(Model.LeftChop(3));
	}
	const FKismetAIModelEntry* Entry = Resolved.IsEmpty() ? nullptr : Catalog.Find(Resolved);
	if (Entry && (Entry->Provider.IsEmpty() || Entry->Provider.Equals(Profile.Id, ESearchCase::IgnoreCase)))
	{
		return true;
	}
	const FString Name = Profile.DisplayName.IsEmpty() ? Profile.Id : Profile.DisplayName;
	OutError = Entry
		? FString::Printf(TEXT("Model '%s' belongs to %s, not %s. Pick one of %s's models, or switch the provider to %s. No other model was substituted."),
			*Model, *Entry->Provider, *Name, *Name, *Entry->Provider)
		: FString::Printf(TEXT("Model '%s' is not one of %s's models. Pick a model from the list, or use a provider that accepts any model ID (OpenRouter, a local server or a custom endpoint). No other model was substituted."),
			*Model, *Name);
	return false;
}

bool KismetAIRunSetup::RequiresProviderConfirmation(const FJsonObject& Settings)
{
	for (const TCHAR* Key : {TEXT("hosted_route"), TEXT("provider_confirmation_required")})
	{
		bool bRequired = false;
		const TSharedPtr<FJsonValue> Value = Settings.TryGetField(Key);
		if (Value.IsValid() && (Value->Type != EJson::Boolean || !Value->TryGetBool(bRequired) || bRequired)) return true;
	}
	return false;
}

bool KismetAIRunSetup::Prepare(FKismetAIAgentConfig& Config, FString& Error, FString* OutFailureCode)
{
	auto Refuse = [OutFailureCode](const TCHAR* Code)
	{
		if (OutFailureCode) *OutFailureCode = Code;
		return false;
	};
	const FKismetAIAgentConfig Snapshot = FModelCallRequest::SnapshotConfig(Config);
	if (!FModelCallRequest::ValidatePolicy(Snapshot, Error))
	{
		FString SelectionError;
		if (!Snapshot.RunPolicyError.IsEmpty()) return Refuse(TEXT("invalid_settings"));
		if (!KismetAIProviders::ValidateSelection(Snapshot, SelectionError)) return Refuse(TEXT("provider_unavailable"));
		return Refuse(TEXT("invalid_run_config"));
	}
	if (!ValidateModel(Snapshot, Error)) return Refuse(TEXT("unknown_model"));
	Config.bSkillRestricted = false;
	Config.SkillInstructions.Empty();
	Config.SkillTools.Empty();
	if (Config.bProviderConfirmationRequired)
	{
		Error = TEXT("Kismet-hosted inference has been retired. Open Skills & marketplace, review Provider settings, then choose Use my provider to enable your own provider connection and its charges.");
		return Refuse(TEXT("provider_confirmation_required"));
	}
	if (!Config.SelectedSkill.IsEmpty())
	{
		FKismetAISkill Skill;
		if (!KismetAISkills::Load(KismetAISkills::DefaultRoot(), Config.SelectedSkill, Skill, Error)) return Refuse(TEXT("skill_unavailable"));
		Config.bSkillRestricted = true;
		Config.SkillTools = Skill.RequiredTools;
		Config.SkillInstructions = Skill.Instructions;
	}
	return true;
}
