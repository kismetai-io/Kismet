// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#include "KismetAITelemetry.h"
#include "KismetAIDiagnostics.h"
#include "KismetAIApiFailure.h"

#include "KismetAIAgent.h"
#include "KismetAIAuth.h"
#include "KismetAILog.h"
#include "KismetAIProviderProfile.h"
#include "KismetAITelemetryInternal.h"
#include "KismetAIVersion.h"

#include "Async/Async.h"
#include "Containers/Ticker.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformFileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HttpModule.h"
#include "Interfaces/IHttpRequest.h"
#include "Interfaces/IHttpResponse.h"
#include "Misc/DateTime.h"
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/OutputDevice.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "Misc/SecureHash.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Interfaces/IPluginManager.h"
#include "Internationalization/Regex.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

DEFINE_LOG_CATEGORY_STATIC(LogKismetAITelemetry, Log, All);

namespace
{
	// ─── State ──────────────────────────────────────────────────────────────
	bool GInitialized = false;
	bool GEnabled = false;
	FString GMachineId;
	FString GPluginVersion;

	// Per-category prefs, mirrored from /auth/plugin/me. See header for the
	// rationale. Defaults match server schema defaults (all-on) so behaviour
	// before the first /me response matches behaviour after, for a fresh user
	// who hasn't changed anything.
	bool GPrefRuns      = true;
	bool GPrefToolCalls = true;
	bool GPrefErrors    = true;
	bool GPrefCrashes   = true;

	// Telemetry-consent acknowledgment, mirrored from /auth/plugin/me. See
	// header for the tri-state rationale: GConsentKnown gates whether
	// GConsented is meaningful, so callers never read an unconfirmed default
	// as a definitive "not consented".
	bool GConsentKnown = false;
	bool GConsented    = false;

	using ECategory = KismetAITelemetryInternal::ECategory;

	bool IsCategoryEnabled(ECategory Cat)
	{
		switch (Cat)
		{
			case ECategory::Always:    return true;
			case ECategory::Runs:      return GPrefRuns;
			case ECategory::ToolCalls: return GPrefToolCalls;
			case ECategory::Errors:    return GPrefErrors;
			case ECategory::Crashes:   return GPrefCrashes;
		}
		return true;
	}

	// ─── Helpers ────────────────────────────────────────────────────────────
	FString TelemetryJoinUrl(const FString& Base, const FString& Path)
	{
		if (Base.EndsWith(TEXT("/")))
		{
			return Base + (Path.StartsWith(TEXT("/")) ? Path.Mid(1) : Path);
		}
		return Base + (Path.StartsWith(TEXT("/")) ? Path : (TEXT("/") + Path));
	}

	// Hash the project name before transmission so the server never sees the
	// user's raw asset/project identifier. Unsalted SHA-1 of the UTF-8 bytes
	// is enough to make the value non-reversible while keeping it stable
	// across runs on the same machine for aggregation.
	FString HashProjectName(const FString& Name)
	{
		if (Name.IsEmpty()) return FString();
		const FTCHARToUTF8 Converted(*Name);
		FSHAHash Digest = FSHA1::HashBuffer(Converted.Get(), Converted.Length());
		return FString::Printf(TEXT("proj_%s"), *Digest.ToString().ToLower());
	}

	// In-process wrapper around the parametric sanitizer. See
	// KismetAITelemetryInternal::SanitizeForTelemetryWithRoots for the rules.
	// Defense in depth for diagnostic strings; SafeProjection also excludes
	// free-form text and content before either output boundary.
	FString SanitizeForTelemetry(FString Msg)
	{
		static const FString ProjectDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
		static const FString HomeDir    = FString(FPlatformProcess::UserHomeDir());
		return KismetAITelemetryInternal::SanitizeForTelemetryWithRoots(MoveTemp(Msg), ProjectDir, HomeDir);
	}

	FString GetOSString()
	{
#if PLATFORM_MAC
		return TEXT("mac");
#elif PLATFORM_WINDOWS
		return TEXT("windows");
#elif PLATFORM_LINUX
		return TEXT("linux");
#else
		return TEXT("unknown");
#endif
	}

	FString GetUEVersionString()
	{
		return FEngineVersion::Current().ToString();
	}

	void TelemetryApplyVercelBypass(const TSharedRef<IHttpRequest>& Req)
	{
		const FString Token = FPlatformMisc::GetEnvironmentVariable(TEXT("KISMET_VERCEL_BYPASS"));
		if (!Token.IsEmpty())
		{
			Req->SetHeader(TEXT("x-vercel-protection-bypass"), Token);
		}
	}

	// Whether DispatchHttpPost would send a request in this category now.
	bool WouldSend(ECategory Cat)
	{
		if (!GInitialized || !GEnabled || !IsCategoryEnabled(Cat) || IsEngineExitRequested()) return false;
		FKismetAIAuthSession Session;
		return KismetAIAuth::LoadSession(Session);
	}

