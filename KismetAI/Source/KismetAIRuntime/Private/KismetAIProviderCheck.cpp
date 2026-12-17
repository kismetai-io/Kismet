// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#include "KismetAIProviderCheck.h"
#include "KismetAIAgent.h"
#include "KismetAILog.h"
#include "KismetAIModelCatalog.h"
#include "KismetAIProviderProfile.h"
#include "Async/Async.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "HAL/PlatformTime.h"
#include "Misc/Crc.h"
#include "Misc/ScopeLock.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

DEFINE_LOG_CATEGORY_STATIC(LogKismetAIProviderCheck, Log, All);

namespace
{
	constexpr int32 MaxSuggestions = 5;

	bool IsSelfHostedLocal(const FKismetAIProviderProfile& Profile)
	{
		return KismetAIProviders::IsSelfHosted(Profile);
	}

	// Only lists that name every model the profile serves can refuse a model:
	// local runtimes, and cloud profiles with a curated catalog. A plan's list
	// and a custom endpoint's list are not trusted to be complete.
	bool ListIsAuthoritative(const FKismetAIProviderProfile& Profile)
	{
		return Profile.bLocal || (!Profile.bPlan && !KismetAIProviders::IsSelfHosted(Profile));
	}

	FString ActionUrlForKey(const FKismetAIProviderProfile& Profile)
	{
		return Profile.KeyUrl;
	}

	void SetKeyRejected(FKismetAIProviderCheckResult& R, const FKismetAIProviderProfile& Profile, int32 Status)
	{
		R.Status = EKismetAIProviderCheckStatus::KeyRejected;
		R.HttpStatus = Status;
		// An error inside a stream arrives with HTTP 200, which explains nothing.
		const FString Http = Status >= 400 ? FString::Printf(TEXT(" (HTTP %d)"), Status) : FString();
		if (Profile.KeySlot.IsEmpty() && Profile.SignIn != EKismetAISignInFlow::None)
		{
			R.Message = FString::Printf(TEXT("%s rejected the sign-in%s. Sign out in Settings, then sign in again."), *Profile.DisplayName, *Http);
			return;
		}
		R.Message = FString::Printf(TEXT("%s rejected the API key%s. Check the key in Settings, or create a new one."),
			*Profile.DisplayName, *Http);
		R.ActionUrl = ActionUrlForKey(Profile);
		R.ActionLabel = R.ActionUrl.IsEmpty() ? FString() : FString::Printf(TEXT("Open %s keys"), *Profile.Vendor);
	}

	void SetNoCredit(FKismetAIProviderCheckResult& R, const FKismetAIProviderProfile& Profile, int32 Status)
	{
		R.Status = EKismetAIProviderCheckStatus::NoCredit;
		R.HttpStatus = Status;
		R.Message = Profile.bPlan
			? FString::Printf(TEXT("%s has no usage left right now. Wait for it to reset, or pick another model."), *Profile.DisplayName)
			: FString::Printf(TEXT("Your %s account has no credit left. Add credit, then send your message again."), *Profile.DisplayName);
		R.ActionUrl = Profile.BillingUrl.IsEmpty() ? Profile.KeyUrl : Profile.BillingUrl;
		R.ActionLabel = R.ActionUrl.IsEmpty() ? FString() : FString::Printf(TEXT("Open %s billing"), *Profile.Vendor);
	}

	void SetRateLimited(FKismetAIProviderCheckResult& R, const FKismetAIProviderProfile& Profile)
	{
		R.Status = EKismetAIProviderCheckStatus::RateLimited;
		R.HttpStatus = 429;
		R.Message = FString::Printf(TEXT("%s is rate limiting this key right now. Free tiers are often limited. If the run fails, wait a minute or pick another model."),
			*Profile.DisplayName);
	}

	void SetServerDown(FKismetAIProviderCheckResult& R, const FKismetAIProviderProfile& Profile, const FString& BaseUrl)
	{
		R.Status = EKismetAIProviderCheckStatus::ServerDown;
		R.HttpStatus = 0;
		R.Message = KismetAIModelsApi::NotRunningMessage(Profile, BaseUrl);
	}

