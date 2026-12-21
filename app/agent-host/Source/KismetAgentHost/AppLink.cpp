#include "AppLink.h"

#include "HAL/Event.h"
#include "KismetAIToolRegistry.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include <cstdio>
#if PLATFORM_WINDOWS
#include <io.h>
#include "Windows/WindowsHWrapper.h"

static HANDLE GProtocolOut = INVALID_HANDLE_VALUE;

void TakeStdout()
{
	DuplicateHandle(GetCurrentProcess(), GetStdHandle(STD_OUTPUT_HANDLE), GetCurrentProcess(), &GProtocolOut, 0, 0, DUPLICATE_SAME_ACCESS);
	_dup2(_fileno(stderr), _fileno(stdout));
	SetStdHandle(STD_OUTPUT_HANDLE, GetStdHandle(STD_ERROR_HANDLE));
}
#else
#include <cerrno>
#include <csignal>
#include <unistd.h>

static int GProtocolOut = -1;

void TakeStdout()
{
	GProtocolOut = dup(STDOUT_FILENO);
	dup2(STDERR_FILENO, STDOUT_FILENO);
	// A write to an app that is gone must fail, not end this process before it has cleaned up.
	signal(SIGPIPE, SIG_IGN);
}
#endif

FString ToLine(const TSharedRef<FJsonObject>& Object)
{
	FString Line;
	FJsonSerializer::Serialize(Object, TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Line));
	return Line;
}

void SendEvent(const TCHAR* Event, const TSharedRef<FJsonObject>& Fields)
{
	static FCriticalSection Mutex;
	Fields->SetStringField(TEXT("event"), Event);
	const FTCHARToUTF8 Line(*(ToLine(Fields) + TEXT("\n")));
	FScopeLock Lock(&Mutex);
	for (int32 At = 0; At < Line.Length();)
	{
		// Fails when the app is gone. Its end of stdin is closed then too, and that ends this process.
#if PLATFORM_WINDOWS
		DWORD Written = 0;
		if (!WriteFile(GProtocolOut, Line.Get() + At, Line.Length() - At, &Written, nullptr)) return;
#else
		const ssize_t Written = write(GProtocolOut, Line.Get() + At, Line.Length() - At);
		if (Written < 0)
		{
			if (errno == EINTR) continue;
			return;
		}
#endif
		At += Written;
	}
}

void FAppCalls::SetRun(const FString& InRun)
{
	FScopeLock Lock(&Mutex);
	Run = InRun;
}

FKismetAIInvokeResult FAppCalls::Call(const TCHAR* Origin, const FString& Name, const TSharedPtr<FJsonObject>& Arguments,
	const FKismetAICancellationToken& Token)
{
	const TSharedPtr<FPending, ESPMode::ThreadSafe> Waiting = MakeShared<FPending, ESPMode::ThreadSafe>();
	const TSharedRef<FJsonObject> Request = MakeShared<FJsonObject>();
	FString Id;
	{
		FScopeLock Lock(&Mutex);
		Id = FString::Printf(TEXT("c%d"), ++NextId);
		Pending.Add(Id, Waiting);
		Request->SetStringField(TEXT("run"), Run);
	}
	Request->SetStringField(TEXT("call"), Id);
	Request->SetStringField(TEXT("origin"), Origin);
	Request->SetStringField(TEXT("name"), Name);
	Request->SetObjectField(TEXT("arguments"), Arguments.IsValid() ? Arguments : MakeShared<FJsonObject>());
	SendEvent(TEXT("tool_call"), Request);

	while (!Waiting->Done->Wait(20) && !Token.IsCancelled()) {}
	{
		FScopeLock Lock(&Mutex);
		Pending.Remove(Id);
		if (Waiting->bAnswered)
		{
			FKismetAIInvokeResult Result = ParseToolResult(Waiting->Result, Waiting->ErrorCode, Waiting->bNotStarted);
			Result.bCancelRequestedWhileRunning = Token.IsCancelled();
			return Result;
		}
	}
	const TSharedRef<FJsonObject> Cancel = MakeShared<FJsonObject>();
	Cancel->SetStringField(TEXT("call"), Id);
	SendEvent(TEXT("tool_cancel"), Cancel);
	// Not a "never started" result: the app may have finished the work already.
	FKismetAIInvokeResult Stopped = FKismetAIInvokeResult::FromTyped(FToolExecutionResult::Error(409, TEXT("STOPPED_WAITING"),
		FString::Printf(TEXT("The run was stopped while '%s' was running. It may have finished or partly finished; check before repeating it."), *Name)));
	Stopped.bCancelRequestedWhileRunning = true;
	return Stopped;
}