	// OnDone, when given, runs on the game thread with the HTTP status of a
	// request that was sent (0: no response). It is not called when the
	// request is never sent (disabled, opted out, engine exit, signed out).
	void DispatchHttpPost(const FString& Endpoint, TSharedPtr<FJsonObject> Body, ECategory Cat = ECategory::Always,
		TFunction<void(int32)> OnDone = nullptr)
	{
		// Neither the legacy network path nor its local fallback receives content.
		Body = KismetAIDiagnostics::SafeProjection(Body);
		KismetAIDiagnostics::Record(TEXT("legacy_telemetry"), Body);

		if (!GEnabled)
		{
			return;
		}

		// Per-category opt-out: the user disabled this telemetry category in
		// their dashboard settings. The server would 204 us anyway, but
		// skipping the POST means the content payload never leaves the
		// machine — which is what the Privacy Policy claims.
		if (!IsCategoryEnabled(Cat))
		{
			return;
		}

		// During engine exit, UObject CDOs (e.g. UKismetAISettings) and the
		// HTTP module may be torn down before our ShutdownModule runs. Touching
		// GetDefault<>() under those conditions crashes inside ModuleManager
		// unload. JSONL has the data; skip the network hop on the way out.
		if (IsEngineExitRequested())
		{
			return;
		}

		FKismetAIAuthSession Session;
		const bool bHasSession = KismetAIAuth::LoadSession(Session);
		if (!bHasSession)
		{
			// Pre-login or logged out — JSONL only. The post-login backfill
			// path (if implemented) can replay from the JSONL file.
			return;
		}

		auto Send = [Endpoint, Body, Session, OnDone = MoveTemp(OnDone)]()
		{
			const FString Url = TelemetryJoinUrl(KismetAIAuth::GetBackendUrl(), Endpoint);

			TSharedRef<FJsonObject> Wrapped = MakeShared<FJsonObject>();
			Wrapped->SetStringField(TEXT("machine_id"), GMachineId);
			Wrapped->SetStringField(TEXT("plugin_version"), GPluginVersion);
			Wrapped->SetStringField(TEXT("os"), GetOSString());
			Wrapped->SetStringField(TEXT("ue_version"), GetUEVersionString());
			if (Body.IsValid())
			{
				Wrapped->SetObjectField(TEXT("data"), Body);
			}

			FString BodyStr;
			TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&BodyStr);
			FJsonSerializer::Serialize(Wrapped, Writer);

			TSharedRef<IHttpRequest> Req = FHttpModule::Get().CreateRequest();
			Req->SetVerb(TEXT("POST"));
			Req->SetURL(Url);
			Req->SetHeader(TEXT("Authorization"), FString::Printf(TEXT("Bearer %s"), *Session.Token));
			Req->SetHeader(TEXT("Content-Type"), TEXT("application/json"));
			Req->SetHeader(TEXT("Accept"), TEXT("application/json"));
			Req->SetTimeout(10.0f);
			Req->SetContentAsString(BodyStr);
			TelemetryApplyVercelBypass(Req);

			Req->OnProcessRequestComplete().BindLambda(
				[Endpoint, OnDone](FHttpRequestPtr, FHttpResponsePtr Resp, bool bOk)
				{
					if (OnDone)
					{
						OnDone(bOk && Resp.IsValid() ? Resp->GetResponseCode() : 0);
					}
					if (!bOk || !Resp.IsValid())
					{
						KISMETAI_DEV_LOG(LogKismetAITelemetry, Verbose,
							TEXT("Telemetry %s: network error"), *Endpoint);
						return;
					}
					const int32 Code = Resp->GetResponseCode();
					if (Code == 404)
					{
						// Backend route not yet implemented. JSONL has the data;
						// silent.
						return;
					}
					if (Code < 200 || Code >= 300)
					{
						KISMETAI_DEV_LOG(LogKismetAITelemetry, Verbose,
							TEXT("Telemetry %s: HTTP %d"), *Endpoint, Code);
					}
				});

			Req->ProcessRequest();
		};

		if (IsInGameThread())
		{
			Send();
		}
		else
		{
			AsyncTask(ENamedThreads::GameThread, MoveTemp(Send));
		}
	}

	// ─── Log forwarder ──────────────────────────────────────────────────────
	// Captures Warning/Error UE_LOG output from any LogKismetAI* category so
	// they appear in the telemetry stream alongside agent runs. Filtered to
	// our own categories — forwarding all-of-engine would flood the queue.
	class FKismetAILogForwarder : public FOutputDevice
	{
	public:
		virtual void Serialize(const TCHAR* Msg, ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			if (Verbosity != ELogVerbosity::Warning && Verbosity != ELogVerbosity::Error)
			{
				return;
			}
			const FString CatStr = Category.ToString();
			if (!CatStr.StartsWith(TEXT("LogKismetAI")))
			{
				return;
			}
			TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
			Payload->SetStringField(TEXT("level"),
				Verbosity == ELogVerbosity::Error ? TEXT("error") : TEXT("warning"));
			Payload->SetStringField(TEXT("category"), CatStr);
			Payload->SetStringField(TEXT("message"), SanitizeForTelemetry(FString(Msg)).Left(2000));
			KismetAITelemetry::ReportEvent(
				Verbosity == ELogVerbosity::Error ? TEXT("log_error") : TEXT("log_warning"),
				Payload);
		}
	};

	FKismetAILogForwarder* GLogForwarder = nullptr;

	// ─── Crash scanner ──────────────────────────────────────────────────────
	FString CrashSeenMarkerPath()
	{
		return FPaths::ProjectSavedDir() / TEXT("Logs") / TEXT(".kismet_telemetry_crashes_seen");
	}

	FDateTime LoadLastSeenCrashTime()
	{
		FString Iso;
		if (FFileHelper::LoadFileToString(Iso, *CrashSeenMarkerPath()))
		{
			Iso.TrimStartAndEndInline();
			FDateTime Out;
			if (FDateTime::ParseIso8601(*Iso, Out))
			{
				return Out;
			}
		}
		return FDateTime::MinValue();
	}

	void SaveLastSeenCrashTime(const FDateTime& When)
	{
		const FString Path = CrashSeenMarkerPath();
		IFileManager::Get().MakeDirectory(*FPaths::GetPath(Path), /*Tree=*/true);
		FFileHelper::SaveStringToFile(When.ToIso8601(), *Path);
	}

	void ScanCrashesOnce()
	{
		const FString CrashDir = FPaths::ProjectSavedDir() / TEXT("Crashes");
		if (!IFileManager::Get().DirectoryExists(*CrashDir))
		{
			return;
		}

		const FDateTime LastSeen = LoadLastSeenCrashTime();
		FDateTime NewestSeen = LastSeen;

		TArray<FString> Folders;
		IFileManager::Get().FindFiles(Folders, *(CrashDir / TEXT("*")), /*Files=*/false, /*Dirs=*/true);

		for (const FString& Folder : Folders)
		{
			const FString FolderPath = CrashDir / Folder;
			const FDateTime Modified = IFileManager::Get().GetTimeStamp(*FolderPath);
			if (Modified <= LastSeen)
			{
				continue;
			}
			if (Modified > NewestSeen)
			{
				NewestSeen = Modified;
			}

			TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
			Payload->SetStringField(TEXT("occurred_at"), Modified.ToIso8601());
			Payload->SetStringField(TEXT("folder"), Folder);

			// Best-effort: scoop XML.xml and CrashContext.runtime-xml if present.
			FString CrashCtx;
			FFileHelper::LoadFileToString(CrashCtx, *(FolderPath / TEXT("CrashContext.runtime-xml")));
			if (!CrashCtx.IsEmpty())
			{
				Payload->SetStringField(TEXT("crash_context"), CrashCtx.Left(64 * 1024));
			}
			FString CrashLog;
			FFileHelper::LoadFileToString(CrashLog, *(FolderPath / TEXT("KismetAI.log")));
			if (CrashLog.IsEmpty())
			{
				FFileHelper::LoadFileToString(CrashLog, *(FolderPath / TEXT("UnrealEditor.log")));
			}
			if (!CrashLog.IsEmpty())
			{
				// Tail of the log is what matters for triage.
				const int32 TailBytes = 32 * 1024;
				Payload->SetStringField(TEXT("log_tail"),
					CrashLog.Len() > TailBytes ? CrashLog.Right(TailBytes) : CrashLog);
			}

			KismetAITelemetry::ReportCrash(Payload);
		}

		if (NewestSeen > LastSeen)
		{
			SaveLastSeenCrashTime(NewestSeen);
		}
	}
}