	void SetModelNotFound(FKismetAIProviderCheckResult& R, const FKismetAIProviderProfile& Profile, const FString& WireModel,
		const TArray<FKismetAILiveModel>& Live)
	{
		R.Status = EKismetAIProviderCheckStatus::ModelNotFound;
		R.HttpStatus = 200;
		if (Profile.Id == TEXT("ollama"))
		{
			R.Message = FString::Printf(TEXT("Model %s isn't pulled in Ollama. Run `ollama pull %s`, or pick an installed model."), *WireModel, *WireModel);
		}
		else if (Profile.Id == TEXT("lmstudio"))
		{
			R.Message = FString::Printf(TEXT("Model %s isn't downloaded in LM Studio. Download it in LM Studio, or pick another model."), *WireModel);
		}
		else
		{
			R.Message = FString::Printf(TEXT("Model %s isn't available on %s. Pick another model."), *WireModel, *Profile.DisplayName);
		}
		// Suggest models the picker knows first, then whatever the list holds.
		const FKismetAIModelCatalog& Catalog = FKismetAIModelCatalog::Get();
		for (int32 Pass = 0; Pass < 2 && R.AvailableModels.Num() < MaxSuggestions; ++Pass)
		{
			for (const FKismetAILiveModel& Model : Live)
			{
				if (R.AvailableModels.Num() >= MaxSuggestions) break;
				const bool bKnown = Catalog.Find(Model.Id) != nullptr;
				if ((Pass == 0) != bKnown || R.AvailableModels.Contains(Model.Id)) continue;
				if (!Profile.bLocal && KismetAIModelsApi::IsSnapshotOrVariant(Model.Id)) continue;
				R.AvailableModels.Add(Model.Id);
			}
		}
	}

	double NumberOr(const TSharedPtr<FJsonObject>& Object, const TCHAR* Field, double Fallback, bool& bFound)
	{
		bFound = false;
		if (!Object.IsValid()) return Fallback;
		const TSharedPtr<FJsonValue> Value = Object->TryGetField(Field);
		if (!Value.IsValid()) return Fallback;
		double Number = 0.0;
		if (Value->Type == EJson::Number && Value->TryGetNumber(Number)) { bFound = true; return Number; }
		// Some balance endpoints send amounts as strings ("110.00").
		FString Text;
		if (Value->Type == EJson::String && Value->TryGetString(Text) && Text.IsNumeric()) { bFound = true; return FCString::Atod(*Text); }
		return Fallback;
	}
}

bool FKismetAIProviderCheckResult::Blocks() const
{
	return Status == EKismetAIProviderCheckStatus::KeyRejected
		|| Status == EKismetAIProviderCheckStatus::NoCredit
		|| Status == EKismetAIProviderCheckStatus::ModelNotFound
		|| Status == EKismetAIProviderCheckStatus::ServerDown
		|| Status == EKismetAIProviderCheckStatus::ToolsUnsupported;
}

FString FKismetAIProviderCheckResult::Code() const
{
	switch (Status)
	{
	case EKismetAIProviderCheckStatus::KeyRejected:   return TEXT("provider_key_rejected");
	case EKismetAIProviderCheckStatus::NoCredit:      return TEXT("provider_no_credit");
	case EKismetAIProviderCheckStatus::ModelNotFound: return TEXT("model_unavailable");
	case EKismetAIProviderCheckStatus::ServerDown:    return TEXT("local_server_down");
	case EKismetAIProviderCheckStatus::RateLimited:   return TEXT("provider_rate_limited");
	case EKismetAIProviderCheckStatus::ToolsUnsupported: return TEXT("model_tools_unsupported");
	case EKismetAIProviderCheckStatus::TestFailed:    return TEXT("connection_test_failed");
	default:                                          return FString();
	}
}

