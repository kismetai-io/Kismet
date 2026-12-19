// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0
//
// Tools the hosting program adds (IKismetAIToolInvoker::GetHostTools).

#include "Fakes/ScriptedAgentSeams.h"
#include "KismetAILoopHealth.h"
#include "Misc/AutomationTest.h"

using namespace KismetAITestFakes;

namespace KismetAIHostToolTest
{
	constexpr auto HostToolFlags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

	FKismetAIHostTool MakeHostTool(const TCHAR* Name, bool bMutates)
	{
		FKismetAIHostTool Tool;
		Tool.Schema = MakeShared<FJsonObject>();
		Tool.Schema->SetStringField(TEXT("name"), Name);
		Tool.Schema->SetStringField(TEXT("description"), TEXT("A host tool"));
		Tool.Schema->SetObjectField(TEXT("input_schema"), MakeShared<FJsonObject>());
		Tool.bMutates = bMutates;
		return Tool;
	}

	class FHostInvoker final : public IKismetAIToolInvoker
	{
	public:
		TArray<FKismetAIHostTool> Tools;
		TArray<FString> HostCalls;
		TArray<TSharedPtr<FJsonObject>> EditorArguments;
		TArray<FToolExecutionResult> EditorResults;
		TFunction<FToolExecutionResult(const FKismetAICancellationToken&)> OnHostTool;

		virtual TArray<FKismetAIHostTool> GetHostTools() const override { return Tools; }
		virtual FString GetHostInstructions() const override { return TEXT("HOST INSTRUCTIONS"); }
		virtual FKismetAIInvokeResult InvokeHostTool(const FString& ToolName, const TSharedPtr<FJsonObject>&,
			const FKismetAICancellationToken& CancelToken) override
		{
			HostCalls.Add(ToolName);
			return FKismetAIInvokeResult::FromTyped(OnHostTool ? OnHostTool(CancelToken) : FToolExecutionResult::Success());
		}
		virtual FKismetAIInvokeResult Invoke(const FKismetAIToolInvocation& Invocation) override
		{
			EditorArguments.Add(Invocation.Arguments);
			const int32 Index = FMath::Min(EditorArguments.Num(), EditorResults.Num()) - 1;
			return FKismetAIInvokeResult::FromTyped(Index >= 0 ? EditorResults[Index] : FToolExecutionResult::Success());
		}
		virtual TSet<FString> GetDispatchableToolNames() const override { return {}; }
		virtual FString ResolveHandlerName(const FString&, const FString&) const override { return FString(); }
	};

	FKismetAIAgentConfig MakeHostToolConfig()
	{
		FKismetAIAgentConfig C;
		C.ApiKey = TEXT("unused");
		C.Model = TEXT("claude-sonnet-4-6");
		C.MaxSteps = 8;
		C.MaxRetries = 0;
		C.ThinkingMode = EThinkingMode::Disabled;
		return C;
	}

	TSharedPtr<FJsonObject> HostToolArgs(const TCHAR* Field, const TCHAR* Value)
	{
		TSharedPtr<FJsonObject> A = MakeShared<FJsonObject>();
		A->SetStringField(Field, Value);
		return A;
	}

