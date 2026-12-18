// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#include "KismetAILifecycle.h"
#include "KismetAIModule.h"
#include "KismetAIPaths.h"
#include "KismetAIVersion.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "FileHelpers.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Docking/TabManager.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "Misc/App.h"
#include "Misc/FileHelper.h"
#include "Misc/OutputDevice.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "Modules/ModuleManager.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "UObject/Package.h"

#if PLATFORM_WINDOWS && WITH_LIVE_CODING
#include "ILiveCodingModule.h"
#define KISMETAI_LIVE_CODING 1
#else
#define KISMETAI_LIVE_CODING 0
#endif

DEFINE_LOG_CATEGORY_STATIC(LogKismetAILifecycle, Log, All);

namespace
{
	// The reply is written by later transport ticks; quitting in the same frame
	// would drop it.
	constexpr float QuitDelaySeconds = 0.25f;
	constexpr float CompilePollSeconds = 0.1f;
	// The module logs the result on the tick after the compile ends. Past this
	// the engine has changed what it logs, and the outcome is unknown.
	constexpr double CompileResultGraceSeconds = 5.0;
	constexpr double CompileTimeoutSeconds = 900.0;

	TArray<TSharedPtr<FJsonValue>> ToJsonArray(const TArray<FString>& Strings)
	{
		TArray<TSharedPtr<FJsonValue>> Out;
		for (const FString& S : Strings) Out.Add(MakeShared<FJsonValueString>(S));
		return Out;
	}

	TArray<FString> NamesOf(const TArray<UPackage*>& Packages)
	{
		TArray<FString> Out;
		for (const UPackage* Package : Packages) Out.Add(Package->GetName());
		Out.Sort();
		return Out;
	}

	FKismetAILifecycle::FReply Refuse(int32 Status, const TCHAR* Code, const FString& Message)
	{
		FKismetAILifecycle::FReply Reply;
		Reply.Status = Status;
		Reply.ErrorCode = Code;
		Reply.Message = Message;
		return Reply;
	}

#if KISMETAI_LIVE_CODING
	// Live Coding logs from its own threads as well as the game thread.
	class FLiveCodingLogCapture final : public FOutputDevice
	{
	public:
		virtual void Serialize(const TCHAR* V, ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			static const FName LiveCodingCategory(TEXT("LogLiveCoding"));
			if (Category != LiveCodingCategory) return;
			FScopeLock Lock(&Mutex);
			Lines.Add(V);
		}
		virtual bool CanBeUsedOnAnyThread() const override { return true; }
		virtual bool CanBeUsedOnMultipleThreads() const override { return true; }
		TArray<FString> Get() const { FScopeLock Lock(&Mutex); return Lines; }
		void Reset() { FScopeLock Lock(&Mutex); Lines.Reset(); }
	private:
		mutable FCriticalSection Mutex;
		TArray<FString> Lines;
	};
#endif

	class FEngineLiveCoding final : public IKismetAILiveCoding
	{
	public:
		virtual ~FEngineLiveCoding() override { EndCompile(); }

#if KISMETAI_LIVE_CODING
		static ILiveCodingModule* Module()
		{
			return FModuleManager::GetModulePtr<ILiveCodingModule>(LIVE_CODING_MODULE_NAME);
		}
		virtual bool IsAvailable() const override { return Module() != nullptr; }
		virtual bool IsSessionActive() const override { return Module() && Module()->HasStarted(); }
		virtual bool IsCompiling() const override { return Module() && Module()->IsCompiling(); }

		virtual bool StartCompile(FString& OutError) override
		{
			ILiveCodingModule* LiveCoding = Module();
			if (!LiveCoding)
			{
				OutError = TEXT("The LiveCoding module is not loaded");
				return false;
			}
			EndCompile();
			Capture.Reset();
			StartedUtc = FDateTime::UtcNow();
			GLog->AddOutputDevice(&Capture);
			bCapturing = true;
			ELiveCodingCompileResult Result = ELiveCodingCompileResult::Failure;
			if (LiveCoding->Compile(ELiveCodingCompileFlags::None, &Result)) return true;
			EndCompile();
			const FText& EnableError = LiveCoding->GetEnableErrorText();
			OutError = Result == ELiveCodingCompileResult::CompileStillActive
				? TEXT("A Live Coding compile is already running")
				: EnableError.IsEmpty() ? TEXT("Live Coding could not start") : EnableError.ToString();
			return false;
		}

		virtual TArray<FString> GetLog() const override
		{
			GLog->FlushThreadedLogs();
			return Capture.Get();
		}