// ─── Test-visible internals ────────────────────────────────────────────────

namespace KismetAITelemetryInternal
{
	ECategory CategoryForEventType(const FString& Type)
	{
		if (Type == TEXT("tool_call"))           return ECategory::ToolCalls;
		if (Type == TEXT("log_warning"))         return ECategory::Errors;
		if (Type == TEXT("log_error"))           return ECategory::Errors;
		if (Type == TEXT("api_error"))           return ECategory::Errors;
		if (Type == TEXT("t3d_inject_error"))    return ECategory::Errors;
		if (Type == TEXT("compile_error"))       return ECategory::Errors;
		if (Type == TEXT("panel_opened"))        return ECategory::Runs;
		if (Type == TEXT("provider_configured")) return ECategory::Runs;
		if (Type == TEXT("run_blocked"))         return ECategory::Runs;
		if (IsUpdateStep(Type) || Type == TEXT("plugin_version_changed")) return ECategory::Runs;
		return ECategory::Always;
	}

	TArray<FString> ConfiguredProviders(const FKismetAIAgentConfig& Before, const FKismetAIAgentConfig& After)
	{
		TArray<FString> Out;
		// Switch: a different provider or model is selected and it can run.
		const FKismetAIProviderProfile& Active = KismetAIProviders::ResolveProfile(After);
		const bool bSelectionChanged = KismetAIProviders::ResolveProviderId(Before) != KismetAIProviders::ResolveProviderId(After)
			|| Before.Model != After.Model;
		if (bSelectionChanged && KismetAIProviders::HasUsableKey(After, Active))
		{
			Out.AddUnique(Active.Id);
		}
		// Save: a profile's key changed to a non-empty value.
		for (const FKismetAIProviderProfile& Profile : FKismetAIProviderRegistry::Get().GetProfiles())
		{
			if (Profile.KeySlot.IsEmpty()) continue;
			const FString Key = KismetAIProviders::GetApiKey(After, Profile);
			if (!Key.IsEmpty() && Key != KismetAIProviders::GetApiKey(Before, Profile))
			{
				Out.AddUnique(Profile.Id);
			}
		}
		return Out;
	}

	FString RunEndStopReason(const FString& Status, const FString& StopReason, const FString& ModelCallReason)
	{
		if (Status == TEXT("failed") && !ModelCallReason.IsEmpty())
		{
			return KismetAIApiFailure::Reasons().Contains(ModelCallReason)
				? ModelCallReason : FString(KismetAIApiFailure::Unknown);
		}
		if (KismetAIDiagnostics::AllowsLabel(TEXT("stop_reason"), StopReason))
		{
			return StopReason;
		}
		return KismetAIApiFailure::ReasonForError(StopReason, FString());
	}

	FCriticalSection GOpenRunsLock;

	// client_run_id is a plugin GUID; anything else never becomes a file name.
	bool OpenRunFile(const FString& ClientRunId, FString& OutPath)
	{
		if (ClientRunId.IsEmpty() || ClientRunId.Len() > 64) return false;
		for (const TCHAR Char : ClientRunId)
		{
			if (Char > 127 || !(FChar::IsAlnum(Char) || Char == '-')) return false;
		}
		OutPath = OpenRunsDirectory() / (ClientRunId + TEXT(".json"));
		return true;
	}

	bool WriteJsonFile(const FString& Path, const TSharedRef<FJsonObject>& Object)
	{
		FString Text;
		FJsonSerializer::Serialize(Object, TJsonWriterFactory<>::Create(&Text));
		return FFileHelper::SaveStringToFile(Text, *Path);
	}

