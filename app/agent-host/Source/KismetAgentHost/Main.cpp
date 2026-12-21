// Runs the Kismet agent loop as a child process of the app. The protocol is in app/docs/protocol.md.

#include "RequiredProgramMainCPPInclude.h"

#include "AppLink.h"
#include "Async/Async.h"
#include "Async/TaskGraphInterfaces.h"
#include "Containers/Queue.h"
#include "Containers/Ticker.h"
#include "GenericPlatform/GenericPlatformCrashContext.h"
#include "HAL/FileManager.h"
#include "KismetAIAgent.h"
#include "KismetAIEmbeddedConfig.h"
#include "KismetAIModelCatalog.h"
#include "KismetAIProviderProfile.h"
#include "KismetAISessionStorage.h"
#include "KismetAIToolRegistry.h"
#include "KismetAIVersion.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include <atomic>
#include <fcntl.h>
#include <iostream>
#include <string>
#include <thread>

#if PLATFORM_WINDOWS
#include <io.h>
#include "Windows/WindowsHWrapper.h"
#else
#include <unistd.h>
#endif

IMPLEMENT_APPLICATION(KismetAgentHost, "KismetAgentHost");

namespace
{
	constexpr int32 ProtocolVersion = 1;

	TSharedPtr<FJsonObject> ParseObject(const FString& Json)
	{
		TSharedPtr<FJsonObject> Object;
		FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Object);
		return Object;
	}

	FString Text(const FJsonObject& Message, const TCHAR* Field)
	{
		FString Value;
		Message.TryGetStringField(Field, Value);
		return Value;
	}

	void Reject(const FString& Run, const TCHAR* Code, const FString& Why)
	{
		const TSharedRef<FJsonObject> Fields = MakeShared<FJsonObject>();
		if (!Run.IsEmpty()) Fields->SetStringField(TEXT("run"), Run);
		Fields->SetStringField(TEXT("code"), Code);
		Fields->SetStringField(TEXT("message"), Why);
		SendEvent(TEXT("rejected"), Fields);
	}

	class FHost
	{
	public:
		void Hello()
		{
			const int32 Models = FKismetAIModelCatalog::Get().GetEntries().Num();
			const int32 Providers = FKismetAIProviderRegistry::Get().GetProfiles().Num();
			FString CoreTools;
			const bool bTools = KismetAIEmbeddedConfig::LoadConfigFile(TEXT("tools_core.json"), FString(), CoreTools);
			const TSharedRef<FJsonObject> Fields = MakeShared<FJsonObject>();
			Fields->SetNumberField(TEXT("protocol"), ProtocolVersion);
			Fields->SetBoolField(TEXT("config_ok"), FKismetAIModelCatalog::Get().IsLoaded() && FKismetAIProviderRegistry::Get().IsLoaded() && bTools);
			Fields->SetNumberField(TEXT("models"), Models);
			Fields->SetNumberField(TEXT("providers"), Providers);
			Fields->SetNumberField(TEXT("tools"), FKismetAIToolRegistry::GetAllNames().Num());
			SendEvent(TEXT("hello"), Fields);
		}

		// False when the process should end.
		bool Handle(const FString& Line)
		{
			const TSharedPtr<FJsonObject> Message = ParseObject(Line);
			if (!Message.IsValid())
			{
				Reject(FString(), TEXT("bad_message"), TEXT("Not a JSON object"));
				return true;
			}
			const FString Type = Text(*Message, TEXT("type"));
			if (Type == TEXT("init")) Init(*Message);
			else if (Type == TEXT("start")) Start(*Message, Text(*Message, TEXT("session")));
			else if (Type == TEXT("message")) Start(*Message, Session);
			else if (Type == TEXT("cancel")) Cancel(Text(*Message, TEXT("run")));
			else if (Type == TEXT("tool_result"))
			{
				bool bNotStarted = false;
				Message->TryGetBoolField(TEXT("not_started"), bNotStarted);
				Calls.Answer(Text(*Message, TEXT("call")), Text(*Message, TEXT("result")), Text(*Message, TEXT("error_code")), bNotStarted);
			}
			else if (Type == TEXT("shutdown")) return false;
			else Reject(FString(), TEXT("unknown_type"), FString::Printf(TEXT("Unknown message type '%s'"), *Type));
			return true;
		}

		void Tick()
		{
			if (bRunning && Worker.IsReady())
			{
				Worker.Get();
				Agent.Reset();
				bRunning = false;
				SendEvent(TEXT("finished"), Finished.ToSharedRef());
				Finished.Reset();
			}
		}

		// Stops a run and waits for it, so curl and its key file do not outlive this process.
		void Stop()
		{
			if (!bRunning) return;
			Agent->Abort();
			const double Deadline = FPlatformTime::Seconds() + 5.0;
			while (!Worker.WaitFor(FTimespan::FromMilliseconds(10)) && FPlatformTime::Seconds() < Deadline)
			{
				Pump();
			}
			Tick();
		}

		static void Pump()
		{
			FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
			FTSTicker::GetCoreTicker().Tick(0.01f);
		}

	private:
		void Init(const FJsonObject& Message)
		{
			if (bReady) return Reject(FString(), TEXT("already_initialized"), TEXT("init was already sent"));
			const FString Project = Text(Message, TEXT("project"));
			const FString Sessions = Text(Message, TEXT("sessions_dir"));
			if (Project.IsEmpty() || Sessions.IsEmpty())
			{
				return Reject(FString(), TEXT("bad_init"), TEXT("init needs 'project' and 'sessions_dir'"));
			}
			const TArray<TSharedPtr<FJsonValue>>* List = nullptr;
			if (Message.TryGetArrayField(TEXT("tools"), List))
			{
				for (const TSharedPtr<FJsonValue>& Value : *List)
				{
					const TSharedPtr<FJsonObject>* Tool = nullptr;
					FString Name;
					if (!Value->TryGetObject(Tool) || !(*Tool)->TryGetStringField(TEXT("name"), Name) || FKismetAIToolRegistry::Find(Name))
					{
						return Reject(FString(), TEXT("bad_init"), FString::Printf(TEXT("Tool '%s' has no name, or the name is taken"), *Name));
					}
					FKismetAIHostTool HostTool;
					(*Tool)->TryGetBoolField(TEXT("mutates"), HostTool.bMutates);
					HostTool.Schema = MakeShared<FJsonObject>();
					HostTool.Schema->Values = (*Tool)->Values;
					HostTool.Schema->RemoveField(TEXT("mutates"));
					Tools.Add(MoveTemp(HostTool));
				}
			}
			Instructions = Text(Message, TEXT("instructions"));
			// Now, not at startup: the engine would read the project's ini files into this process.
			// The agent needs the folder for AGENTS.md and the like.
			FPlatformMisc::SetOverrideProjectDir(FPaths::GetPath(Project) + TEXT("/"));
			FPaths::SetProjectFilePath(Project);
			// The name says ForTests, but it is the runtime's only way to set the folder.
			FKismetAISessionStorage::SetSessionsDirectoryOverrideForTests(Sessions);
			KismetAIVersion::SetForHost(Text(Message, TEXT("plugin_version")));
			bReady = true;
			const TSharedRef<FJsonObject> Fields = MakeShared<FJsonObject>();
			Fields->SetStringField(TEXT("plugin_version"), KismetAIVersion::Current());
			SendEvent(TEXT("ready"), Fields);
		}

		static void ReadConfig(const FJsonObject& Json, FKismetAIAgentConfig& Config)
		{
			Config.ProviderId = Text(Json, TEXT("provider"));
			const FString Model = Text(Json, TEXT("model"));
			if (!Model.IsEmpty()) Config.Model = Model;
			const FString Provider = KismetAIProviders::ResolveProviderId(Config);
			const FKismetAIProviderProfile* Profile = FKismetAIProviderRegistry::Get().Find(Provider);
			const FString Slot = Profile ? Profile->KeySlot : Provider;
			const FString Key = Text(Json, TEXT("api_key"));
			if (Slot == TEXT("anthropic")) Config.ApiKey = Key;
			else if (Slot == TEXT("openai")) Config.OpenAIApiKey = Key;
			else if (Slot == TEXT("minimax")) Config.MinimaxApiKey = Key;
			else if (!Slot.IsEmpty()) Config.ProviderKeys.Add(Slot, Key);
			const FString BaseUrl = Text(Json, TEXT("base_url"));
			if (!BaseUrl.IsEmpty())
			{
				if (Provider == TEXT("anthropic")) Config.ApiBaseUrl = BaseUrl;
				Config.ProviderBaseUrls.Add(Provider, BaseUrl);
			}
			Json.TryGetNumberField(TEXT("max_steps"), Config.MaxSteps);
			Json.TryGetNumberField(TEXT("max_retries"), Config.MaxRetries);
			const TOptional<EEffortLevel> Effort = FKismetAIAgent::StringToEffortLevel(Text(Json, TEXT("effort")));
			if (Effort.IsSet()) Config.EffortLevel = Effort.GetValue();
		}

		void Start(const FJsonObject& Message, const FString& InSession)
		{
			const FString Run = Text(Message, TEXT("run"));
			const FString Prompt = Text(Message, TEXT("message"));
			if (!bReady) return Reject(Run, TEXT("not_initialized"), TEXT("Send init first"));
			if (bRunning) return Reject(Run, TEXT("busy"), TEXT("A run is active"));
			if (Run.IsEmpty() || Prompt.IsEmpty()) return Reject(Run, TEXT("bad_message"), TEXT("A run needs 'run' and 'message'"));
			if (Text(Message, TEXT("type")) == TEXT("message") && InSession.IsEmpty())
			{
				return Reject(Run, TEXT("no_session"), TEXT("This process has no session to continue"));
			}
			// The id becomes a file name.
			for (const TCHAR C : InSession)
			{
				if (!FChar::IsAlnum(C) && C != TEXT('-')) return Reject(Run, TEXT("bad_session"), TEXT("Not a session id"));
			}
			if (!InSession.IsEmpty())
			{
				const FSessionSnapshot Loaded = FKismetAISessionStorage::LoadSession(InSession);
				if (Loaded.Integrity == EJournalIntegrity::Missing || !Loaded.CanResume())
				{
					return Reject(Run, TEXT("bad_session"), TEXT("This session does not exist or cannot be resumed"));
				}
			}
			const TSharedPtr<FJsonObject>* Json = nullptr;
			if (Message.TryGetObjectField(TEXT("config"), Json))
			{
				Config = FKismetAIAgentConfig();
				ReadConfig(**Json, Config);
			}
			bool bReadOnly = false;
			Message.TryGetBoolField(TEXT("read_only"), bReadOnly);

			RunId = Run;
			Calls.SetRun(Run);
			Finished = MakeShared<FJsonObject>();
			Agent = MakeUnique<FKismetAIAgent>(MakeUnique<FAppToolInvoker>(Calls, Tools, Instructions), Config);
			Agent->SetReadOnly(bReadOnly);
			bRunning = true;
			FOnAgentStep Step;
			Step.BindRaw(this, &FHost::OnStep);
			Worker = Async(EAsyncExecution::Thread, [this, Prompt, Step, InSession]()
			{
				const FString Answer = Agent->RunTask(Prompt, Step, FString(), InSession);
				Session = Agent->GetSessionId();
				Finished->SetStringField(TEXT("run"), RunId);
				Finished->SetStringField(TEXT("session"), Session);
				Finished->SetStringField(TEXT("text"), Answer);
				if (!Finished->HasField(TEXT("outcome"))) Finished->SetStringField(TEXT("outcome"), TEXT("failed"));
			});
		}

		// On the run's worker thread.
		void OnStep(const FString& Type, const FString& Json)
		{
			const TSharedPtr<FJsonObject> Data = ParseObject(Json);
			const TSharedRef<FJsonObject> Fields = MakeShared<FJsonObject>();
			Fields->SetStringField(TEXT("run"), RunId);
			if (Type == TEXT("session_start") && Data.IsValid())
			{
				Fields->SetStringField(TEXT("session"), Text(*Data, TEXT("session_id")));
				return SendEvent(TEXT("started"), Fields);
			}
			if ((Type == TEXT("done") || Type == TEXT("error")) && Data.IsValid())
			{
				Finished->SetStringField(TEXT("outcome"), Text(*Data, TEXT("outcome")));
				if (Type == TEXT("error"))
				{
					const TSharedRef<FJsonObject> Error = MakeShared<FJsonObject>();
					Error->SetStringField(TEXT("code"), Text(*Data, TEXT("error_code")));
					Error->SetStringField(TEXT("message"), Text(*Data, TEXT("message")));
					Finished->SetObjectField(TEXT("error"), Error);
				}
			}
			Fields->SetStringField(TEXT("type"), Type);
			Fields->SetObjectField(TEXT("data"), Data.IsValid() ? Data : MakeShared<FJsonObject>());
			SendEvent(TEXT("agent"), Fields);
		}

		void Cancel(const FString& Run)
		{
			if (!bRunning || Run != RunId) return Reject(Run, TEXT("no_such_run"), TEXT("This run is not active"));
			Agent->Abort();
		}

		FAppCalls Calls;
		TArray<FKismetAIHostTool> Tools;
		FString Instructions;
		FKismetAIAgentConfig Config;
		TUniquePtr<FKismetAIAgent> Agent;
		TFuture<void> Worker;
		TSharedPtr<FJsonObject> Finished;
		FString RunId;
		FString Session;
		bool bReady = false;
		bool bRunning = false;
	};

	/** Every engine process writes itself a crash reporter config folder, named after a new id, and only an
	 *  editor removes old ones. This program has no crash reporter, and writes no log files. */
	void RemoveEngineFolders()
	{
		IFileManager& Files = IFileManager::Get();
		FString Folder = FPaths::GetPath(FGenericCrashContext::GetCrashConfigFilePath());
		Files.DeleteDirectory(*Folder, false, /*Tree=*/true);
		Files.DeleteDirectory(*FPaths::ProjectLogDir(), false, /*Tree=*/false);
		// Then CrashReportClient, Config, Saved and the program's own folder, as long as they are empty.
		for (int32 Level = 0; Level < 4; ++Level)
		{
			Folder = FPaths::GetPath(Folder);
			if (!Files.DeleteDirectory(*Folder, false, /*Tree=*/false)) { break; }
		}
	}
}

