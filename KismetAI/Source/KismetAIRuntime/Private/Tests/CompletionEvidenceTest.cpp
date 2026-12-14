// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0
#include "KismetAIMutationOutcome.h"
#include "Misc/AutomationTest.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCompletionEvidenceLedger,
	"KismetAI.CompletionEvidence.Ledger", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FCompletionEvidenceLedger::RunTest(const FString& Parameters)
{
	FKismetAIRunOutcomeLedger Ledger;
	FKismetAIMutationOutcome A;
	A.PackageName = TEXT("/Game/A");
	A.CompileStatus = EKismetAICompileStatus::Failed;
	Ledger.Record(TEXT("compile_blueprint"), A);
	TestEqual(TEXT("compile-only failure remains evidence"), Ledger.GetCompileFailedPackages().Num(), 1);
	FKismetAIMutationOutcome B;
	B.PackageName = TEXT("/Game/B");
	B.bAppliedInMemory = true;
	B.CompileStatus = EKismetAICompileStatus::Succeeded;
	B.SaveStatus = EKismetAISaveStatus::Saved;
	Ledger.Record(TEXT("edit_blueprint"), B);
	TestTrue(TEXT("A failure survives B success"), Ledger.NeedsAttention());
	B.CompileStatus = EKismetAICompileStatus::NotRun;
	B.SaveStatus = EKismetAISaveStatus::NotRequested;
	B.SaveSkipReason = KismetAISaveSkipReason::NotAutosaved;
	Ledger.Record(TEXT("edit_blueprint"), B);
	TestEqual(TEXT("not-autosaved changed package is unsaved"), Ledger.GetUnsavedPackages().Num(), 1);
	const auto Packages = Ledger.BuildEventJson()->GetArrayField(TEXT("packages"));
	for (const auto& Value : Packages)
	{
		const auto Entry = Value->AsObject();
		if (Entry->GetStringField(TEXT("package")) == TEXT("/Game/B"))
			TestEqual(TEXT("earlier compile success is stale after mutation"), Entry->GetStringField(TEXT("compile_status")), FString(TEXT("not_run")));
	}
	return true;
}


IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCompletionEvidenceIsolation,
	"KismetAI.CompletionEvidence.OperationAndRunIsolation", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FCompletionEvidenceIsolation::RunTest(const FString& Parameters)
{
	auto Call = [](const TCHAR* Tool, const TCHAR* Status, const FKismetAIMutationOutcome& Outcome, const TCHAR* Run, const TCHAR* Value = TEXT("one"))
	{
		auto Entry = MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("tool_name"), Tool); Entry->SetStringField(TEXT("status"), Status);
		Entry->SetStringField(TEXT("run_id"), Run); Entry->SetStringField(TEXT("call_id"), Run);
		auto Input = MakeShared<FJsonObject>();
		Input->SetStringField(TEXT("blueprint"), TEXT("/Game/A.A")); Input->SetStringField(TEXT("value"), Value);
		Entry->SetObjectField(TEXT("input"), Input); Entry->SetObjectField(TEXT("mutation_outcome"), Outcome.ToJson());
		return Entry;
	};
	auto Package = [](const FKismetAIRunOutcomeLedger& Ledger)
	{
		const auto Event = Ledger.BuildEventJson();
		const TArray<TSharedPtr<FJsonValue>>* Entries = nullptr;
		return Event->TryGetArrayField(TEXT("packages"), Entries) && !Entries->IsEmpty() ? (*Entries)[0]->AsObject() : MakeShared<FJsonObject>();
	};
	FKismetAIMutationOutcome Edit;
	Edit.PackageName = TEXT("/Game/A"); Edit.bAppliedInMemory = true;
	Edit.SaveStatus = EKismetAISaveStatus::Saved; Edit.CompileStatus = EKismetAICompileStatus::Succeeded;
	FKismetAIRunOutcomeLedger Failed;
	Failed.RecordCommittedCall(Call(TEXT("edit_blueprint"), TEXT("failed"), Edit, TEXT("old")));
	FKismetAIMutationOutcome Compile = Edit; Compile.bAppliedInMemory = false; Compile.SaveStatus = EKismetAISaveStatus::NotRequested;
	Failed.RecordCommittedCall(Call(TEXT("compile_blueprint"), TEXT("succeeded"), Compile, TEXT("new")));
	TestEqual(TEXT("compile cannot erase rejected edit"), Failed.BuildCompletionSummary(TEXT("completed"))->GetStringField(TEXT("status")), FString(TEXT("partial")));
	Failed.RecordCommittedCall(Call(TEXT("edit_blueprint"), TEXT("succeeded"), Edit, TEXT("new"), TEXT("different")));
	TestTrue(TEXT("different edit cannot erase rejected operation"), Failed.HasUnresolvedEvidence());
	Failed.RecordCommittedCall(Call(TEXT("edit_blueprint"), TEXT("succeeded"), Edit, TEXT("new")));
	TestFalse(TEXT("exact successful applied edit supersedes its failure"), Failed.HasUnresolvedEvidence());

	FKismetAIRunOutcomeLedger Prior;
	Edit.SaveStatus = EKismetAISaveStatus::Failed;
	Prior.RecordCommittedCall(Call(TEXT("edit_blueprint"), TEXT("succeeded"), Edit, TEXT("old")));
	Prior.RetainPriorUnresolved();
	Edit.SaveStatus = EKismetAISaveStatus::Saved;
	Prior.RecordCommittedCall(Call(TEXT("edit_blueprint"), TEXT("succeeded"), Edit, TEXT("new")));
	TestFalse(TEXT("fully resolved new edit is current evidence"), Package(Prior)->GetBoolField(TEXT("prior_evidence")));
	TestEqual(TEXT("new edit has new run identity"), Package(Prior)->GetStringField(TEXT("evidence_run_id")), FString(TEXT("new")));

	FKismetAIRunOutcomeLedger Missing;
	Edit.CompileStatus = EKismetAICompileStatus::NotRun;
	Missing.RecordCommittedCall(Call(TEXT("edit_blueprint"), TEXT("succeeded"), Edit, TEXT("old")));
	Missing.RetainPriorUnresolved();
	TestEqual(TEXT("historical missing compile remains visible"), Missing.GetUnverifiedPackages().Num(), 1);
	TestEqual(TEXT("historical missing compile does not nudge read-only turn"), Missing.GetUnverifiedPackages(true).Num(), 0);
	Missing.RecordCommittedCall(Call(TEXT("edit_blueprint"), TEXT("succeeded"), Edit, TEXT("new")));
	TestEqual(TEXT("current unverified mutation is nudge candidate"), Missing.GetUnverifiedPackages(true).Num(), 1);
	TestEqual(TEXT("mixed evidence retains original run"), Package(Missing)->GetStringField(TEXT("prior_run_id")), FString(TEXT("old")));
	TestTrue(TEXT("mixed attribution is explicit"), Package(Missing)->GetStringField(TEXT("summary")).Contains(TEXT("unresolved earlier-run state")));

	FKismetAIRunOutcomeLedger Human;
	Edit.CompileStatus = EKismetAICompileStatus::Succeeded; Edit.bPackageWasDirtyBefore = true;
	Human.Record(TEXT("edit_blueprint"), Edit); Human.Record(TEXT("compile_blueprint"), Compile);
	TestTrue(TEXT("compile preserves human-save disclosure text"), Package(Human)->GetStringField(TEXT("summary")).Contains(TEXT("pre-existing unsaved user changes")));

	FKismetAIRunOutcomeLedger PendingCompile;
	Compile.CompileStatus = EKismetAICompileStatus::NotRun;
	PendingCompile.Record(TEXT("compile_material"), Compile);
	TestEqual(TEXT("compile without finished resource is missing verification"), PendingCompile.GetUnverifiedPackages().Num(), 1);
	TestEqual(TEXT("compile-only pending state is partial"), PendingCompile.BuildCompletionSummary(TEXT("completed"))->GetStringField(TEXT("status")), FString(TEXT("partial")));
	return true;
}


IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCompletionEvidenceSemanticRepair,
	"KismetAI.CompletionEvidence.SemanticRepairIdentity", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FCompletionEvidenceSemanticRepair::RunTest(const FString& Parameters)
{
	FKismetAIMutationOutcome Outcome;
	Outcome.PackageName = TEXT("/Game/A"); Outcome.bAppliedInMemory = true;
	Outcome.SaveStatus = EKismetAISaveStatus::Saved; Outcome.CompileStatus = EKismetAICompileStatus::Succeeded;
	auto Call = [&Outcome](const TCHAR* Status, const FString& Json)
	{
		auto Entry = MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("tool_name"), TEXT("edit_blueprint")); Entry->SetStringField(TEXT("status"), Status);
		TSharedPtr<FJsonObject> Input;
		FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Input);
		Entry->SetObjectField(TEXT("input"), Input); Entry->SetObjectField(TEXT("mutation_outcome"), Outcome.ToJson());
		return Entry;
	};
	const FString Original = TEXT("{\"blueprint\":\"/Game/A.A\",\"expected_revision\":\"old\",\"operations\":[{\"action\":\"set_pin_default\",\"node\":\"N\",\"pin\":\"P\",\"value\":\"one\"}]}");
	const FString Reordered = TEXT("{\"operations\":[{\"value\":\"one\",\"pin\":\"P\",\"node\":\"N\",\"action\":\"set_pin_default\"}],\"expected_revision\":\"fresh\",\"blueprint\":\"/game/a\"}");
	FKismetAIRunOutcomeLedger Ledger;
	Ledger.RecordCommittedCall(Call(TEXT("failed"), Original));
	Ledger.RecordCommittedCall(Call(TEXT("succeeded"), Reordered.Replace(TEXT("one"), TEXT("different"))));
	TestTrue(TEXT("a different operand does not supersede failed edit"), Ledger.HasUnresolvedEvidence());
	Ledger.RecordCommittedCall(Call(TEXT("succeeded"), Reordered));
	TestFalse(TEXT("same edit with fresh revision and reordered keys resolves failure"), Ledger.HasUnresolvedEvidence());
	return true;
}