	TSharedPtr<FJsonObject> ReadJsonFile(const FString& Path)
	{
		FString Text;
		TSharedPtr<FJsonObject> Object;
		if (!FFileHelper::LoadFileToString(Text, *Path)
			|| !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Object))
		{
			return nullptr;
		}
		return Object;
	}

	FString OpenRunsDirectory()
	{
		const FString Override = FPlatformMisc::GetEnvironmentVariable(TEXT("KISMET_TELEMETRY_OPEN_RUNS_DIR"));
		return Override.IsEmpty()
			? FPaths::ProjectSavedDir() / TEXT("KismetAI") / TEXT("telemetry") / TEXT("open-runs")
			: Override;
	}

	const TCHAR* const RunIdentityFields[] = { TEXT("model"), TEXT("model_id_source"), TEXT("plugin_version") };

	void SetRunIdentity(const TSharedRef<FJsonObject>& Body, const FString& Model, const FString& ModelIdSource, const FString& PluginVersion)
	{
		if (!Model.IsEmpty()) Body->SetStringField(TEXT("model"), Model);
		if (!ModelIdSource.IsEmpty()) Body->SetStringField(TEXT("model_id_source"), ModelIdSource);
		if (!PluginVersion.IsEmpty()) Body->SetStringField(TEXT("plugin_version"), PluginVersion);
	}

	void RecordOpenRun(const FString& ClientRunId, uint32 Pid, const TSharedPtr<FJsonObject>& RunIdentity)
	{
		FString Path;
		if (!OpenRunFile(ClientRunId, Path)) return;
		FScopeLock Guard(&GOpenRunsLock);
		IFileManager::Get().MakeDirectory(*FPaths::GetPath(Path), true);
		TSharedRef<FJsonObject> Record = MakeShared<FJsonObject>();
		Record->SetStringField(TEXT("client_run_id"), ClientRunId);
		Record->SetNumberField(TEXT("pid"), Pid);
		// The file is replayed as a request body, so it holds only what the
		// upload boundary would let through.
		const TSharedPtr<FJsonObject> Safe = KismetAIDiagnostics::SafeProjection(RunIdentity);
		for (const TCHAR* Field : RunIdentityFields)
		{
			FString Value;
			if (Safe.IsValid() && Safe->TryGetStringField(Field, Value)) Record->SetStringField(Field, Value);
		}
		WriteJsonFile(Path, Record);
	}

	void TouchOpenRun(const FString& ClientRunId)
	{
		FString Path;
		if (!OpenRunFile(ClientRunId, Path)) return;
		FScopeLock Guard(&GOpenRunsLock);
		if (IFileManager::Get().FileExists(*Path))
		{
			IFileManager::Get().SetTimeStamp(*Path, FDateTime::UtcNow());
		}
	}

	bool RecordOpenRunEnd(const FString& ClientRunId, const TSharedPtr<FJsonObject>& EndBody)
	{
		FString Path;
		if (!EndBody.IsValid() || !OpenRunFile(ClientRunId, Path)) return false;
		FScopeLock Guard(&GOpenRunsLock);
		const TSharedPtr<FJsonObject> Record = ReadJsonFile(Path);
		if (!Record.IsValid()) return false;
		Record->SetObjectField(TEXT("end"), EndBody);
		return WriteJsonFile(Path, Record.ToSharedRef());
	}

	void SettleOpenRun(const FString& ClientRunId, int32 HttpCode)
	{
		FString Path;
		if (!OpenRunFile(ClientRunId, Path)) return;
		const bool bSettled = HttpCode >= 200 && HttpCode < 500 && HttpCode != 429;
		if (!bSettled) return;
		FScopeLock Guard(&GOpenRunsLock);
		IFileManager::Get().Delete(*Path, false, false, true);
	}

	TSharedPtr<FJsonObject> ReplayBodyFor(const FString& Path, uint32 CurrentPid, TFunctionRef<bool(uint32)> IsAlive)
	{
		FScopeLock Guard(&GOpenRunsLock);
		const FDateTime Touched = IFileManager::Get().GetTimeStamp(*Path);
		if (Touched == FDateTime::MinValue()) return nullptr;
		if (FDateTime::UtcNow() - Touched > FTimespan::FromDays(7))
		{
			// The backend closes runs idle for hours; a week-old end adds nothing.
			IFileManager::Get().Delete(*Path, false, false, true);
			return nullptr;
		}
		const TSharedPtr<FJsonObject> Record = ReadJsonFile(Path);
		FString ClientRunId;
		double PidNumber = 0;
		if (!Record.IsValid() || !Record->TryGetStringField(TEXT("client_run_id"), ClientRunId)
			|| !Record->TryGetNumberField(TEXT("pid"), PidNumber))
		{
			IFileManager::Get().Delete(*Path, false, false, true);
			return nullptr;
		}
		const uint32 Pid = static_cast<uint32>(PidNumber);
		// This process's own runs are still in flight; another live editor
		// (a second instance on the same project) owns its runs.
		if (Pid == CurrentPid || IsAlive(Pid)) return nullptr;

		const TSharedPtr<FJsonObject>* End = nullptr;
		if (Record->TryGetObjectField(TEXT("end"), End) && End && End->IsValid())
		{
			return *End;
		}
		TSharedPtr<FJsonObject> Abandoned = MakeShared<FJsonObject>();
		Abandoned->SetStringField(TEXT("client_run_id"), ClientRunId);
		Abandoned->SetStringField(TEXT("ended_at"), Touched.ToIso8601());
		Abandoned->SetStringField(TEXT("status"), TEXT("abandoned"));
		Abandoned->SetStringField(TEXT("stop_reason"), TEXT("interrupted"));
		for (const TCHAR* Field : RunIdentityFields)
		{
			FString Value;
			if (Record->TryGetStringField(Field, Value)) Abandoned->SetStringField(Field, Value);
		}
		for (const TCHAR* Count : { TEXT("num_steps"), TEXT("num_tool_calls"), TEXT("input_tokens"), TEXT("output_tokens"),
			TEXT("cache_read_tokens"), TEXT("cache_creation_tokens"), TEXT("cost_usd") })
		{
			Abandoned->SetNumberField(Count, 0);
		}
		return Abandoned;
	}

	FCriticalSection GClaimLock;
	TSet<FString> GClaims;

	bool ClaimOnce(const FString& Key)
	{
		FScopeLock Guard(&GClaimLock);
		bool bAlreadyClaimed = false;
		GClaims.Add(Key, &bAlreadyClaimed);
		return !bAlreadyClaimed;
	}

	bool IsUpdateStep(const FString& Step)
	{
		static const TSet<FString> Steps = {TEXT("update_available_shown"), TEXT("update_accepted"),
			TEXT("update_dismissed"), TEXT("update_installed"), TEXT("update_failed")};
		return Steps.Contains(Step);
	}

	bool IsUpdateSource(const FString& Source)
	{
		static const TSet<FString> Sources = {TEXT("launch_banner"), TEXT("update_command"), TEXT("editor_notification")};
		return Sources.Contains(Source);
	}

	namespace
	{
		struct FVersionState
		{
			FString Version;
			FString PendingUpdate;
		};

		FVersionState ReadVersionState(const FString& StatePath)
		{
			FVersionState State;
			FString Text;
			TSharedPtr<FJsonObject> Root;
			if (FFileHelper::LoadFileToString(Text, *StatePath)
				&& FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Root) && Root.IsValid())
			{
				Root->TryGetStringField(TEXT("version"), State.Version);
				Root->TryGetStringField(TEXT("pending_update"), State.PendingUpdate);
			}
			return State;
		}

		void WriteVersionState(const FString& StatePath, const FVersionState& State)
		{
			TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();
			Root->SetStringField(TEXT("version"), State.Version);
			if (!State.PendingUpdate.IsEmpty()) Root->SetStringField(TEXT("pending_update"), State.PendingUpdate);
			FString Text;
			FJsonSerializer::Serialize(Root, TJsonWriterFactory<>::Create(&Text));
			IFileManager::Get().MakeDirectory(*FPaths::GetPath(StatePath), /*Tree=*/true);
			FFileHelper::SaveStringToFile(Text, *StatePath);
		}
	}

	FPluginVersionChange ObservePluginVersion(const FString& StatePath, const FString& CurrentVersion)
	{
		FPluginVersionChange Change;
		if (StatePath.IsEmpty() || CurrentVersion.IsEmpty()) return Change;
		FVersionState State = ReadVersionState(StatePath);
		const int32 Direction = State.Version.IsEmpty() ? 0 : KismetAIVersion::Compare(CurrentVersion, State.Version);
		const bool bReachedPending = !State.PendingUpdate.IsEmpty()
			&& KismetAIVersion::Compare(CurrentVersion, State.PendingUpdate) >= 0;
		if (Direction != 0)
		{
			Change.bChanged = true;
			Change.PreviousVersion = State.Version;
			Change.Outcome = Direction > 0 ? TEXT("upgraded") : TEXT("downgraded");
			Change.Source = !State.PendingUpdate.IsEmpty() && KismetAIVersion::Compare(CurrentVersion, State.PendingUpdate) == 0
				? TEXT("self_update") : TEXT("external");
		}
		const bool bDirty = State.Version != CurrentVersion || bReachedPending;
		State.Version = CurrentVersion;
		if (bReachedPending || Direction != 0) State.PendingUpdate.Reset();
		if (bDirty) WriteVersionState(StatePath, State);
		return Change;
	}

	void RecordPendingUpdate(const FString& StatePath, const FString& TargetVersion)
	{
		if (StatePath.IsEmpty() || TargetVersion.IsEmpty()) return;
		FVersionState State = ReadVersionState(StatePath);
		State.PendingUpdate = TargetVersion;
		WriteVersionState(StatePath, State);
	}

	FString PluginVersionStatePath()
	{
		return FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("KismetAI") / TEXT("plugin-version.json"));
	}

	TSharedRef<FJsonObject> MakeEnvelope(const TSharedPtr<FJsonObject>& Data)
	{
		TSharedRef<FJsonObject> Wrapped = MakeShared<FJsonObject>();
		// Before Initialize() the cached id is empty; the file is the source.
		Wrapped->SetStringField(TEXT("machine_id"), GMachineId.IsEmpty() ? KismetAIAuth::GetMachineId() : GMachineId);
		Wrapped->SetStringField(TEXT("plugin_version"), GPluginVersion);
		Wrapped->SetStringField(TEXT("os"), GetOSString());
		Wrapped->SetStringField(TEXT("ue_version"), GetUEVersionString());
		if (Data.IsValid())
		{
			Wrapped->SetObjectField(TEXT("data"), Data);
		}
		return Wrapped;
	}

	void ApplyVercelBypass(const TSharedRef<IHttpRequest>& Request)
	{
		TelemetryApplyVercelBypass(Request);
	}

	FString SanitizeForTelemetryWithRoots(
		FString Msg,
		const FString& ProjectDir,
		const FString& HomeDir)
	{
		// Credentials and URL/path-bearing messages are omitted wholesale. JSON
		// payloads are separately projected through a strict metadata allowlist.
		for (const TCHAR* Sensitive : { TEXT("authorization"), TEXT("x-api-key"), TEXT("api_key"), TEXT("api-key"), TEXT("access_token"), TEXT("bearer "), TEXT("://"), TEXT("/tmp/"), TEXT("/private/var/"), TEXT("/var/folders/"), TEXT("\\Temp\\") })
		{
			if (Msg.Contains(Sensitive, ESearchCase::IgnoreCase)) return TEXT("<redacted>");
		}
		if (!ProjectDir.IsEmpty()) Msg.ReplaceInline(*ProjectDir, TEXT("<ProjectDir>/"), ESearchCase::IgnoreCase);
		if (!HomeDir.IsEmpty())    Msg.ReplaceInline(*HomeDir,    TEXT("<Home>/"),       ESearchCase::IgnoreCase);

		// Catch absolute and ../-traversal home paths that UE often emits.
		// Examples replaced:
		//   /Users/foo/projects/...    /home/foo/code/...    C:\Users\foo\...
		//   ../../../../foo/projects/...  ← UE strips "/Users/" during
		//                                   relative-path normalisation, so
		//                                   the home prefix isn't visible
		//                                   when the leak surfaces; we key
		//                                   on the 2+ traversal hops as the
		//                                   structural marker instead.
		auto ReplaceAll = [&Msg](const TCHAR* Pattern)
		{
			const FRegexPattern Pat(Pattern);
			FRegexMatcher M(Pat, Msg);
			TArray<FString> Hits;
			while (M.FindNext())
			{
				Hits.AddUnique(M.GetCaptureGroup(0));
			}
			for (const FString& Hit : Hits)
			{
				Msg.ReplaceInline(*Hit, TEXT("<Home>"));
			}
		};
		// 2-or-more ../ hops followed by a name segment. Legitimate code-side
		// relative paths almost never traverse this many levels; UE emits
		// 4–6-hop traversals when stripping an absolute home dir.
		ReplaceAll(TEXT("(?:\\.\\./){2,}[^/\\s\\\"]+"));
		ReplaceAll(TEXT("/Users/[^/\\s\\\"]+"));
		ReplaceAll(TEXT("/home/[^/\\s\\\"]+"));
		ReplaceAll(TEXT("[A-Za-z]:[\\\\/]Users[\\\\/][^\\\\/\\s\\\"]+"));
		return Msg;
	}
}