INT32_MAIN_INT32_ARGC_TCHAR_ARGV()
{
#if PLATFORM_WINDOWS
	_setmode(_fileno(stdin), _O_BINARY);
#endif
	TakeStdout();
	GEngineLoop.PreInit(ArgC, ArgV);
	RemoveEngineFolders();

	TQueue<FString, EQueueMode::Spsc> Lines;
	std::atomic<bool> bClosed{ false };
	// Blocks in a read until the app closes the pipe, so the process does not wait for it at the end.
	std::thread([&Lines, &bClosed]()
	{
		std::string Line;
		while (std::getline(std::cin, Line))
		{
			if (Line.empty() || Line == "\r") continue;
			const FUTF8ToTCHAR Wide(Line.data(), static_cast<int32>(Line.size()));
			Lines.Enqueue(FString(Wide.Length(), Wide.Get()));
		}
		bClosed = true;
	}).detach();

	FHost Host;
	Host.Hello();
	bool bOpen = true;
	while (bOpen)
	{
		// Before the queue, so that lines sent just before the pipe closed are still handled.
		const bool bLast = bClosed;
		FString Line;
		while (bOpen && Lines.Dequeue(Line)) bOpen = Host.Handle(Line);
		Host.Tick();
		FHost::Pump();
		if (bLast) bOpen = false;
		if (bOpen) FPlatformProcess::Sleep(0.005f);
	}
	Host.Stop();
	RequestEngineExit(TEXT("The app closed the connection"));
	FEngineLoop::AppPreExit();
	RemoveEngineFolders();
	FEngineLoop::AppExit();
	// Not a return: the reader thread may still be blocked in the C runtime, and its teardown would wait.
#if PLATFORM_WINDOWS
	TerminateProcess(GetCurrentProcess(), 0);
#else
	_exit(0);
#endif
	return 0;
}
