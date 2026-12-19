// The app's side of the protocol (app/docs/protocol.md): lines out, and tool calls the app answers.
#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"
#include "KismetAIToolInvoker.h"

// Takes stdout for the protocol. Whatever else the process prints, the engine's log included, goes to
// stderr. Call it first.
void TakeStdout();
// Writes one event line. Any thread.
void SendEvent(const TCHAR* Event, const TSharedRef<FJsonObject>& Fields);
FString ToLine(const TSharedRef<FJsonObject>& Object);

// Tool calls that wait for the app.
class FAppCalls
{
public:
	// Sends the call and blocks until the app answers or Token is cancelled.
	FKismetAIInvokeResult Call(const TCHAR* Origin, const FString& Name, const TSharedPtr<FJsonObject>& Arguments,
		const FKismetAICancellationToken& Token);
	// A tool_result from the app. False when no call with this id waits.
	bool Answer(const FString& CallId, const FString& Result, const FString& ErrorCode, bool bNotStarted);
	void SetRun(const FString& InRun);

private:
	struct FPending
	{
		FEventRef Done{ EEventMode::ManualReset };
		FString Result;
		FString ErrorCode;
		bool bNotStarted = false;
		bool bAnswered = false;
	};
	FCriticalSection Mutex;
	TMap<FString, TSharedPtr<FPending, ESPMode::ThreadSafe>> Pending;
	FString Run;
	int32 NextId = 0;
};

// Every tool runs in the app: editor tools reach the plugin from there.
class FAppToolInvoker final : public IKismetAIToolInvoker
{
public:
	FAppToolInvoker(FAppCalls& InCalls, const TArray<FKismetAIHostTool>& InTools, const FString& InInstructions)
		: Calls(InCalls), Tools(InTools), Instructions(InInstructions) {}

	virtual FKismetAIInvokeResult Invoke(const FKismetAIToolInvocation& Invocation) override;
	virtual TSet<FString> GetDispatchableToolNames() const override;
	virtual FString ResolveHandlerName(const FString& ToolName, const FString& Mode) const override { return TEXT("app"); }
	virtual TArray<FKismetAIHostTool> GetHostTools() const override { return Tools; }
	virtual FString GetHostInstructions() const override { return Instructions; }
	virtual FKismetAIInvokeResult InvokeHostTool(const FString& ToolName, const TSharedPtr<FJsonObject>& Arguments,
		const FKismetAICancellationToken& CancelToken) override;

private:
	FAppCalls& Calls;
	TArray<FKismetAIHostTool> Tools;
	FString Instructions;
};

// The typed result behind the text the app returns.
FKismetAIInvokeResult ParseToolResult(const FString& Text, const FString& ErrorCode, bool bNotStarted);