// Sends the ends that earlier editor processes left behind (see
// KismetAITelemetryInternal::ReplayBodyFor). Game thread, once per start.
static void ReplayOpenRuns()
{
	using namespace KismetAITelemetryInternal;
	if (!WouldSend(ECategory::Runs)) return;
	TArray<FString> Files;
	const FString Directory = OpenRunsDirectory();
	IFileManager::Get().FindFiles(Files, *(Directory / TEXT("*.json")), true, false);
	const uint32 CurrentPid = FPlatformProcess::GetCurrentProcessId();
	int32 Sent = 0;
	for (const FString& File : Files)
	{
		const TSharedPtr<FJsonObject> Body = ReplayBodyFor(Directory / File, CurrentPid,
			[](uint32 Pid) { return FPlatformProcess::IsApplicationRunning(Pid); });
		FString ClientRunId;
		if (!Body.IsValid() || !Body->TryGetStringField(TEXT("client_run_id"), ClientRunId)) continue;
		DispatchHttpPost(TEXT("/api/v1/telemetry/runs/end"), Body, ECategory::Runs,
			[ClientRunId](int32 Code) { SettleOpenRun(ClientRunId, Code); });
		++Sent;
	}
	if (Sent > 0)
	{
		UE_LOG(LogKismetAITelemetry, Log, TEXT("Telemetry: sent the final status of %d run(s) left open by an earlier editor session"), Sent);
	}
}