bool FAppCalls::Answer(const FString& CallId, const FString& Result, const FString& ErrorCode, bool bNotStarted)
{
	FScopeLock Lock(&Mutex);
	const TSharedPtr<FPending, ESPMode::ThreadSafe> Waiting = Pending.FindRef(CallId);
	if (!Waiting.IsValid() || Waiting->bAnswered) return false;
	Waiting->Result = Result;
	Waiting->ErrorCode = ErrorCode;
	Waiting->bNotStarted = bNotStarted;
	Waiting->bAnswered = true;
	Waiting->Done->Trigger();
	return true;
}

FKismetAIInvokeResult FAppToolInvoker::Invoke(const FKismetAIToolInvocation& Invocation)
{
	if (const TOptional<FToolExecutionResult> Refused = Invocation.RunAdmission())
	{
		return FKismetAIInvokeResult::FromTyped(Refused.GetValue());
	}
	return Calls.Call(TEXT("editor"), Invocation.ToolName, Invocation.Arguments, Invocation.CancelToken);
}

FKismetAIInvokeResult FAppToolInvoker::InvokeHostTool(const FString& ToolName, const TSharedPtr<FJsonObject>& Arguments,
	const FKismetAICancellationToken& CancelToken)
{
	return Calls.Call(TEXT("app"), ToolName, Arguments, CancelToken);
}

TSet<FString> FAppToolInvoker::GetDispatchableToolNames() const
{
	TSet<FString> Names;
	for (const FString& Name : FKismetAIToolRegistry::GetAllNames())
	{
		if (!FKismetAIToolRegistry::Find(Name)->bIsInProcess) Names.Add(Name);
	}
	return Names;
}

// A batch or a compile can fail inside a reply that was delivered. The plugin knows that as a typed flag,
// which MCP does not carry, so it is read back from the fields the plugin's handlers set with it.
static bool OperationsSucceeded(const TSharedPtr<FJsonObject>& Data)
{
	if (!Data.IsValid()) return true;
	for (const TCHAR* Field : { TEXT("success"), TEXT("compile_success") })
	{
		bool bValue = true;
		if (Data->TryGetBoolField(Field, bValue) && !bValue) return false;
	}
	for (const TCHAR* Field : { TEXT("errors"), TEXT("failures"), TEXT("operations_failed") })
	{
		double Count = 0;
		if (Data->TryGetNumberField(Field, Count) && Count > 0) return false;
	}
	return true;
}

FKismetAIInvokeResult ParseToolResult(const FString& Text, const FString& ErrorCode, bool bNotStarted)
{
	FString Json = Text.TrimStartAndEnd();
	const bool bWrapped = Json.RemoveFromStart(TEXT("<tool_use_error>"));
	Json.RemoveFromEnd(TEXT("</tool_use_error>"));
	TSharedPtr<FJsonObject> Envelope;
	FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Envelope);

	bool bSuccess = !bWrapped && ErrorCode.IsEmpty();
	FToolExecutionResult Typed;
	const TSharedPtr<FJsonObject>* Part = nullptr;
	if (Envelope.IsValid())
	{
		bool bStated = true;
		if (Envelope->TryGetBoolField(TEXT("success"), bStated) && !bStated) bSuccess = false;
		if (Envelope->TryGetObjectField(TEXT("data"), Part)) Typed.Data = *Part;
		if (Envelope->TryGetObjectField(TEXT("error"), Part))
		{
			(*Part)->TryGetStringField(TEXT("error_code"), Typed.ErrorCode);
			(*Part)->TryGetStringField(TEXT("message"), Typed.Message);
		}
	}
	if (!ErrorCode.IsEmpty()) Typed.ErrorCode = ErrorCode;
	if (!bSuccess && Typed.ErrorCode.IsEmpty()) Typed.ErrorCode = TEXT("TOOL_FAILED");
	Typed.bSuccess = bSuccess;
	Typed.StatusCode = bSuccess ? 200 : 500;
	Typed.bHandlerNotStarted = bNotStarted;
	Typed.bOperationsSucceeded = bSuccess && OperationsSucceeded(Typed.Data);

	FKismetAIInvokeResult Result;
	Result.Typed = Typed;
	Result.ModelString = bSuccess || bWrapped ? Text : FString::Printf(TEXT("<tool_use_error>%s</tool_use_error>"), *Text);
	return Result;
}