// run_end telemetry's verification value. Each case is one run's evidence;
// see docs/run-verification.md for the definition.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCompletionEvidenceVerification,
	"KismetAI.CompletionEvidence.Verification", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FCompletionEvidenceVerification::RunTest(const FString& Parameters)
{
	auto Call = [](const TCHAR* Tool, const TCHAR* Status, const FKismetAIMutationOutcome* Outcome, const TCHAR* Run, const TCHAR* Value = TEXT("one"))
	{
		auto Entry = MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("tool_name"), Tool); Entry->SetStringField(TEXT("status"), Status);
		Entry->SetStringField(TEXT("run_id"), Run); Entry->SetStringField(TEXT("call_id"), Run);
		auto Input = MakeShared<FJsonObject>();
		Input->SetStringField(TEXT("blueprint"), TEXT("/Game/A.A")); Input->SetStringField(TEXT("value"), Value);
		Entry->SetObjectField(TEXT("input"), Input);
		if (Outcome) Entry->SetObjectField(TEXT("mutation_outcome"), Outcome->ToJson());
		return Entry;
	};
	auto Is = [this](const TCHAR* What, const TCHAR* Actual, const TCHAR* Expected)
	{
		TestEqual(What, FString(Actual), FString(Expected));
	};
	using namespace KismetAIRunVerification;

	FKismetAIMutationOutcome Edit;
	Edit.PackageName = TEXT("/Game/A"); Edit.bAppliedInMemory = true;
	Edit.SaveStatus = EKismetAISaveStatus::Saved; Edit.CompileStatus = EKismetAICompileStatus::NotRun;
	FKismetAIMutationOutcome Compile;
	Compile.PackageName = TEXT("/Game/A"); Compile.CompileStatus = EKismetAICompileStatus::Succeeded;

	FKismetAIRunOutcomeLedger Empty;
	Is(TEXT("read-only run"), Empty.ClassifyVerification(true), NoChange);
	Is(TEXT("read-only failed run"), Empty.ClassifyVerification(false), NoChange);

	FKismetAIRunOutcomeLedger Clean;
	Clean.RecordCommittedCall(Call(TEXT("edit_blueprint"), TEXT("succeeded"), &Edit, TEXT("r")));
	Is(TEXT("edit without a compile"), Clean.ClassifyVerification(true), Unverified);
	Clean.RecordCommittedCall(Call(TEXT("compile_blueprint"), TEXT("succeeded"), &Compile, TEXT("r")));
	Is(TEXT("edit then compile"), Clean.ClassifyVerification(true), Verified);
	TestEqual(TEXT("one asset changed"), Clean.GetChangedPackageCount(), 1);
	Is(TEXT("verified edit in a run that did not finish"), Clean.ClassifyVerification(false), Partial);
	TestEqual(TEXT("completion summary carries verification"),
		Clean.BuildCompletionSummary(TEXT("completed"))->GetStringField(TEXT("verification")), FString(Verified));
	TestEqual(TEXT("completion summary carries the count"),
		Clean.BuildCompletionSummary(TEXT("completed"))->GetNumberField(TEXT("changed_asset_count")), 1.0);
	Clean.RecordCommittedCall(Call(TEXT("edit_blueprint"), TEXT("succeeded"), &Edit, TEXT("r"), TEXT("two")));
	Is(TEXT("a later edit makes the compile stale"), Clean.ClassifyVerification(true), Unverified);

	FKismetAIRunOutcomeLedger Broken;
	Broken.RecordCommittedCall(Call(TEXT("edit_blueprint"), TEXT("succeeded"), &Edit, TEXT("r")));
	FKismetAIMutationOutcome BadCompile = Compile; BadCompile.CompileStatus = EKismetAICompileStatus::Failed; BadCompile.CompileErrorCount = 2;
	Broken.RecordCommittedCall(Call(TEXT("compile_blueprint"), TEXT("succeeded"), &BadCompile, TEXT("r")));
	Is(TEXT("changed asset does not compile"), Broken.ClassifyVerification(true), Failed);

	FKismetAIRunOutcomeLedger SaveFailed;
	FKismetAIMutationOutcome Unsaved = Edit; Unsaved.CompileStatus = EKismetAICompileStatus::Succeeded;
	Unsaved.SaveStatus = EKismetAISaveStatus::Failed; Unsaved.SaveError = TEXT("read-only");
	SaveFailed.RecordCommittedCall(Call(TEXT("edit_blueprint"), TEXT("succeeded"), &Unsaved, TEXT("r")));
	Is(TEXT("save failed"), SaveFailed.ClassifyVerification(true), Failed);

	FKismetAIRunOutcomeLedger NotAutosaved;
	FKismetAIMutationOutcome InMemory = Edit; InMemory.CompileStatus = EKismetAICompileStatus::Succeeded;
	InMemory.SaveStatus = EKismetAISaveStatus::NotRequested; InMemory.SaveSkipReason = KismetAISaveSkipReason::EvalMode;
	NotAutosaved.RecordCommittedCall(Call(TEXT("edit_blueprint"), TEXT("succeeded"), &InMemory, TEXT("r")));
	Is(TEXT("a save that was not requested is not a failure"), NotAutosaved.ClassifyVerification(true), Verified);

	// A rejected edit reports an outcome that applied nothing.
	FKismetAIMutationOutcome NothingApplied;
	NothingApplied.PackageName = TEXT("/Game/A"); NothingApplied.SaveSkipReason = KismetAISaveSkipReason::NothingApplied;
	FKismetAIRunOutcomeLedger Rejected;
	Rejected.RecordCommittedCall(Call(TEXT("edit_blueprint"), TEXT("failed"), &NothingApplied, TEXT("r")));
	Is(TEXT("every attempted edit was rejected"), Rejected.ClassifyVerification(true), Failed);
	Rejected.RecordCommittedCall(Call(TEXT("edit_blueprint"), TEXT("succeeded"), &Edit, TEXT("r"), TEXT("other")));
	Rejected.RecordCommittedCall(Call(TEXT("compile_blueprint"), TEXT("succeeded"), &Compile, TEXT("r")));
	Is(TEXT("one edit rejected, another applied and compiled"), Rejected.ClassifyVerification(true), Partial);
	Rejected.RecordCommittedCall(Call(TEXT("edit_blueprint"), TEXT("succeeded"), &Edit, TEXT("r")));
	Rejected.RecordCommittedCall(Call(TEXT("compile_blueprint"), TEXT("succeeded"), &Compile, TEXT("r")));
	Is(TEXT("the rejected edit later applied"), Rejected.ClassifyVerification(true), Verified);

	FKismetAIRunOutcomeLedger CompileOnly;
	CompileOnly.RecordCommittedCall(Call(TEXT("compile_blueprint"), TEXT("failed"), &BadCompile, TEXT("r")));
	Is(TEXT("compiling an unchanged broken asset is not this run's change"), CompileOnly.ClassifyVerification(true), NoChange);

	FKismetAIRunOutcomeLedger Unknown;
	Unknown.RecordUnknown(TEXT("edit_blueprint has no structured evidence"));
	Is(TEXT("a call without evidence"), Unknown.ClassifyVerification(true), Unverified);

	FKismetAIRunOutcomeLedger Unrestored;
	FKismetAIMutationOutcome Rollback;
	Rollback.PackageName = TEXT("/Game/A"); Rollback.RecoveryStatus = EKismetAIRecoveryStatus::RestoreFailed;
	Unrestored.Record(TEXT("edit_blueprint"), Rollback);
	Is(TEXT("an unverified rollback"), Unrestored.ClassifyVerification(true), Unverified);

	// A resumed session: the earlier run's unresolved evidence stays in the
	// completion summary but is not this run's outcome.
	FKismetAIRunOutcomeLedger Resumed;
	Resumed.RecordCommittedCall(Call(TEXT("edit_blueprint"), TEXT("succeeded"), &Unsaved, TEXT("old")));
	Resumed.RecordCommittedCall(Call(TEXT("edit_blueprint"), TEXT("failed"), &NothingApplied, TEXT("old"), TEXT("lost")));
	Resumed.Record(TEXT("edit_blueprint"), Rollback);
	Resumed.RetainPriorUnresolved();
	Resumed.RecordUnknown(TEXT("Earlier run old: edit_blueprint has an uncertain mutation outcome"));
	Resumed.MarkRunStart();
	Is(TEXT("earlier-run evidence is not this run's change"), Resumed.ClassifyVerification(true), NoChange);
	TestTrue(TEXT("earlier-run evidence still needs attention"), Resumed.NeedsAttention());
	return true;
}