		virtual void EndCompile() override
		{
			if (bCapturing && GLog) GLog->RemoveOutputDevice(&Capture);
			bCapturing = false;
		}

		virtual TArray<FString> GetCompilerErrors() const override
		{
			// The Live Coding console runs UBT with its default log, and shows the
			// compiler output only in its own window.
			const FString Path = FApp::IsEngineInstalled()
				? FPaths::Combine(FPlatformProcess::UserSettingsDir(), TEXT("UnrealBuildTool"), TEXT("Log.txt"))
				: FPaths::Combine(FPaths::EngineDir(), TEXT("Programs"), TEXT("UnrealBuildTool"), TEXT("Log.txt"));
			if (IFileManager::Get().GetTimeStamp(*Path) < StartedUtc) return {};
			FString Text;
			if (!FFileHelper::LoadFileToString(Text, *Path, FFileHelper::EHashOptions::None, FILEREAD_AllowWrite)) return {};
			return KismetAILifecycle::ExtractCompilerErrors(Text);
		}

	private:
		FLiveCodingLogCapture Capture;
		FDateTime StartedUtc;
		bool bCapturing = false;
#else
		virtual bool IsAvailable() const override { return false; }
		virtual bool IsSessionActive() const override { return false; }
		virtual bool IsCompiling() const override { return false; }
		virtual bool StartCompile(FString& OutError) override { OutError = TEXT("Live Coding is not available"); return false; }
		virtual TArray<FString> GetLog() const override { return {}; }
		virtual void EndCompile() override {}
		virtual TArray<FString> GetCompilerErrors() const override { return {}; }
#endif
	};

	bool ReadLock(const FString& Path, uint32& OutPid)
	{
		FString Text;
		TSharedPtr<FJsonObject> Json;
		if (!FFileHelper::LoadFileToString(Text, *Path)
			|| !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Json) || !Json.IsValid())
		{
			return false;
		}
		return Json->TryGetNumberField(TEXT("pid"), OutPid);
	}
}

// ─────────────────────────────────────────────────────────────────────────────
// Logs and lockfile
// ─────────────────────────────────────────────────────────────────────────────

EKismetAILiveCodingOutcome KismetAILifecycle::ClassifyLiveCodingLog(const TArray<FString>& Lines)
{
	for (int32 Index = Lines.Num() - 1; Index >= 0; --Index)
	{
		const FString& Line = Lines[Index];
		if (Line.StartsWith(TEXT("Live coding succeeded")))
		{
			return Line.Contains(TEXT("no code changes detected"))
				? EKismetAILiveCodingOutcome::NoChanges : EKismetAILiveCodingOutcome::Patched;
		}
		if (Line.StartsWith(TEXT("Live coding canceled"))) return EKismetAILiveCodingOutcome::Cancelled;
		if (Line.StartsWith(TEXT("Live coding failed"))) return EKismetAILiveCodingOutcome::Failed;
	}
	return EKismetAILiveCodingOutcome::Pending;
}

TArray<FString> KismetAILifecycle::ExtractCompilerErrors(const FString& UbtLog)
{
	TArray<FString> Lines;
	UbtLog.ParseIntoArrayLines(Lines);
	// Another UBT run may have replaced the log since. Its header has the command line.
	const bool bLiveCodingBuild = Lines.ContainsByPredicate([](const FString& Line) { return Line.Contains(TEXT("-LiveCoding")); });
	TArray<FString> Out;
	if (!bLiveCodingBuild) return Out;
	for (const FString& Line : Lines)
	{
		if (Line.Contains(TEXT("): error ")) || Line.Contains(TEXT("): fatal error "))
			|| Line.Contains(TEXT(": error LNK")) || Line.Contains(TEXT(": fatal error LNK")))
		{
			Out.AddUnique(Line.TrimStartAndEnd());
		}
	}
	return Out;
}

FString KismetAILifecycle::GetLockPath()
{
	return FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("KismetAI") / TEXT("editor.lock.json"));
}

bool KismetAILifecycle::ShouldWriteLock()
{
	return !IsRunningCommandlet() && !FApp::IsUnattended() && !GIsAutomationTesting;
}