// ─── Public API ────────────────────────────────────────────────────────────

void KismetAITelemetry::Initialize()
{
	if (GInitialized)
	{
		return;
	}
	GInitialized = true;

	const FString Disable = FPlatformMisc::GetEnvironmentVariable(TEXT("KISMET_TELEMETRY_DISABLE"));
	GEnabled = !(Disable == TEXT("1") || Disable.Equals(TEXT("true"), ESearchCase::IgnoreCase));

	GMachineId = KismetAIAuth::GetMachineId();

	if (TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("KismetAI")))
	{
		GPluginVersion = Plugin->GetDescriptor().VersionName;
	}

	// Install log forwarder. GLog is the global engine log; FOutputDevice is
	// owned by us — must remove + delete in Shutdown.
	if (GLog && !GLogForwarder)
	{
		GLogForwarder = new FKismetAILogForwarder();
		GLog->AddOutputDevice(GLogForwarder);
	}

	// Scan crash dir async — never block startup on disk.
	AsyncTask(ENamedThreads::AnyBackgroundThreadNormalTask, []() { ScanCrashesOnce(); });

	// Runs a previous editor session left open. Delayed so the sign-in
	// session and /me preferences are loaded first; skipped when not sending.
	FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([](float)
	{
		if (GInitialized) ReplayOpenRuns();
		return false;
	}), 15.0f);

	// plugin_loaded heartbeat.
	TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
	Payload->SetStringField(TEXT("hostname"), FPlatformProcess::ComputerName());
	ReportEvent(TEXT("plugin_loaded"), Payload);

	// Version adoption: report once when this project last ran another version.
	const KismetAITelemetryInternal::FPluginVersionChange Change = KismetAITelemetryInternal::ObservePluginVersion(
		KismetAITelemetryInternal::PluginVersionStatePath(), GPluginVersion);
	if (Change.bChanged)
	{
		TSharedPtr<FJsonObject> ChangePayload = MakeShared<FJsonObject>();
		ChangePayload->SetStringField(TEXT("previous_version"), Change.PreviousVersion);
		ChangePayload->SetStringField(TEXT("outcome"), Change.Outcome);
		ChangePayload->SetStringField(TEXT("source"), Change.Source);
		ReportEvent(TEXT("plugin_version_changed"), ChangePayload);
	}

	UE_LOG(LogKismetAITelemetry, Log, TEXT("Telemetry initialized (enabled=%d, machine=%s)"),
		GEnabled ? 1 : 0, *GMachineId);
}