TSharedRef<FJsonObject> FKismetAIProviderCheckResult::ToJson() const
{
	TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();
	const FString CodeText = Code();
	Out->SetStringField(TEXT("type"), TEXT("error"));
	Out->SetStringField(TEXT("code"), CodeText);
	Out->SetStringField(TEXT("error_code"), CodeText);
	Out->SetStringField(TEXT("message"), Message);
	Out->SetStringField(TEXT("provider"), ProviderId);
	Out->SetStringField(TEXT("model"), Model);
	Out->SetNumberField(TEXT("http_status"), HttpStatus);
	if (!ActionUrl.IsEmpty())
	{
		Out->SetStringField(TEXT("action_url"), ActionUrl);
		Out->SetStringField(TEXT("action_label"), ActionLabel);
	}
	TArray<TSharedPtr<FJsonValue>> Suggestions;
	for (const FString& Id : AvailableModels)
	{
		Suggestions.Add(MakeShared<FJsonValueString>(Id));
	}
	Out->SetArrayField(TEXT("suggestions"), Suggestions);
	Out->SetBoolField(TEXT("blocks_run"), Blocks());
	return Out;
}

namespace KismetAIProviderCheck
{
	const TArray<FString>& Codes()
	{
		static const TArray<FString> All = {
			TEXT("provider_key_rejected"), TEXT("provider_no_credit"), TEXT("model_unavailable"),
			TEXT("local_server_down"), TEXT("provider_rate_limited"), TEXT("model_tools_unsupported"),
			TEXT("connection_test_failed") };
		return All;
	}

	FKismetAIProviderCheckResult MakeResult(const FKismetAIAgentConfig& Config, const FKismetAIProviderProfile& Profile,
		EKismetAIProviderCheckStatus Status, int32 HttpStatus, const FString& Message)
	{
		FKismetAIProviderCheckResult R;
		R.ProviderId = Profile.Id;
		R.ProviderName = Profile.DisplayName;
		R.Model = Config.Model;
		switch (Status)
		{
		case EKismetAIProviderCheckStatus::KeyRejected:   SetKeyRejected(R, Profile, HttpStatus); break;
		case EKismetAIProviderCheckStatus::NoCredit:      SetNoCredit(R, Profile, HttpStatus); break;
		case EKismetAIProviderCheckStatus::RateLimited:   SetRateLimited(R, Profile); break;
		case EKismetAIProviderCheckStatus::ServerDown:    SetServerDown(R, Profile, KismetAIProviders::GetBaseUrl(Config, Profile)); break;
		case EKismetAIProviderCheckStatus::ModelNotFound: SetModelNotFound(R, Profile, KismetAIProviders::WireModelId(Config, Profile), {}); break;
		case EKismetAIProviderCheckStatus::ToolsUnsupported:
			R.Message = FString::Printf(TEXT("%s can't use tools on %s, and Kismet needs them to edit Blueprints. Pick another model."),
				*Config.Model, *Profile.DisplayName);
			break;
		default: break;
		}
		R.Status = Status;
		R.HttpStatus = HttpStatus;
		if (!Message.IsEmpty()) R.Message = Message;
		return R;
	}

	EKismetAIProviderCheckStatus ClassifyStatus(int32 HttpStatus, bool bSelfHosted, const FString& Body)
	{
		if (HttpStatus <= 0)
		{
			return bSelfHosted ? EKismetAIProviderCheckStatus::ServerDown : EKismetAIProviderCheckStatus::Unchecked;
		}
		if (HttpStatus >= 200 && HttpStatus < 300) return EKismetAIProviderCheckStatus::Ok;
		if (HttpStatus == 401 || HttpStatus == 403) return EKismetAIProviderCheckStatus::KeyRejected;
		// Google's answer to a bad key.
		if (HttpStatus == 400 && Body.Contains(TEXT("API_KEY_INVALID"))) return EKismetAIProviderCheckStatus::KeyRejected;
		if (HttpStatus == 402) return EKismetAIProviderCheckStatus::NoCredit;
		if (HttpStatus == 429) return EKismetAIProviderCheckStatus::RateLimited;
		// 404 from a list URL (a proxy without /models), 5xx, anything else:
		// says nothing definite about the run.
		return EKismetAIProviderCheckStatus::Unchecked;
	}