bool KismetAILifecycle::WriteLock(const FString& Path, uint32 Port)
{
	const uint32 Pid = FPlatformProcess::GetCurrentProcessId();
	uint32 Owner = 0;
	if (ReadLock(Path, Owner) && Owner != Pid && FPlatformProcess::IsApplicationRunning(Owner)
		&& FPlatformProcess::GetApplicationName(Owner).Contains(TEXT("UnrealEditor")))
	{
		// The name check keeps a stale lock whose pid Windows gave to another
		// program from blocking every later editor.
		UE_LOG(LogKismetAILifecycle, Log, TEXT("Lockfile %s belongs to running editor %u"), *Path, Owner);
		return false;
	}

	const TSharedRef<FJsonObject> Json = MakeShared<FJsonObject>();
	Json->SetNumberField(TEXT("schema"), 1);
	Json->SetNumberField(TEXT("pid"), Pid);
	Json->SetNumberField(TEXT("port"), Port);
	Json->SetStringField(TEXT("project"), FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath()));
	Json->SetStringField(TEXT("engine_dir"), FPaths::ConvertRelativePathToFull(FPaths::EngineDir()));
	Json->SetStringField(TEXT("plugin_version"), KismetAIVersion::Current());
	// Where server_token is. The token itself stays out of the project folder.
	Json->SetStringField(TEXT("config_dir"), KismetAIPaths::GetConfigDir());
	Json->SetStringField(TEXT("started_at"), FDateTime::UtcNow().ToIso8601());
	FString Text;
	FJsonSerializer::Serialize(Json, TJsonWriterFactory<>::Create(&Text));

	// A reader polls this path, so it must never see half a file.
	const FString Temp = FString::Printf(TEXT("%s.%u.tmp"), *Path, Pid);
	if (!FFileHelper::SaveStringToFile(Text, *Temp, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM)
		|| !IFileManager::Get().Move(*Path, *Temp))
	{
		UE_LOG(LogKismetAILifecycle, Warning, TEXT("Could not write the editor lockfile %s"), *Path);
		return false;
	}
	return true;
}

void KismetAILifecycle::RemoveLock(const FString& Path)
{
	uint32 Owner = 0;
	if (ReadLock(Path, Owner) && Owner == FPlatformProcess::GetCurrentProcessId())
	{
		IFileManager::Get().Delete(*Path);
	}
}

// ─────────────────────────────────────────────────────────────────────────────
// Health, quit, Live Coding
// ─────────────────────────────────────────────────────────────────────────────

FKismetAILifecycle::FKismetAILifecycle()
	: EngineLiveCoding(MakeShared<FEngineLiveCoding>())
{
}

FKismetAILifecycle::~FKismetAILifecycle()
{
	FTSTicker::RemoveTicker(QuitHandle);
	FTSTicker::RemoveTicker(CompileHandle);
}

IKismetAILiveCoding& FKismetAILifecycle::LiveCoding() const
{
	return LiveCodingForTests.IsValid() ? *LiveCodingForTests : *EngineLiveCoding;
}

TArray<UPackage*> FKismetAILifecycle::GetDirtyPackages() const
{
	TArray<UPackage*> Dirty;
	FEditorFileUtils::GetDirtyPackages(Dirty);
	if (IgnorePackageForTests) Dirty.RemoveAll([this](UPackage* Package) { return IgnorePackageForTests(Package); });
	return Dirty;
}

FKismetAILifecycle::FReply FKismetAILifecycle::Health(uint32 Port) const
{
	check(IsInGameThread());
	FReply Reply;
	TArray<FString> WaitingFor;
	if (IsQuitPending() || IsEngineExitRequested()) WaitingFor.Add(TEXT("quitting"));
	if (!GIsRunning || !GEditor) WaitingFor.Add(TEXT("editor_startup"));
	bool bLoadingAssets = true;
	if (IsLoadingAssetsForTests)
	{
		bLoadingAssets = IsLoadingAssetsForTests();
	}
	else if (const FAssetRegistryModule* Registry = FModuleManager::GetModulePtr<FAssetRegistryModule>(TEXT("AssetRegistry")))
	{
		bLoadingAssets = Registry->Get().IsLoadingAssets();
	}
	if (bLoadingAssets) WaitingFor.Add(TEXT("asset_registry"));
	const bool bBusy = FKismetAIModule::GetEditorObjectAccessError().IsSet();
	if (bBusy) WaitingFor.Add(TEXT("editor_busy"));

	Reply.Data->SetBoolField(TEXT("ready"), WaitingFor.IsEmpty());
	Reply.Data->SetArrayField(TEXT("waiting_for"), ToJsonArray(WaitingFor));
	Reply.Data->SetNumberField(TEXT("pid"), FPlatformProcess::GetCurrentProcessId());
	Reply.Data->SetNumberField(TEXT("port"), Port);
	Reply.Data->SetStringField(TEXT("version"), KismetAIVersion::Current());
	Reply.Data->SetStringField(TEXT("project"), FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath()));
	// Listing packages walks the object table, which a save or GC forbids.
	if (!bBusy && GEditor) Reply.Data->SetArrayField(TEXT("dirty_packages"), ToJsonArray(NamesOf(GetDirtyPackages())));
	const TSharedRef<FJsonObject> Live = MakeShared<FJsonObject>();
	Live->SetBoolField(TEXT("available"), LiveCoding().IsAvailable());
	Live->SetBoolField(TEXT("session_active"), LiveCoding().IsSessionActive());
	Live->SetBoolField(TEXT("compiling"), LiveCoding().IsCompiling() || CompileHandle.IsValid());
	Reply.Data->SetObjectField(TEXT("live_coding"), Live);

	if (!WaitingFor.IsEmpty())
	{
		Reply.Status = 503;
		Reply.ErrorCode = TEXT("EDITOR_NOT_READY");
		Reply.Message = FString::Printf(TEXT("The editor is not ready: %s"), *FString::Join(WaitingFor, TEXT(", ")));
	}
	return Reply;
}

