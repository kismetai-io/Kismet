// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#include "KismetAIAuth.h"
#include "KismetAISettings.h"
#include "ScopedTempHome.h"
#include "Dom/JsonObject.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/ScopeExit.h"

// Share sessions is opt-in. The one-time question may be shown only to a
// signed-in account whose state the server has confirmed as never answered,
// and never in a project (or environment) that turned sharing off. Consent is
// never assumed locally: an opt-in that cannot be sent does not count.

namespace
{
	TSharedPtr<FJsonObject> MeResponse(bool bOptedIn, bool bPromptAnswered)
	{
		const TSharedRef<FJsonObject> Share = MakeShared<FJsonObject>();
		Share->SetBoolField(TEXT("opted_in"), bOptedIn);
		Share->SetBoolField(TEXT("prompt_answered"), bPromptAnswered);
		const TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();
		Root->SetObjectField(TEXT("share_sessions"), Share);
		return Root;
	}

	void SignIn()
	{
		FKismetAIAuthSession Session;
		Session.Token = TEXT("share-sessions-test-token");
		Session.Email = TEXT("dev@example.test");
		KismetAIAuth::SaveSession(Session);
	}

	// Outcome of a choice that must be refused before any request is made:
	// the callback has already run, with false, when the call returns.
	bool RefusedWithoutRequest(const TCHAR* Action)
	{
		bool bCalled = false;
		bool bOk = true;
		KismetAIAuth::SetShareSessionsChoice(Action, [&bCalled, &bOk](bool bResult) { bCalled = true; bOk = bResult; });
		return bCalled && !bOk;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FShareSessionsQuestionGate, "KismetAI.Account.ShareSessionsQuestionGate",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FShareSessionsQuestionGate::RunTest(const FString&)
{
	FScopedTempHome Home(TEXT("ShareSessionsGate"));
	UKismetAISettings* Settings = GetMutableDefault<UKismetAISettings>();
	const bool bOriginalAllowed = Settings->bAllowSessionSharing;
	const FString OriginalEnv = FPlatformMisc::GetEnvironmentVariable(TEXT("KISMET_SHARE_SESSIONS_DISABLE"));
	ON_SCOPE_EXIT
	{
		Settings->bAllowSessionSharing = bOriginalAllowed;
		FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_SHARE_SESSIONS_DISABLE"), *OriginalEnv);
		KismetAIAuth::ClearSession();
	};
	Settings->bAllowSessionSharing = true;
	FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_SHARE_SESSIONS_DISABLE"), TEXT(""));

	// Signed in, but the server has not said anything yet.
	KismetAIAuth::ClearSession();
	SignIn();
	TestFalse(TEXT("state unknown before the first /me"), KismetAIAuth::IsShareSessionsStateKnown());
	TestFalse(TEXT("never asked on an unknown state"), KismetAIAuth::ShouldAskShareSessions());
	TestEqual(TEXT("no control on an unknown state"), KismetAIAuth::GetShareSessionsControlState(), FString());

	// An older server sends no share_sessions object: still unknown.
	TestFalse(TEXT("response without the object is not applied"),
		KismetAIAuth::ApplyShareSessionsState(MakeShared<FJsonObject>()));
	TestFalse(TEXT("still unknown"), KismetAIAuth::IsShareSessionsStateKnown());
	TestFalse(TEXT("still not asked"), KismetAIAuth::ShouldAskShareSessions());

	// Confirmed as never answered: ask.
	TestTrue(TEXT("response applied"), KismetAIAuth::ApplyShareSessionsState(MeResponse(false, false)));
	TestTrue(TEXT("asked once confirmed unanswered"), KismetAIAuth::ShouldAskShareSessions());
	TestFalse(TEXT("not opted in"), KismetAIAuth::IsShareSessionsOptedIn());
	TestEqual(TEXT("control shows off"), KismetAIAuth::GetShareSessionsControlState(), FString(TEXT("off")));

	// The project switch (through the resolver the module installs).
	Settings->bAllowSessionSharing = false;
	TestFalse(TEXT("project switch off: sharing not allowed"), KismetAIAuth::IsShareSessionsAllowedHere());
	TestFalse(TEXT("project switch off: not asked"), KismetAIAuth::ShouldAskShareSessions());
	TestEqual(TEXT("project switch off: control is blocked"), KismetAIAuth::GetShareSessionsControlState(), FString(TEXT("blocked")));
	TestTrue(TEXT("project switch off: opt-in refused without a request"), RefusedWithoutRequest(TEXT("opt_in")));
	TestFalse(TEXT("refused opt-in is not consent"), KismetAIAuth::IsShareSessionsOptedIn());
	Settings->bAllowSessionSharing = true;
	TestTrue(TEXT("project switch on again: asked"), KismetAIAuth::ShouldAskShareSessions());

	// The environment switch.
	for (const TCHAR* Value : { TEXT("1"), TEXT("true"), TEXT("TRUE") })
	{
		FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_SHARE_SESSIONS_DISABLE"), Value);
		TestFalse(FString::Printf(TEXT("env %s: not allowed"), Value), KismetAIAuth::IsShareSessionsAllowedHere());
		TestFalse(FString::Printf(TEXT("env %s: not asked"), Value), KismetAIAuth::ShouldAskShareSessions());
	}
	FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_SHARE_SESSIONS_DISABLE"), TEXT(""));
	TestTrue(TEXT("env cleared: asked"), KismetAIAuth::ShouldAskShareSessions());

	// Answered either way, or already sharing: never asked again.
	KismetAIAuth::ApplyShareSessionsState(MeResponse(false, true));
	TestFalse(TEXT("declined earlier: not asked"), KismetAIAuth::ShouldAskShareSessions());
	KismetAIAuth::ApplyShareSessionsState(MeResponse(true, true));
	TestFalse(TEXT("already sharing: not asked"), KismetAIAuth::ShouldAskShareSessions());
	TestTrue(TEXT("opted in mirrored"), KismetAIAuth::IsShareSessionsOptedIn());
	TestEqual(TEXT("control shows on"), KismetAIAuth::GetShareSessionsControlState(), FString(TEXT("on")));
	Settings->bAllowSessionSharing = false;
	TestEqual(TEXT("sharing account in a project that turned it off: blocked"),
		KismetAIAuth::GetShareSessionsControlState(), FString(TEXT("blocked")));
	Settings->bAllowSessionSharing = true;

	// The state belongs to the account: signing out forgets it.
	KismetAIAuth::ApplyShareSessionsState(MeResponse(false, false));
	KismetAIAuth::ClearSession();
	TestFalse(TEXT("unknown after sign-out"), KismetAIAuth::IsShareSessionsStateKnown());
	TestFalse(TEXT("opt-in forgotten after sign-out"), KismetAIAuth::IsShareSessionsOptedIn());
	TestFalse(TEXT("signed out: not asked"), KismetAIAuth::ShouldAskShareSessions());
	TestEqual(TEXT("signed out: no control"), KismetAIAuth::GetShareSessionsControlState(), FString());

	// Signed out, or an unknown action: refused before any request.
	TestTrue(TEXT("signed out: opt-in refused"), RefusedWithoutRequest(TEXT("opt_in")));
	SignIn();
	TestTrue(TEXT("unknown action refused"), RefusedWithoutRequest(TEXT("yes")));
	TestFalse(TEXT("nothing above granted consent"), KismetAIAuth::IsShareSessionsOptedIn());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FShareSessionsConsentVersion, "KismetAI.Account.ShareSessionsConsentVersionMatchesPage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FShareSessionsConsentVersion::RunTest(const FString&)
{
	// The version sent with an opt-in must name the wording the page shows.
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("KismetAI"));
	if (!TestTrue(TEXT("plugin found"), Plugin.IsValid()))
	{
		return false;
	}
	FString Page;
	if (!TestTrue(TEXT("ui.html read"), FFileHelper::LoadFileToString(Page, *(Plugin->GetBaseDir() / TEXT("Config/ui.html")))))
	{
		return false;
	}
	const FString Expected = FString::Printf(
		TEXT("id=\"login-state-share\" data-consent-version=\"%s\""), KismetAIAuth::GetShareSessionsConsentVersion());
	TestTrue(TEXT("page carries the same consent version"), Page.Contains(Expected, ESearchCase::CaseSensitive));
	return true;
}