	bool IsListed(const TArray<FKismetAILiveModel>& Live, const FString& WireModel, const FKismetAIProviderProfile& Profile)
	{
		const FString Wanted = WireModel.ToLower();
		const bool bOllama = Profile.Id == TEXT("ollama");
		FString WantedBase;
		if (!bOllama)
		{
			int32 Colon = INDEX_NONE;
			if (Wanted.FindLastChar(TEXT(':'), Colon)) WantedBase = Wanted.Left(Colon);
		}
		for (const FKismetAILiveModel& Model : Live)
		{
			const FString Id = Model.Id.ToLower();
			if (Id == Wanted) return true;
			if (!WantedBase.IsEmpty() && Id == WantedBase) return true;
			if (bOllama && !Wanted.Contains(TEXT(":")) && Id == Wanted + TEXT(":latest")) return true;
			// A listed dated snapshot of an alias: the alias, then only a date
			// (claude-opus-5-5-20261101, gpt-6.1-sol-2026-11-01).
			if (Id.StartsWith(Wanted + TEXT("-")))
			{
				const FString Date = Id.Mid(Wanted.Len() + 1).Replace(TEXT("-"), TEXT(""));
				if (Date.Len() == 8 && Date.IsNumeric()) return true;
			}
		}
		return false;
	}