void KismetAITelemetry::Shutdown()
{
	if (!GInitialized)
	{
		return;
	}

	TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
	ReportEvent(TEXT("plugin_unloaded"), Payload);

	if (GLog && GLogForwarder)
	{
		GLog->RemoveOutputDevice(GLogForwarder);
		delete GLogForwarder;
		GLogForwarder = nullptr;
	}

	GInitialized = false;
	GEnabled = false;
}

bool KismetAITelemetry::IsEnabled()
{
	return GInitialized && GEnabled;
}

void KismetAITelemetry::UpdatePrefs(bool bRuns, bool bToolCalls, bool bErrors, bool bCrashes)
{
	GPrefRuns      = bRuns;
	GPrefToolCalls = bToolCalls;
	GPrefErrors    = bErrors;
	GPrefCrashes   = bCrashes;
	UE_LOG(LogKismetAITelemetry, Verbose,
		TEXT("Telemetry prefs updated: runs=%d tool_calls=%d errors=%d crashes=%d"),
		bRuns ? 1 : 0, bToolCalls ? 1 : 0, bErrors ? 1 : 0, bCrashes ? 1 : 0);
}

void KismetAITelemetry::UpdateConsent(bool bConsented)
{
	GConsentKnown = true;
	GConsented    = bConsented;
	UE_LOG(LogKismetAITelemetry, Verbose,
		TEXT("Telemetry consent updated: known=1 consented=%d"), bConsented ? 1 : 0);
}

bool KismetAITelemetry::IsConsentKnown()
{
	return GConsentKnown;
}

bool KismetAITelemetry::HasConsented()
{
	return GConsented;
}

FString KismetAITelemetry::GetLocalLogPath()
{
	return KismetAIDiagnostics::GetSafeLogPath();
}

void KismetAITelemetry::ReportRunStarted(const FRunStartPayload& P)
{
	if (!GInitialized) return;
	TSharedPtr<FJsonObject> Body = MakeShared<FJsonObject>();
	Body->SetStringField(TEXT("client_run_id"), P.ClientRunId);
	Body->SetStringField(TEXT("started_at"), P.StartedAt.ToIso8601());
	KismetAITelemetryInternal::SetRunIdentity(Body.ToSharedRef(), P.Model, P.ModelIdSource, P.PluginVersion);
	Body->SetStringField(TEXT("session_id"), P.SessionId);
	Body->SetStringField(TEXT("initial_prompt"), P.InitialPrompt.Left(4000));
	Body->SetStringField(TEXT("project_name"), HashProjectName(P.ProjectName));
	Body->SetStringField(TEXT("blueprint_path"), P.BlueprintPath);
	// Only a start that is sent leaves a backend row to close.
	if (WouldSend(ECategory::Runs))
	{
		KismetAITelemetryInternal::RecordOpenRun(P.ClientRunId, FPlatformProcess::GetCurrentProcessId(), Body);
	}
	DispatchHttpPost(TEXT("/api/v1/telemetry/runs/start"), Body, ECategory::Runs);
}

void KismetAITelemetry::ReportRunMessage(const FRunMessagePayload& P)
{
	if (!GInitialized) return;
	TSharedPtr<FJsonObject> Body = MakeShared<FJsonObject>();
	Body->SetStringField(TEXT("client_run_id"), P.ClientRunId);
	Body->SetNumberField(TEXT("idx"), P.Idx);
	Body->SetStringField(TEXT("role"), P.Role);
	if (P.Content.IsValid())
	{
		Body->SetField(TEXT("content"), P.Content);
	}
	if (!P.Model.IsEmpty()) Body->SetStringField(TEXT("model"), P.Model);
	Body->SetNumberField(TEXT("input_tokens"), P.InputTokens);
	Body->SetNumberField(TEXT("output_tokens"), P.OutputTokens);
	Body->SetNumberField(TEXT("cache_read_tokens"), P.CacheReadTokens);
	Body->SetNumberField(TEXT("cache_creation_tokens"), P.CacheCreationTokens);
	Body->SetNumberField(TEXT("duration_ms"), P.DurationMs);
	KismetAITelemetryInternal::TouchOpenRun(P.ClientRunId);
	DispatchHttpPost(TEXT("/api/v1/telemetry/runs/message"), Body, ECategory::Runs);
}

TSharedRef<FJsonObject> KismetAITelemetryInternal::BuildRunEndBody(const KismetAITelemetry::FRunEndPayload& P)
{
	TSharedRef<FJsonObject> Body = MakeShared<FJsonObject>();
	Body->SetStringField(TEXT("client_run_id"), P.ClientRunId);
	Body->SetStringField(TEXT("ended_at"), P.EndedAt.ToIso8601());
	SetRunIdentity(Body, P.Model, P.ModelIdSource, P.PluginVersion);
	Body->SetStringField(TEXT("status"), P.Status);
	Body->SetStringField(TEXT("stop_reason"),
		RunEndStopReason(P.Status, P.StopReason, P.FailureReason));
	Body->SetNumberField(TEXT("num_steps"), P.NumSteps);
	Body->SetNumberField(TEXT("num_tool_calls"), P.NumToolCalls);
	Body->SetNumberField(TEXT("input_tokens"), P.InputTokens);
	Body->SetNumberField(TEXT("output_tokens"), P.OutputTokens);
	Body->SetNumberField(TEXT("cache_read_tokens"), P.CacheReadTokens);
	Body->SetNumberField(TEXT("cache_creation_tokens"), P.CacheCreationTokens);
	Body->SetNumberField(TEXT("cost_usd"), P.CostUSD);
	if (!P.Verification.IsEmpty())
	{
		Body->SetStringField(TEXT("verification"), P.Verification);
		Body->SetNumberField(TEXT("changed_asset_count"), P.ChangedAssetCount);
	}
	if (!P.ErrorMessage.IsEmpty())
	{
		Body->SetStringField(TEXT("error_message"), SanitizeForTelemetry(P.ErrorMessage).Left(2000));
	}
	return Body;
}