FKismetAILifecycle::FReply FKismetAILifecycle::Quit(const FString& Unsaved)
{
	check(IsInGameThread());
	const bool bSave = Unsaved == TEXT("save");
	const bool bDiscard = Unsaved == TEXT("discard");
	if (!bSave && !bDiscard && Unsaved != TEXT("refuse"))
	{
		return Refuse(400, TEXT("INVALID_FIELD"), TEXT("'unsaved' must be \"refuse\", \"save\" or \"discard\""));
	}
	if (IsQuitPending())
	{
		FReply Already;
		Already.Data->SetBoolField(TEXT("quitting"), true);
		return Already;
	}
	if (LiveCoding().IsCompiling())
	{
		return Refuse(409, TEXT("LIVE_CODING_ACTIVE"), TEXT("A Live Coding compile is running. Quit after it ends."));
	}

	const TArray<UPackage*> Dirty = GetDirtyPackages();
	const TArray<FString> DirtyNames = NamesOf(Dirty);
	if (Dirty.Num() > 0 && !bDiscard)
	{
		if (!bSave)
		{
			FReply Reply = Refuse(409, TEXT("UNSAVED_PACKAGES"), FString::Printf(
				TEXT("%d package(s) have unsaved changes. Pass \"unsaved\": \"save\" or \"discard\"."), Dirty.Num()));
			Reply.Data->SetArrayField(TEXT("packages"), ToJsonArray(DirtyNames));
			return Reply;
		}
		// A map that was never saved has no file name, and choosing one takes a
		// dialog. Refuse before saving anything.
		const TArray<FString> NoFile = DirtyNames.FilterByPredicate([](const FString& Name)
		{
			return FPackageName::IsTempPackage(Name) || !FPackageName::IsValidLongPackageName(Name);
		});
		if (NoFile.Num() > 0)
		{
			FReply Reply = Refuse(409, TEXT("UNSAVEABLE_PACKAGES"),
				TEXT("Some packages were never saved and need a name chosen in the editor. Nothing was saved."));
			Reply.Data->SetArrayField(TEXT("packages"), ToJsonArray(NoFile));
			return Reply;
		}
		// Runs as an unattended script inside, so no checkout or Save As dialog opens.
		UEditorLoadingAndSavingUtils::SavePackages(Dirty, /*bOnlyDirty=*/true);
		// The return value is also false for a partial save; what is still dirty is the fact.
		const TArray<UPackage*> Left = GetDirtyPackages();
		if (Left.Num() > 0)
		{
			FReply Reply = Refuse(409, TEXT("SAVE_FAILED"), FString::Printf(
				TEXT("%d package(s) could not be saved (read-only file, or a save error in the log). The editor keeps running."), Left.Num()));
			Reply.Data->SetArrayField(TEXT("packages"), ToJsonArray(NamesOf(Left)));
			return Reply;
		}
	}

	FReply Reply;
	Reply.Data->SetBoolField(TEXT("quitting"), true);
	Reply.Data->SetArrayField(TEXT("saved"), ToJsonArray(bSave ? DirtyNames : TArray<FString>()));
	Reply.Data->SetArrayField(TEXT("discarded"), ToJsonArray(bDiscard ? DirtyNames : TArray<FString>()));
	ScheduleQuit();
	return Reply;
}

void FKismetAILifecycle::ScheduleQuit()
{
	QuitHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([this](float) -> bool
	{
		if (FKismetAIModule::GetEditorObjectAccessError().IsSet()) return true;
		QuitHandle.Reset();
		if (QuitForTests)
		{
			QuitForTests();
			return false;
		}
		// What closing the window does before its prompts.
		if (FSlateApplication::IsInitialized() && FGlobalTabmanager::Get()->CanSavePersistentLayouts())
		{
			FGlobalTabmanager::Get()->SaveAllVisualState();
		}
		// Not CLOSE_SLATE_MAINFRAME: that asks about unsaved packages and can ask
		// to confirm the close. The caller has already answered both.
		GEngine->DeferredCommands.Add(TEXT("QUIT_EDITOR"));
		return false;
	}), QuitDelaySeconds);
}