	bool BalanceSaysEmpty(const FString& Format, const FString& Body, const FString& WireModel)
	{
		TSharedPtr<FJsonObject> Root;
		if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Body), Root) || !Root.IsValid())
		{
			return false;
		}
		if (Format == TEXT("deepseek"))
		{
			// {"is_available": false, "balance_infos": [...]}: not enough to call the API.
			bool bAvailable = true;
			return Root->TryGetBoolField(TEXT("is_available"), bAvailable) && !bAvailable;
		}
		const TSharedPtr<FJsonObject>* Data = nullptr;
		if (!Root->TryGetObjectField(TEXT("data"), Data) || !Data || !Data->IsValid())
		{
			return false;
		}
		bool bFound = false;
		if (Format == TEXT("moonshot"))
		{
			// available_balance <= 0: the inference API refuses (Kimi platform docs).
			const double Available = NumberOr(*Data, TEXT("available_balance"), 1.0, bFound);
			return bFound && Available <= 0.0;
		}
		if (Format == TEXT("openrouter_key"))
		{
			// A key with its own spending limit used up. Free (":free") models
			// cost nothing, so they still run.
			if (WireModel.EndsWith(TEXT(":free"))) return false;
			const double Remaining = NumberOr(*Data, TEXT("limit_remaining"), 1.0, bFound);
			return bFound && Remaining <= 0.0;
		}
		return false;
	}

	FString CacheKey(const FKismetAIAgentConfig& Config, const FKismetAIProviderProfile& Profile)
	{
		const FString Key = KismetAIProviders::GetApiKey(Config, Profile);
		return FString::Printf(TEXT("%s|%s|%s|%08x"), *Profile.Id, *KismetAIProviders::GetBaseUrl(Config, Profile),
			*KismetAIProviders::WireModelId(Config, Profile), Key.IsEmpty() ? 0u : FCrc::StrCrc32(*Key));
	}

	FKismetAIProviderCheckResult Run(const FKismetAIAgentConfig& Config, const FKismetAIProviderProfile& Profile, IKismetAIHttpFetcher& Fetcher)
	{
		FKismetAIProviderCheckResult R;
		R.ProviderId = Profile.Id;
		R.ProviderName = Profile.DisplayName;
		R.Model = Config.Model;
		if (!KismetAIProviders::HasUsableKey(Config, Profile))
		{
			return R;
		}
		const bool bSelfHosted = IsSelfHostedLocal(Profile);
		const FString BaseUrl = KismetAIProviders::GetBaseUrl(Config, Profile);
		const FString WireModel = KismetAIProviders::WireModelId(Config, Profile);
		if (bSelfHosted && BaseUrl.IsEmpty())
		{
			SetServerDown(R, Profile, BaseUrl);
			return R;
		}
		const TArray<FString> Headers = KismetAIProviders::BuildModelsHeaders(Config, Profile);
		const int32 Timeout = bSelfHosted ? 3 : 6;

		bool bAnswered = false;
		if (!Profile.ModelsUrl.IsEmpty())
		{
			FKismetAIHttpRequest List;
			List.Url = KismetAIModelsApi::ExpandUrl(Profile.ModelsUrl, BaseUrl);
			List.Headers = Headers;
			List.TimeoutSeconds = Timeout;
			const FKismetAIHttpResponse Response = Fetcher.Send(List);
			bAnswered = Response.Answered();
			switch (ClassifyStatus(Response.Status, bSelfHosted, Response.Body))
			{
			case EKismetAIProviderCheckStatus::ServerDown:  SetServerDown(R, Profile, BaseUrl); return R;
			case EKismetAIProviderCheckStatus::KeyRejected: SetKeyRejected(R, Profile, Response.Status); return R;
			case EKismetAIProviderCheckStatus::NoCredit:    SetNoCredit(R, Profile, Response.Status); return R;
			case EKismetAIProviderCheckStatus::RateLimited: SetRateLimited(R, Profile); return R;
			case EKismetAIProviderCheckStatus::Ok:
			{
				EKismetAIModelsFormat Format = EKismetAIModelsFormat::None;
				TArray<FKismetAILiveModel> Live;
				FString ParseError;
				if (KismetAIModelsApi::ParseFormat(Profile.ModelsFormat, Format)
					&& KismetAIModelsApi::Parse(Format, Response.Body, Live, ParseError))
				{
					// An empty cloud list is more likely a quirk than "no models".
					const bool bCanJudge = Live.Num() > 0 || Profile.bLocal;
					if (bCanJudge && ListIsAuthoritative(Profile) && !WireModel.IsEmpty() && !IsListed(Live, WireModel, Profile))
					{
						SetModelNotFound(R, Profile, WireModel, Live);
						return R;
					}
					R.Status = EKismetAIProviderCheckStatus::Ok;
					R.HttpStatus = Response.Status;
				}
				else if (bSelfHosted)
				{
					// The server answered: it is up, whatever its list looks like.
					R.Status = EKismetAIProviderCheckStatus::Ok;
					R.HttpStatus = Response.Status;
				}
				break;
			}
			default:
				break;
			}
		}
		else if (bSelfHosted)
		{
			FKismetAIHttpRequest Probe;
			Probe.Url = KismetAIModelsApi::HealthUrl(Profile, BaseUrl);
			Probe.Headers = Headers;
			Probe.TimeoutSeconds = Timeout;
			const FKismetAIHttpResponse Response = Fetcher.Send(Probe);
			if (!Response.Answered())
			{
				SetServerDown(R, Profile, BaseUrl);
				return R;
			}
			R.Status = EKismetAIProviderCheckStatus::Ok;
			R.HttpStatus = Response.Status;
			return R;
		}

		if (!Profile.BalanceUrl.IsEmpty() && (bAnswered || Profile.ModelsUrl.IsEmpty()))
		{
			FKismetAIHttpRequest Balance;
			Balance.Url = KismetAIModelsApi::ExpandUrl(Profile.BalanceUrl, BaseUrl);
			Balance.Headers = Headers;
			Balance.TimeoutSeconds = Timeout;
			const FKismetAIHttpResponse Response = Fetcher.Send(Balance);
			const EKismetAIProviderCheckStatus Status = ClassifyStatus(Response.Status, false);
			if (Status == EKismetAIProviderCheckStatus::KeyRejected) { SetKeyRejected(R, Profile, Response.Status); return R; }
			if (Status == EKismetAIProviderCheckStatus::NoCredit) { SetNoCredit(R, Profile, Response.Status); return R; }
			if (Status == EKismetAIProviderCheckStatus::Ok && BalanceSaysEmpty(Profile.BalanceFormat, Response.Body, WireModel))
			{
				SetNoCredit(R, Profile, Response.Status);
				return R;
			}
			if (Status == EKismetAIProviderCheckStatus::Ok && R.Status == EKismetAIProviderCheckStatus::Unchecked)
			{
				R.Status = EKismetAIProviderCheckStatus::Ok;
				R.HttpStatus = Response.Status;
			}
		}
		return R;
	}
}

FKismetAIProviderCheckCache::FKismetAIProviderCheckCache(TSharedRef<IKismetAIHttpFetcher> InFetcher)
	: Fetcher(MoveTemp(InFetcher))
{
}