void KismetAITelemetry::ReportRunEnded(const FRunEndPayload& P)
{
	if (!GInitialized) return;
	const TSharedPtr<FJsonObject> Body = KismetAITelemetryInternal::BuildRunEndBody(P);
	// Kept until the backend answers: an editor exit skips the network, and a
	// failed request is retried by the next start.
	if (KismetAITelemetryInternal::RecordOpenRunEnd(P.ClientRunId, KismetAIDiagnostics::SafeProjection(Body)))
	{
		const FString ClientRunId = P.ClientRunId;
		DispatchHttpPost(TEXT("/api/v1/telemetry/runs/end"), Body, ECategory::Runs,
			[ClientRunId](int32 Code) { KismetAITelemetryInternal::SettleOpenRun(ClientRunId, Code); });
		return;
	}
	DispatchHttpPost(TEXT("/api/v1/telemetry/runs/end"), Body, ECategory::Runs);
}

void KismetAITelemetry::ReportToolCall(
	const FString& ClientRunId,
	const FString& ToolName,
	bool bSuccess,
	int32 ResultBytes,
	int32 DurationMs,
	const FString& ErrorMessage)
{
	if (!GInitialized) return;
	TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
	Payload->SetStringField(TEXT("client_run_id"), ClientRunId);
	Payload->SetStringField(TEXT("tool"), ToolName);
	Payload->SetBoolField(TEXT("success"), bSuccess);
	Payload->SetNumberField(TEXT("result_bytes"), ResultBytes);
	Payload->SetNumberField(TEXT("duration_ms"), DurationMs);
	if (!ErrorMessage.IsEmpty())
	{
		Payload->SetStringField(TEXT("error"), SanitizeForTelemetry(ErrorMessage).Left(2000));
	}
	ReportEvent(TEXT("tool_call"), Payload);
}

void KismetAITelemetry::ReportEvent(const FString& Type, TSharedPtr<FJsonObject> Payload)
{
	if (!GInitialized) return;
	TSharedPtr<FJsonObject> Body = MakeShared<FJsonObject>();
	Body->SetStringField(TEXT("type"), Type);
	Body->SetStringField(TEXT("created_at"), FDateTime::UtcNow().ToIso8601());
	// Copy, so the caller's object is not changed, and stamp the version:
	// events.payload is the only per-event record the backend keeps.
	TSharedPtr<FJsonObject> Stamped = MakeShared<FJsonObject>();
	if (Payload.IsValid()) Stamped->Values = Payload->Values;
	if (!GPluginVersion.IsEmpty() && !Stamped->HasField(TEXT("plugin_version")))
	{
		Stamped->SetStringField(TEXT("plugin_version"), GPluginVersion);
	}
	Body->SetObjectField(TEXT("payload"), Stamped);
	DispatchHttpPost(TEXT("/api/v1/telemetry/events"), Body, KismetAITelemetryInternal::CategoryForEventType(Type));
}

void KismetAITelemetry::ReportPanelOpened()
{
	if (!KismetAITelemetryInternal::ClaimOnce(TEXT("panel_opened"))) return;
	ReportEvent(TEXT("panel_opened"), MakeShared<FJsonObject>());
}

void KismetAITelemetry::ReportProviderConfigured(const FString& ProviderId)
{
	if (ProviderId.IsEmpty() || !KismetAITelemetryInternal::ClaimOnce(TEXT("provider_configured:") + ProviderId)) return;
	TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
	Payload->SetStringField(TEXT("provider"), ProviderId);
	ReportEvent(TEXT("provider_configured"), Payload);
}

void KismetAITelemetry::ReportProviderConfigChange(const FKismetAIAgentConfig& Before, const FKismetAIAgentConfig& After)
{
	for (const FString& ProviderId : KismetAITelemetryInternal::ConfiguredProviders(Before, After))
	{
		ReportProviderConfigured(ProviderId);
	}
}

void KismetAITelemetry::ReportRunBlocked(const FString& FailureCode, const TCHAR* EntryPoint)
{
	TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
	Payload->SetStringField(TEXT("failure_code"), FailureCode);
	Payload->SetStringField(TEXT("entry_point"), EntryPoint);
	ReportEvent(TEXT("run_blocked"), Payload);
}

bool KismetAITelemetry::ReportUpdateStep(const FString& Step, const FString& Source,
	const FString& LatestVersion, const FString& FailureCode)
{
	if (!KismetAITelemetryInternal::IsUpdateStep(Step) || !KismetAITelemetryInternal::IsUpdateSource(Source)) return false;
	TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
	Payload->SetStringField(TEXT("source"), Source);
	if (!LatestVersion.IsEmpty()) Payload->SetStringField(TEXT("latest_version"), LatestVersion);
	if (Step == TEXT("update_failed") && !FailureCode.IsEmpty()) Payload->SetStringField(TEXT("failure_code"), FailureCode);
	ReportEvent(Step, Payload);
	return true;
}

void KismetAITelemetry::NoteUpdateInstalled(const FString& TargetVersion)
{
	KismetAITelemetryInternal::RecordPendingUpdate(KismetAITelemetryInternal::PluginVersionStatePath(), TargetVersion);
}

void KismetAITelemetry::ReportCrash(TSharedPtr<FJsonObject> CrashData)
{
	if (!GInitialized) return;
	if (!CrashData.IsValid())
	{
		CrashData = MakeShared<FJsonObject>();
	}
	DispatchHttpPost(TEXT("/api/v1/telemetry/crashes"), CrashData, ECategory::Crashes);
}