void FKismetAILifecycle::CompileLiveCoding(TFunction<void(const FReply&)> OnDone)
{
	check(IsInGameThread());
	if (!LiveCoding().IsAvailable())
	{
		OnDone(Refuse(501, TEXT("LIVE_CODING_UNAVAILABLE"), TEXT("This editor has no Live Coding module")));
		return;
	}
	if (IsQuitPending())
	{
		OnDone(Refuse(409, TEXT("EDITOR_QUITTING"), TEXT("The editor is quitting")));
		return;
	}
	if (CompileHandle.IsValid() || LiveCoding().IsCompiling())
	{
		OnDone(Refuse(409, TEXT("LIVE_CODING_ACTIVE"), TEXT("A Live Coding compile is already running")));
		return;
	}
	FString Error;
	if (!LiveCoding().StartCompile(Error))
	{
		OnDone(Refuse(409, TEXT("LIVE_CODING_NOT_STARTED"), Error));
		return;
	}
	CompileDone = MoveTemp(OnDone);
	CompileStartedAt = FPlatformTime::Seconds();
	CompileIdleSince = 0.0;
	// Polled, not WaitForCompletion: that flag holds the game thread behind a
	// progress dialog for the whole compile, and no route could answer.
	CompileHandle = FTSTicker::GetCoreTicker().AddTicker(
		FTickerDelegate::CreateRaw(this, &FKismetAILifecycle::TickCompile), CompilePollSeconds);
}

bool FKismetAILifecycle::TickCompile(float)
{
	const double Now = FPlatformTime::Seconds();
	const double Elapsed = Now - CompileStartedAt;
	const bool bCompiling = LiveCoding().IsCompiling();
	if (bCompiling && Elapsed < CompileTimeoutSeconds)
	{
		CompileIdleSince = 0.0;
		return true;
	}
	const TArray<FString> Log = LiveCoding().GetLog();
	const EKismetAILiveCodingOutcome Outcome = KismetAILifecycle::ClassifyLiveCodingLog(Log);
	if (!bCompiling && Outcome == EKismetAILiveCodingOutcome::Pending)
	{
		if (CompileIdleSince == 0.0) CompileIdleSince = Now;
		if (Now - CompileIdleSince < CompileResultGraceSeconds) return true;
	}

	FReply Reply;
	if (bCompiling)
	{
		Reply = Refuse(504, TEXT("LIVE_CODING_TIMEOUT"), TEXT("The Live Coding compile did not end in time and is still running"));
	}
	else
	{
		switch (Outcome)
		{
		case EKismetAILiveCodingOutcome::Patched:
			Reply.Data->SetStringField(TEXT("result"), TEXT("patched"));
			break;
		case EKismetAILiveCodingOutcome::NoChanges:
			Reply.Data->SetStringField(TEXT("result"), TEXT("no_changes"));
			break;
		case EKismetAILiveCodingOutcome::Cancelled:
			Reply = Refuse(409, TEXT("LIVE_CODING_CANCELLED"), TEXT("The Live Coding compile was cancelled"));
			break;
		case EKismetAILiveCodingOutcome::Failed:
			Reply = Refuse(422, TEXT("LIVE_CODING_FAILED"), TEXT("The Live Coding compile failed. The editor still runs the old code."));
			Reply.Data->SetArrayField(TEXT("compiler_errors"), ToJsonArray(LiveCoding().GetCompilerErrors()));
			break;
		case EKismetAILiveCodingOutcome::Pending:
			Reply = Refuse(500, TEXT("LIVE_CODING_RESULT_UNKNOWN"),
				TEXT("The compile ended but the engine logged no result. Do not assume the patch was applied."));
			break;
		}
	}
	Reply.Data->SetNumberField(TEXT("seconds"), Elapsed);
	Reply.Data->SetArrayField(TEXT("log"), ToJsonArray(Log));
	FinishCompile(Reply);
	return false;
}

void FKismetAILifecycle::FinishCompile(const FReply& Reply)
{
	CompileHandle.Reset();
	LiveCoding().EndCompile();
	// Moved out first: the callback may start another compile.
	const TFunction<void(const FReply&)> Done = MoveTemp(CompileDone);
	CompileDone = nullptr;
	if (Done) Done(Reply);
}
