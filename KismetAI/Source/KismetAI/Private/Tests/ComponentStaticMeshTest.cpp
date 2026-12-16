// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0
//
// set_component_property on StaticMesh: the write goes through reflection, so the
// handler must tell the component. Otherwise the next GetStaticMesh() fails an
// engine ensure, which automation reports as an error.

#include "Misc/AutomationTest.h"
#include "KismetAIModule.h"
#include "Components/StaticMeshComponent.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
#include "Engine/StaticMesh.h"
#include "GameFramework/Actor.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "UObject/Package.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FComponentStaticMesh_SetProperty, "KismetAI.Components.StaticMesh.SetProperty",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FComponentStaticMesh_SetProperty::RunTest(const FString& Parameters)
{
	UPackage* Package = CreatePackage(TEXT("/Temp/KismetCompStaticMeshBP"));
	UBlueprint* Blueprint = FKismetEditorUtilities::CreateBlueprint(AActor::StaticClass(), Package,
		FName("BP_CompStaticMesh"), BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
	if (!TestNotNull(TEXT("blueprint created"), Blueprint)) return false;

	const TSharedRef<FJsonObject> Add = MakeShared<FJsonObject>();
	Add->SetStringField(TEXT("action"), TEXT("add_component"));
	Add->SetStringField(TEXT("name"), TEXT("Cube"));
	Add->SetStringField(TEXT("class"), TEXT("StaticMeshComponent"));
	const TSharedRef<FJsonObject> Set = MakeShared<FJsonObject>();
	Set->SetStringField(TEXT("action"), TEXT("set_component_property"));
	Set->SetStringField(TEXT("name"), TEXT("Cube"));
	Set->SetStringField(TEXT("property"), TEXT("StaticMesh"));
	Set->SetStringField(TEXT("value"), TEXT("/Engine/BasicShapes/Cube.Cube"));

	const TSharedPtr<FJsonObject> Body = MakeShared<FJsonObject>();
	Body->SetStringField(TEXT("blueprint"), Blueprint->GetPathName());
	Body->SetArrayField(TEXT("operations"), { MakeShared<FJsonValueObject>(Add), MakeShared<FJsonValueObject>(Set) });
	FKismetAIModule::Get().ExecuteHandlerDirect(&FKismetAIModule::HandleManageComponents, Body);

	const UStaticMeshComponent* Component = nullptr;
	for (const USCS_Node* Node : Blueprint->SimpleConstructionScript->GetAllNodes())
	{
		if (Node && Node->GetVariableName() == FName("Cube")) Component = Cast<UStaticMeshComponent>(Node->ComponentTemplate);
	}
	if (!TestNotNull(TEXT("component added"), Component)) return false;
	const UStaticMesh* Mesh = Component->GetStaticMesh();
	TestEqual(TEXT("mesh assigned"), Mesh ? Mesh->GetPathName() : FString(), FString(TEXT("/Engine/BasicShapes/Cube.Cube")));
	return true;
}
