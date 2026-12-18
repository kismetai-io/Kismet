// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0
//
// /api/v1/editor/*: health, quit and Live Coding, through the product router so
// the auth gate is part of every test. Quitting and Live Coding are replaced by
// seams: the real ones would end or patch the editor that runs the tests.

#include "KismetAIModule.h"
#include "KismetAIEngineCompat.h"
#include "KismetAIHttpTransport.h"
#include "KismetAILifecycle.h"
#include "KismetAIServerAuth.h"
#include "DisposableContent.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "HttpServerResponse.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/AutomationTest.h"
#include "Misc/EngineVersionComparison.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "UObject/Package.h"

struct FKismetAILifecycleTestAccess
{
	static FKismetAILifecycle& Lifecycle() { return *FKismetAIModule::Get().Lifecycle; }
	static TSharedPtr<FKismetAIHttpTransport> Router() { return FKismetAIModule::Get().HttpRouter; }
};

namespace
{
	constexpr auto LifecycleFlags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

	struct FAnswer
	{
		int32 Calls = 0;
		int32 Status = 0;
		TSharedPtr<FJsonObject> Json;

		FString ErrorCode() const
		{
			const TSharedPtr<FJsonObject>* Error = nullptr;
			return Json.IsValid() && Json->TryGetObjectField(TEXT("error"), Error) ? (*Error)->GetStringField(TEXT("error_code")) : FString();
		}
		TSharedPtr<FJsonObject> Data() const
		{
			const TSharedPtr<FJsonObject>* Out = nullptr;
			return Json.IsValid() && Json->TryGetObjectField(TEXT("data"), Out) ? *Out : MakeShared<FJsonObject>();
		}
		TArray<FString> Strings(const TCHAR* Field) const
		{
			TArray<FString> Out;
			Data()->TryGetStringArrayField(Field, Out);
			return Out;
		}
	};