	int32 CountHostTool(const FCapturedRequest& Request, const FString& Name)
	{
		return Request.Tools.FilterByPredicate([&Name](const TSharedPtr<FJsonValue>& Tool)
			{ return Tool->AsObject()->GetStringField(TEXT("name")) == Name; }).Num();
	}
}
using namespace KismetAIHostToolTest;

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FHostTool_AdvertisedAndRun, "KismetAI.HostTools.AdvertisedAndRun", HostToolFlags)
bool FHostTool_AdvertisedAndRun::RunTest(const FString& Parameters)
{
	FScriptedModelClient Model({ MakeToolTurn(TEXT("t1"), TEXT("edit_file"), HostToolArgs(TEXT("path"), TEXT("A.cpp"))), MakeTextTurn(TEXT("Done.")) });
	FHostInvoker Invoker;
	Invoker.Tools = { MakeHostTool(TEXT("edit_file"), true), MakeHostTool(TEXT("read_blueprint"), false) };
	FKismetAIAgent Agent(Invoker, Model, MakeHostToolConfig());
	TestEqual(TEXT("answer"), Agent.RunTask(TEXT("edit it")), FString(TEXT("Done.")));
	if (!TestTrue(TEXT("two requests"), Model.NumCalls() >= 2)) return false;
	TestEqual(TEXT("the host tool is advertised"), CountHostTool(Model.GetRequests()[0], TEXT("edit_file")), 1);
	TestEqual(TEXT("a host cannot add a second read_blueprint"), CountHostTool(Model.GetRequests()[0], TEXT("read_blueprint")), 1);
	TestTrue(TEXT("instructions are in the prompt"), Model.GetRequests()[0].SystemPrompt.Contains(TEXT("HOST INSTRUCTIONS")));
	TestEqual(TEXT("run once"), Invoker.HostCalls.Num(), 1);
	TestEqual(TEXT("no editor call"), Invoker.EditorArguments.Num(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FHostTool_ReadOnlyRun, "KismetAI.HostTools.ReadOnlyRunRefusesMutation", HostToolFlags)
bool FHostTool_ReadOnlyRun::RunTest(const FString& Parameters)
{
	FScriptedModelClient Model({ MakeToolTurn(TEXT("t1"), TEXT("edit_file")), MakeToolTurn(TEXT("t2"), TEXT("read_file")), MakeTextTurn(TEXT("Proposal.")) });
	FHostInvoker Invoker;
	Invoker.Tools = { MakeHostTool(TEXT("edit_file"), true), MakeHostTool(TEXT("read_file"), false) };
	FKismetAIAgent Agent(Invoker, Model, MakeHostToolConfig());
	Agent.SetReadOnly(true);
	FEventRecorder Rec;
	Agent.RunTask(TEXT("look"), Rec.MakeCallback());
	TestEqual(TEXT("only the read ran"), FString::Join(Invoker.HostCalls, TEXT(",")), FString(TEXT("read_file")));
	const FString* Refusal = Rec.FirstJsonOfType(TEXT("tool_result"));
	TestTrue(TEXT("refused as read-only"), Refusal && Refusal->Contains(TEXT("READ_ONLY_RUN")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FHostTool_Cancel, "KismetAI.HostTools.CancelReachesTheTool", HostToolFlags)
bool FHostTool_Cancel::RunTest(const FString& Parameters)
{
	FScriptedModelClient Model({ MakeToolTurn(TEXT("t1"), TEXT("build_project")), MakeTextTurn(TEXT("Not reached.")) });
	FHostInvoker Invoker;
	Invoker.Tools = { MakeHostTool(TEXT("build_project"), true) };
	FKismetAIAgent Agent(Invoker, Model, MakeHostToolConfig());
	bool bTokenCancelled = false;
	Invoker.OnHostTool = [&](const FKismetAICancellationToken& Token)
	{
		Agent.Abort();
		bTokenCancelled = Token.IsCancelled();
		return FToolExecutionResult::Error(409, TEXT("CANCELLED"), TEXT("stopped"));
	};
	FEventRecorder Rec;
	Agent.RunTask(TEXT("build"), Rec.MakeCallback());
	TestTrue(TEXT("the tool sees the cancel"), bTokenCancelled);
	TestEqual(TEXT("no further model call"), Model.NumCalls(), 1);
	const FString* Done = Rec.FirstJsonOfType(TEXT("done"));
	TestTrue(TEXT("ends cancelled"), Done && Done->Contains(TEXT("\"outcome\":\"cancelled\"")));
	return true;
}

// An editor call that failed because no editor was running must run when the
// model sends it again after a restart, and the model's arguments must arrive.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FHostTool_RetryAfterRestart, "KismetAI.HostTools.SameEditorCallRunsAfterRestart", HostToolFlags)
bool FHostTool_RetryAfterRestart::RunTest(const FString& Parameters)
{
	const TSharedPtr<FJsonObject> Compile = HostToolArgs(TEXT("blueprint"), TEXT("/Game/BP_A"));
	FScriptedModelClient Model({ MakeToolTurn(TEXT("t1"), TEXT("compile_blueprint"), Compile), MakeToolTurn(TEXT("t2"), TEXT("compile_blueprint"), Compile),
		MakeToolTurn(TEXT("t3"), TEXT("restart_editor")), MakeToolTurn(TEXT("t4"), TEXT("compile_blueprint"), Compile), MakeTextTurn(TEXT("Done.")) });
	FHostInvoker Invoker;
	Invoker.Tools = { MakeHostTool(TEXT("restart_editor"), true) };
	const FToolExecutionResult Down = FToolExecutionResult::NotStartedError(503, TEXT("EDITOR_NOT_READY"), TEXT("The editor is Down"));
	Invoker.EditorResults = { Down, Down, FToolExecutionResult::Success() };
	FKismetAIAgent Agent(Invoker, Model, MakeHostToolConfig());
	Agent.RunTask(TEXT("compile"));
	TestEqual(TEXT("every call reached the host"), Invoker.EditorArguments.Num(), 3);
	TestTrue(TEXT("with the model's arguments"), Invoker.EditorArguments.Num() > 0 && Invoker.EditorArguments[0].IsValid()
		&& Invoker.EditorArguments[0]->GetStringField(TEXT("blueprint")) == TEXT("/Game/BP_A"));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FHostTool_Progress, "KismetAI.HostTools.MutationIsProgress", HostToolFlags)
bool FHostTool_Progress::RunTest(const FString& Parameters)
{
	FKismetAILoopHealth Health;
	for (int32 Turn = 0; Turn < 4; ++Turn)
	{
		Health.OnHostMutation();
		Health.OnTurnEnd(1);
	}
	TestTrue(TEXT("no NO PROGRESS note"), Health.BuildOrchestratorNote(50).IsEmpty());
	const FString Read = TEXT("{\"query\":\"x\"}");
	Health.OnToolResult(TEXT("search_assets"), Read, false, false);
	TestTrue(TEXT("a repeated read is skipped"), Health.DecideDisposition(TEXT("search_assets"), Read) == EToolCallDisposition::SkipDuplicateRead);
	Health.OnHostMutation();
	TestTrue(TEXT("and runs again after a host change"), Health.DecideDisposition(TEXT("search_assets"), Read) == EToolCallDisposition::Execute);
	return true;
}
