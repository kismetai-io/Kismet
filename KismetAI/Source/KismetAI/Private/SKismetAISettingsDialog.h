// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "KismetAISignIn.h"

#include "CoreMinimal.h"
#include "Widgets/SCompoundWidget.h"
#include "Widgets/DeclarativeSyntaxSupport.h"

class SEditableTextBox;
class SScrollBox;
class SSearchBox;
class SVerticalBox;
class SWidget;
class SWindow;
struct FKismetAIProviderProfile;

// Fired when a profile's credential changes here: a key saved or removed, a
// sign-out, or a sign-in that finished (even after the window closed).
DECLARE_MULTICAST_DELEGATE_TwoParams(FOnKismetAIConnectionChanged, const FString& /*ProviderId*/, bool /*bConnected*/);

// "Kismet Settings" window, "Models and accounts" page.
//
// Connected: one card per provider profile that has a credential (an account
// sign-in, a stored key or its environment variable), in Config/providers.json
// order. Manage opens sign-out or key replace/remove inline.
//
// Add a provider: one row per Vendor (profiles sharing a Vendor are one row,
// ordered by the vendor's first profile), filtered by search text and by kind
// (Subscription, API key, Local). Connect expands the row: a chooser when the
// vendor has several unconnected profiles, then the chosen profile's sign-in
// steps (KismetAISignIn) and/or key field.
//
// Keys go to the per-machine encrypted keystore (KismetAIKeyStore) and apply to
// the running FKismetAIAgentConfig at once. Stored key values are never shown.
class SKismetAISettingsDialog : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SKismetAISettingsDialog) {}
	SLATE_END_ARGS()

	void Construct(const FArguments& InArgs);

	// Opens the window, or brings the open one to the front. FocusProviderId:
	// a connected profile's card is scrolled into view; otherwise its vendor
	// row is expanded with that profile chosen and its key field focused.
	// Parented to the editor's main window when available; non-modal.
	static void OpenAsWindow(const FString& FocusProviderId = FString());

	// OpenAsWindow, then start that provider's account sign-in unless it is
	// already signed in or waiting for approval.
	static void OpenAndSignIn(const FString& ProviderId);

	// Profiles that take a user key or sign-in, in providers.json order. Exposed for tests.
	static TArray<FString> GetKeyProviderIds();

	// Vendor row names in display order, connected or not, local included. Exposed for tests.
	static TArray<FString> GetVendorNames();

	static FOnKismetAIConnectionChanged& OnConnectionChanged();

private:
	enum class EKindFilter : uint8 { All, Subscription, ApiKey, Local };

	struct FVendor
	{
		FString Name;
		TArray<FString> ProfileIds;   // providers.json order
		bool bSubscription = false;
		bool bApiKey = false;
		bool bLocal = false;
	};

	TArray<FVendor> Vendors;

	// View state; the lists are regenerated from it by RebuildLists.
	FString ExpandedVendor;
	TMap<FString, FString> ChosenProfile;   // vendor -> profile id
	FString SearchText;
	EKindFilter Filter = EKindFilter::All;
	FString ManageOpenId;
	TMap<FString, FString> KeyErrors;       // profile id -> last save error

	TSharedPtr<SScrollBox> ScrollBox;
	TSharedPtr<SSearchBox> SearchBox;
	TSharedPtr<SVerticalBox> ConnectedBox;
	TSharedPtr<SVerticalBox> VendorBox;

	// Widgets of the current build, for focus and input reads.
	TMap<FString, TSharedPtr<SWidget>> CardWidgets;     // profile id
	TMap<FString, TSharedPtr<SWidget>> VendorWidgets;   // vendor name
	TMap<FString, TSharedPtr<SEditableTextBox>> KeyInputs;
	TMap<FString, TSharedPtr<SEditableTextBox>> DomainInputs;

	void RebuildLists();
	TSharedRef<SWidget> BuildConnectedCard(const FKismetAIProviderProfile& Profile);
	TSharedRef<SWidget> BuildManageArea(const FKismetAIProviderProfile& Profile);
	TSharedRef<SWidget> BuildVendorRow(const FVendor& Vendor);
	TSharedRef<SWidget> BuildConnectControls(const FVendor& Vendor, const FKismetAIProviderProfile& Profile);
	TSharedRef<SWidget> BuildSignInFlow(const FKismetAIProviderProfile& Profile);
	TSharedRef<SWidget> BuildKeyField(const FKismetAIProviderProfile& Profile, const FString& Hint);
	TSharedRef<SWidget> BuildFilterButton(EKindFilter InFilter, const FString& Label);

	bool VendorPassesFilters(const FVendor& Vendor) const;
	TArray<FString> UnconnectedProfiles(const FVendor& Vendor) const;
	const FVendor* FindVendorOf(const FString& ProviderId) const;
	void ToggleVendor(const FString& VendorName);

	void BeginSignIn(const FString& ProviderId);
	void SignOut(const FString& ProviderId);
	FReply SaveKey(const FString& ProviderId);
	FReply RemoveKey(const FString& ProviderId);

	void FocusProvider(const FString& ProviderId);
	void CloseHostingWindow();

	// Runs on the game thread for any sign-in this window started, including
	// one whose window has since closed.
	static void HandleSignInProgress(const FString& ProviderId, const KismetAISignIn::FProgress& Progress);

	static TWeakPtr<SWindow> OpenWindow;
	static TWeakPtr<SKismetAISettingsDialog> OpenDialog;
};