	TSharedRef<FAnswer> Send(const TCHAR* Path, EHttpServerRequestVerbs Verb, const FString& Body = FString(), bool bToken = true)
	{
		const TSharedRef<FAnswer> Answer = MakeShared<FAnswer>();
		const TSharedPtr<FHttpServerRequest> Request = MakeShared<FHttpServerRequest>();
		KismetAIHttpCompat::SetRequestPath(*Request, Path);
		Request->Verb = Verb;
		if (bToken) Request->Headers.Add(TEXT("X-Kismet-Token"), { KismetAIServerAuth::GetToken() });
		const FTCHARToUTF8 Utf8(*Body);
		Request->Body.Append(reinterpret_cast<const uint8*>(Utf8.Get()), Utf8.Length());
		FKismetAILifecycleTestAccess::Router()->Query(Request, [Answer](TUniquePtr<FHttpServerResponse>&& Response)
		{
			++Answer->Calls;
			Answer->Status = static_cast<int32>(Response->Code);
			const FUTF8ToTCHAR Text(reinterpret_cast<const ANSICHAR*>(Response->Body.GetData()), Response->Body.Num());
			FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(FString(Text.Length(), Text.Get())), Answer->Json);
		});
		return Answer;
	}

	TSharedRef<FAnswer> Health() { return Send(TEXT("/api/v1/editor/health"), EHttpServerRequestVerbs::VERB_GET); }
	TSharedRef<FAnswer> Quit(const FString& Body) { return Send(TEXT("/api/v1/editor/quit"), EHttpServerRequestVerbs::VERB_POST, Body); }
	TSharedRef<FAnswer> Compile() { return Send(TEXT("/api/v1/editor/live_coding"), EHttpServerRequestVerbs::VERB_POST); }

	class FScriptedLiveCoding final : public IKismetAILiveCoding
	{
	public:
		bool bAvailable = true;
		bool bCompiling = false;
		FString StartError;
		TArray<FString> Log;
		TArray<FString> Errors;
		int32 Starts = 0;
		int32 Ends = 0;

		virtual bool IsAvailable() const override { return bAvailable; }
		virtual bool IsSessionActive() const override { return bAvailable; }
		virtual bool IsCompiling() const override { return bCompiling; }
		virtual bool StartCompile(FString& OutError) override
		{
			OutError = StartError;
			if (!StartError.IsEmpty()) return false;
			++Starts;
			bCompiling = true;
			return true;
		}
		virtual TArray<FString> GetLog() const override { return Log; }
		virtual void EndCompile() override { ++Ends; }
		virtual TArray<FString> GetCompilerErrors() const override { return Errors; }
	};

	struct FScopedSeams
	{
		FKismetAILifecycle& Lifecycle = FKismetAILifecycleTestAccess::Lifecycle();
		TSharedRef<FScriptedLiveCoding> Live = MakeShared<FScriptedLiveCoding>();
		TSharedRef<int32> Quits = MakeShared<int32>(0);

		// Only packages under Mount count as dirty.
		explicit FScopedSeams(const FString& Mount = TEXT("/Game/__KismetNoSuchMount/"))
		{
			Lifecycle.LiveCodingForTests = Live;
			Lifecycle.QuitForTests = [Count = Quits]() { ++*Count; };
			Lifecycle.IsLoadingAssetsForTests = []() { return false; };
			Lifecycle.IgnorePackageForTests = [Mount](UPackage* Package) { return !Package->GetName().StartsWith(Mount); };
		}
		~FScopedSeams()
		{
			Lifecycle.LiveCodingForTests.Reset();
			Lifecycle.QuitForTests = nullptr;
			Lifecycle.IsLoadingAssetsForTests = nullptr;
			Lifecycle.IgnorePackageForTests = nullptr;
		}
	};

	// Runs the core ticker until Done, for the routes that answer later.
	bool PumpUntil(TFunctionRef<bool()> Done, double Seconds = 10.0)
	{
		const double Deadline = FPlatformTime::Seconds() + Seconds;
		while (!Done() && FPlatformTime::Seconds() < Deadline)
		{
			FPlatformProcess::SleepNoStats(0.02f);
			FTSTicker::GetCoreTicker().Tick(0.02f);
		}
		return Done();
	}

	UPackage* MakeDirtyBlueprint(const FString& PackageName)
	{
		UPackage* Package = CreatePackage(*PackageName);
		FKismetEditorUtilities::CreateBlueprint(AActor::StaticClass(), Package, *FPackageName::GetShortName(PackageName),
			BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
		Package->MarkPackageDirty();
		return Package;
	}

	struct FScopedSavingFlag
	{
#if UE_VERSION_OLDER_THAN(5, 8, 0)
		FScopedSavingFlag() : bPrevious(GIsSavingPackage) { GIsSavingPackage = true; }
		~FScopedSavingFlag() { GIsSavingPackage = bPrevious; }
#else
		FScopedSavingFlag() : bPrevious(UE::IsSavingPackage()) { UE::SetIsSavingPackage(true); }
		~FScopedSavingFlag() { UE::SetIsSavingPackage(bPrevious); }
#endif
		bool bPrevious;
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLifecycle_RoutesRefuseWithoutToken, "KismetAI.Lifecycle.RoutesRefuseWithoutToken", LifecycleFlags)
bool FLifecycle_RoutesRefuseWithoutToken::RunTest(const FString& Parameters)
{
	FScopedSeams Seams;
	for (const TCHAR* Path : { TEXT("/api/v1/editor/health"), TEXT("/api/v1/editor/quit"), TEXT("/api/v1/editor/live_coding") })
	{
		const bool bGet = FString(Path).EndsWith(TEXT("health"));
		const auto Answer = Send(Path, bGet ? EHttpServerRequestVerbs::VERB_GET : EHttpServerRequestVerbs::VERB_POST,
			bGet ? FString() : FString(TEXT("{\"unsaved\":\"discard\"}")), /*bToken=*/false);
		TestEqual(FString::Printf(TEXT("%s answers once"), Path), Answer->Calls, 1);
		TestEqual(FString::Printf(TEXT("%s is denied"), Path), Answer->Status, static_cast<int32>(EHttpServerResponseCodes::Denied));
	}
	TestFalse(TEXT("no quit was scheduled"), Seams.Lifecycle.IsQuitPending());
	TestEqual(TEXT("no compile was started"), Seams.Live->Starts, 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLifecycle_HealthReady, "KismetAI.Lifecycle.HealthReady", LifecycleFlags)
bool FLifecycle_HealthReady::RunTest(const FString& Parameters)
{
	FScopedSeams Seams;
	const auto Answer = Health();
	TestEqual(TEXT("ready is 200"), Answer->Status, 200);
	TestTrue(TEXT("ready field"), Answer->Data()->GetBoolField(TEXT("ready")));
	TestEqual(TEXT("pid"), static_cast<uint32>(Answer->Data()->GetNumberField(TEXT("pid"))), FPlatformProcess::GetCurrentProcessId());
	TestFalse(TEXT("names the plugin version"), Answer->Data()->GetStringField(TEXT("version")).IsEmpty());
	TestTrue(TEXT("names the project"), FPaths::FileExists(Answer->Data()->GetStringField(TEXT("project"))));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLifecycle_HealthNotReady, "KismetAI.Lifecycle.HealthNotReady", LifecycleFlags)
bool FLifecycle_HealthNotReady::RunTest(const FString& Parameters)
{
	FScopedSeams Seams;
	Seams.Lifecycle.IsLoadingAssetsForTests = []() { return true; };
	auto Answer = Health();
	TestEqual(TEXT("asset scan running is 503"), Answer->Status, 503);
	TestEqual(TEXT("retryable code"), Answer->ErrorCode(), FString(TEXT("EDITOR_NOT_READY")));
	TestTrue(TEXT("says what it waits for"), Answer->Strings(TEXT("waiting_for")).Contains(TEXT("asset_registry")));

	Seams.Lifecycle.IsLoadingAssetsForTests = []() { return false; };
	{
		// The shared WithAuth gate would answer EDITOR_BUSY here; health reports it itself.
		FScopedSavingFlag Saving;
		Answer = Health();
	}
	TestEqual(TEXT("saving is 503"), Answer->Status, 503);
	TestTrue(TEXT("busy editor named"), Answer->Strings(TEXT("waiting_for")).Contains(TEXT("editor_busy")));
	TestFalse(TEXT("no package walk while saving"), Answer->Data()->HasField(TEXT("dirty_packages")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLifecycle_QuitUnsavedGate, "KismetAI.Lifecycle.QuitUnsavedGate", LifecycleFlags)
bool FLifecycle_QuitUnsavedGate::RunTest(const FString& Parameters)
{
	const FString Id = FGuid::NewGuid().ToString(EGuidFormats::Digits);
	const FString Mount = TEXT("/Game/__KismetLifecycle_") + Id + TEXT("/");
	const FString Directory = FPaths::Combine(FPlatformProcess::UserTempDir(), TEXT("KismetLifecycle_") + Id) + TEXT("/");
	IFileManager::Get().MakeDirectory(*Directory, true);
	FPackageName::RegisterMountPoint(Mount, Directory);
	UPackage* Package = MakeDirtyBlueprint(Mount + TEXT("BP_Unsaved"));
	ON_SCOPE_EXIT
	{
		Package->SetDirtyFlag(false);
		KismetAIDisposableContent::ForgetUndoHistory();
		FPackageName::UnRegisterMountPoint(Mount, Directory);
		IFileManager::Get().DeleteDirectory(*Directory, false, true);
	};
	FScopedSeams Seams(Mount);
	const FString Name = Package->GetName();
	TestTrue(TEXT("health lists the dirty package"), Health()->Strings(TEXT("dirty_packages")).Contains(Name));

	for (const TCHAR* Body : { TEXT(""), TEXT("{}"), TEXT("{\"unsaved\":\"refuse\"}") })
	{
		const auto Refused = Quit(Body);
		TestEqual(TEXT("unsaved work refuses the quit"), Refused->Status, 409);
		TestEqual(TEXT("code"), Refused->ErrorCode(), FString(TEXT("UNSAVED_PACKAGES")));
		TestTrue(TEXT("names the package"), Refused->Strings(TEXT("packages")).Contains(Name));
	}
	TestEqual(TEXT("unknown policy is a bad request"), Quit(TEXT("{\"unsaved\":\"maybe\"}"))->Status, 400);
	TestEqual(TEXT("non-string policy is a bad request"), Quit(TEXT("{\"unsaved\":true}"))->Status, 400);
	TestEqual(TEXT("broken JSON is a bad request"), Quit(TEXT("{"))->Status, 400);
	TestTrue(TEXT("still dirty"), Package->IsDirty());
	TestFalse(TEXT("no refusal scheduled a quit"), Seams.Lifecycle.IsQuitPending());

	const auto Saved = Quit(TEXT("{\"unsaved\":\"save\"}"));
	TestEqual(TEXT("save and quit accepted"), Saved->Status, 200);
	TestTrue(TEXT("reports what it saved"), Saved->Strings(TEXT("saved")).Contains(Name));
	TestFalse(TEXT("package is clean"), Package->IsDirty());
	TestTrue(TEXT("file is on disk"), FPaths::FileExists(Directory + TEXT("BP_Unsaved.uasset")));
	TestEqual(TEXT("the reply leaves before the quit"), *Seams.Quits, 0);
	TestTrue(TEXT("health says quitting"), Health()->Strings(TEXT("waiting_for")).Contains(TEXT("quitting")));
	TestEqual(TEXT("a repeated quit is accepted"), Quit(TEXT("{}"))->Status, 200);
	TestTrue(TEXT("quit ran"), PumpUntil([&]() { return *Seams.Quits > 0; }));
	TestEqual(TEXT("quit ran once"), *Seams.Quits, 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLifecycle_QuitDiscardAndUnsaveable, "KismetAI.Lifecycle.QuitDiscardAndUnsaveable", LifecycleFlags)
bool FLifecycle_QuitDiscardAndUnsaveable::RunTest(const FString& Parameters)
{
	// What File > New Level makes: a world in a /Temp/ package. Only worlds count
	// as unsaved there; the engine ignores other dirty /Temp/ packages.
	const FString Name = TEXT("/Temp/__KismetLifecycle_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
	UPackage* Package = CreatePackage(*Name);
	UWorld* World = UWorld::CreateWorld(EWorldType::Inactive, /*bInformEngineOfWorld=*/false,
		*FPackageName::GetShortName(Name), Package);
	if (!TestNotNull(TEXT("unsaved level created"), World)) return false;
	World->SetFlags(RF_Public | RF_Standalone);
	Package->MarkPackageDirty();
	ON_SCOPE_EXIT
	{
		Package->SetDirtyFlag(false);
		World->ClearFlags(RF_Public | RF_Standalone);
		World->DestroyWorld(/*bInformEngineOfWorld=*/false);
	};
	FScopedSeams Seams(Name);
	if (!TestTrue(TEXT("the unsaved level is listed"), Health()->Strings(TEXT("dirty_packages")).Contains(Name))) return false;

	const auto Refused = Quit(TEXT("{\"unsaved\":\"save\"}"));
	TestEqual(TEXT("a level without a name cannot be saved quietly"), Refused->Status, 409);
	TestEqual(TEXT("code"), Refused->ErrorCode(), FString(TEXT("UNSAVEABLE_PACKAGES")));
	TestTrue(TEXT("names the level"), Refused->Strings(TEXT("packages")).Contains(Name));
	TestFalse(TEXT("no quit"), Seams.Lifecycle.IsQuitPending());
	TestEqual(TEXT("discard quits"), Quit(TEXT("{\"unsaved\":\"discard\"}"))->Status, 200);
	TestTrue(TEXT("discard does not save"), Package->IsDirty());
	TestTrue(TEXT("quit ran"), PumpUntil([&]() { return *Seams.Quits == 1; }));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLifecycle_LiveCodingResults, "KismetAI.Lifecycle.LiveCodingResults", LifecycleFlags)
bool FLifecycle_LiveCodingResults::RunTest(const FString& Parameters)
{
	FScopedSeams Seams;
	const auto Run = [&](const TCHAR* ResultLine)
	{
		Seams.Live->Log = { TEXT("Starting LiveCoding") };
		const auto Answer = Compile();
		TestEqual(TEXT("no answer while compiling"), Answer->Calls, 0);
		TestEqual(TEXT("a second compile is refused"), Compile()->ErrorCode(), FString(TEXT("LIVE_CODING_ACTIVE")));
		TestEqual(TEXT("a quit during a compile is refused"), Quit(TEXT("{}"))->ErrorCode(), FString(TEXT("LIVE_CODING_ACTIVE")));
		TestTrue(TEXT("health reports the compile"), Health()->Data()->GetObjectField(TEXT("live_coding"))->GetBoolField(TEXT("compiling")));
		Seams.Live->bCompiling = false;
		Seams.Live->Log.Add(ResultLine);
		TestTrue(TEXT("answered"), PumpUntil([&]() { return Answer->Calls > 0; }));
		TestEqual(TEXT("answered once"), Answer->Calls, 1);
		return Answer;
	};

	const auto Patched = Run(TEXT("Live coding succeeded"));
	TestEqual(TEXT("patched is 200"), Patched->Status, 200);
	TestEqual(TEXT("patched"), Patched->Data()->GetStringField(TEXT("result")), FString(TEXT("patched")));
	TestEqual(TEXT("no changes"), Run(TEXT("Live coding succeeded, no code changes detected"))->Data()->GetStringField(TEXT("result")), FString(TEXT("no_changes")));
	TestEqual(TEXT("cancelled"), Run(TEXT("Live coding canceled"))->ErrorCode(), FString(TEXT("LIVE_CODING_CANCELLED")));

	const FString Error = TEXT("C:\\P\\A.cpp(12,3): error C2065: 'x': undeclared identifier");
	Seams.Live->Errors = { Error };
	const auto Failed = Run(TEXT("Live coding failed, please see Live console for more information"));
	TestEqual(TEXT("failure status"), Failed->Status, 422);
	TestTrue(TEXT("failure carries the compiler error"), Failed->Strings(TEXT("compiler_errors")).Contains(Error));
	TestEqual(TEXT("log capture ended for each compile"), Seams.Live->Ends, Seams.Live->Starts);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLifecycle_LiveCodingRefusals, "KismetAI.Lifecycle.LiveCodingRefusals", LifecycleFlags)
bool FLifecycle_LiveCodingRefusals::RunTest(const FString& Parameters)
{
	FScopedSeams Seams;
	Seams.Live->StartError = TEXT("hot-reloaded modules are active");
	const auto NotStarted = Compile();
	TestEqual(TEXT("not started"), NotStarted->Status, 409);
	TestEqual(TEXT("not started code"), NotStarted->ErrorCode(), FString(TEXT("LIVE_CODING_NOT_STARTED")));
	Seams.Live->bAvailable = false;
	TestEqual(TEXT("unavailable"), Compile()->Status, 501);
	TestEqual(TEXT("nothing started"), Seams.Live->Starts, 0);

	Seams.Live->bAvailable = true;
	Seams.Live->StartError.Reset();
	const auto Unknown = Compile();
	Seams.Live->bCompiling = false;
	TestTrue(TEXT("a silent engine still gets an answer"), PumpUntil([&]() { return Unknown->Calls > 0; }));
	TestEqual(TEXT("and it is not success"), Unknown->ErrorCode(), FString(TEXT("LIVE_CODING_RESULT_UNKNOWN")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLifecycle_CompilerErrorExtraction, "KismetAI.Lifecycle.CompilerErrorExtraction", LifecycleFlags)
bool FLifecycle_CompilerErrorExtraction::RunTest(const FString& Parameters)
{
	const FString Errors = TEXT("C:\\P\\A.cpp(12,3): error C2065: 'x': undeclared identifier\r\n")
		TEXT("C:\\P\\A.cpp(12,3): warning C4996: old\r\n")
		TEXT("A.cpp.obj : error LNK2019: unresolved external symbol\r\n");
	const TArray<FString> Found = KismetAILifecycle::ExtractCompilerErrors(TEXT("Command line: UnrealBuildTool.dll X -LiveCoding\r\n") + Errors);
	TestEqual(TEXT("compiler and linker errors, no warnings"), Found.Num(), 2);
	TestEqual(TEXT("another build's log is not ours"), KismetAILifecycle::ExtractCompilerErrors(Errors).Num(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLifecycle_Lockfile, "KismetAI.Lifecycle.Lockfile", LifecycleFlags)
bool FLifecycle_Lockfile::RunTest(const FString& Parameters)
{
	const FString Dir = FPaths::Combine(FPlatformProcess::UserTempDir(), TEXT("KismetLock-") + FGuid::NewGuid().ToString(EGuidFormats::Digits));
	const FString Path = Dir / TEXT("editor.lock.json");
	ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*Dir, false, true); };

	TestFalse(TEXT("an automation editor does not advertise itself"), KismetAILifecycle::ShouldWriteLock());
	TestTrue(TEXT("written"), KismetAILifecycle::WriteLock(Path, 8399));
	FString Text;
	TSharedPtr<FJsonObject> Json;
	FFileHelper::LoadFileToString(Text, *Path);
	if (!TestTrue(TEXT("is JSON"), FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Json) && Json.IsValid())) return false;
	TestEqual(TEXT("port"), static_cast<int32>(Json->GetNumberField(TEXT("port"))), 8399);
	TestEqual(TEXT("pid"), static_cast<uint32>(Json->GetNumberField(TEXT("pid"))), FPlatformProcess::GetCurrentProcessId());
	TestFalse(TEXT("the token is not in the project folder"), Text.Contains(KismetAIServerAuth::GetToken()));
	KismetAILifecycle::RemoveLock(Path);
	TestFalse(TEXT("removed by its owner"), FPaths::FileExists(Path));

	// Pid 4 is the Windows System process: alive, never an editor.
	FFileHelper::SaveStringToFile(TEXT("{\"pid\":4,\"port\":1}"), *Path);
	KismetAILifecycle::RemoveLock(Path);
	TestTrue(TEXT("another process's lock is left alone"), FPaths::FileExists(Path));
	TestTrue(TEXT("a lock whose pid is not an editor is stale"), KismetAILifecycle::WriteLock(Path, 8398));
	FFileHelper::SaveStringToFile(TEXT("not json"), *Path);
	TestTrue(TEXT("a corrupt lock is replaced"), KismetAILifecycle::WriteLock(Path, 8397));
	return true;
}