FKismetAIProviderCheckCache& FKismetAIProviderCheckCache::Get()
{
	static FKismetAIProviderCheckCache Instance(MakeShared<FKismetAICurlHttpFetcher>());
	return Instance;
}

double FKismetAIProviderCheckCache::TtlFor(EKismetAIProviderCheckStatus Status)
{
	switch (Status)
	{
	case EKismetAIProviderCheckStatus::Ok:          return OkTtlSeconds;
	case EKismetAIProviderCheckStatus::RateLimited:
	case EKismetAIProviderCheckStatus::TestFailed:  return WarningTtlSeconds;
	case EKismetAIProviderCheckStatus::Unchecked:   return UncheckedTtlSeconds;
	default:                                        return BlockedTtlSeconds;
	}
}

TOptional<FKismetAIProviderCheckResult> FKismetAIProviderCheckCache::Lookup(const FKismetAIAgentConfig& Config) const
{
	const FString Key = KismetAIProviderCheck::CacheKey(Config, KismetAIProviders::ResolveProfile(Config));
	FScopeLock Guard(&Lock);
	const FEntry* Entry = Entries.Find(Key);
	if (!Entry || Entry->ExpiresAt <= FPlatformTime::Seconds())
	{
		return {};
	}
	return Entry->Result;
}

void FKismetAIProviderCheckCache::Store(const FString& Key, const FKismetAIProviderCheckResult& Result)
{
	FScopeLock Guard(&Lock);
	FEntry& Entry = Entries.FindOrAdd(Key);
	Entry.Result = Result;
	Entry.StoredAt = FPlatformTime::Seconds();
	Entry.ExpiresAt = Entry.StoredAt + TtlFor(Result.Status);
}

void FKismetAIProviderCheckCache::Reset()
{
	FScopeLock Guard(&Lock);
	Entries.Reset();
}

FKismetAIProviderCheckResult FKismetAIProviderCheckCache::CheckNow(const FKismetAIAgentConfig& Config)
{
	const FKismetAIProviderProfile Profile = KismetAIProviders::ResolveProfile(Config);
	const FString Key = KismetAIProviderCheck::CacheKey(Config, Profile);
	const double StartedAt = FPlatformTime::Seconds();
	const FKismetAIProviderCheckResult Result = KismetAIProviderCheck::Run(Config, Profile, *Fetcher);
	bool bSuperseded = false;
	{
		FScopeLock Guard(&Lock);
		const FEntry* Entry = Entries.Find(Key);
		bSuperseded = Entry && Entry->StoredAt > StartedAt;
	}
	if (!bSuperseded) Store(Key, Result);
	if (Result.Status != EKismetAIProviderCheckStatus::Ok && Result.Status != EKismetAIProviderCheckStatus::Unchecked)
	{
		KISMETAI_LOG(LogKismetAIProviderCheck, Log, TEXT("%s / %s: %s (HTTP %d)"),
			*Result.ProviderId, *Result.Model, *Result.Code(), Result.HttpStatus);
	}
	return Result;
}

void FKismetAIProviderCheckCache::RequestAsync(const FKismetAIAgentConfig& Config, bool bForce,
	TFunction<void(const FKismetAIProviderCheckResult&)> OnDone)
{
	const FKismetAIProviderProfile& Profile = KismetAIProviders::ResolveProfile(Config);
	const FString Key = KismetAIProviderCheck::CacheKey(Config, Profile);
	{
		FScopeLock Guard(&Lock);
		if (InFlight.Contains(Key))
		{
			return;
		}
		const FEntry* Entry = Entries.Find(Key);
		if (!bForce && Entry && Entry->ExpiresAt > FPlatformTime::Seconds())
		{
			return;
		}
		InFlight.Add(Key);
	}
	Async(EAsyncExecution::ThreadPool, [this, Config, Key, OnDone = MoveTemp(OnDone)]()
	{
		const FKismetAIProviderCheckResult Result = CheckNow(Config);
		{
			FScopeLock Guard(&Lock);
			InFlight.Remove(Key);
		}
		if (OnDone)
		{
			AsyncTask(ENamedThreads::GameThread, [OnDone, Result]() { OnDone(Result); });
		}
	});
}
