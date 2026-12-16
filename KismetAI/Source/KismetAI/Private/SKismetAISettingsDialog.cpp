// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#include "SKismetAISettingsDialog.h"

#include "KismetAIKeyStore.h"
#include "KismetAIModule.h"
#include "KismetAIAgent.h"
#include "KismetAIProviderProfile.h"

#include "Brushes/SlateRoundedBoxBrush.h"
#include "Containers/Ticker.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/PlatformApplicationMisc.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Styling/AppStyle.h"
#include "Styling/CoreStyle.h"
#include "Styling/StyleColors.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Input/SHyperlink.h"
#include "Widgets/Input/SSearchBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/Layout/SSeparator.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SWindow.h"
#include "Widgets/Text/STextBlock.h"

TWeakPtr<SWindow> SKismetAISettingsDialog::OpenWindow;
TWeakPtr<SKismetAISettingsDialog> SKismetAISettingsDialog::OpenDialog;

namespace
{
	// A profile takes a credential the user supplies: a key or a sign-in.
	// Local runtimes take none.
	bool TakesUserKey(const FKismetAIProviderProfile& Profile)
	{
		return (!Profile.KeySlot.IsEmpty() || Profile.SignIn != EKismetAISignInFlow::None)
			&& !Profile.bLocal && Profile.Auth != EKismetAIAuthStyle::None;
	}

	// Profiles the window offers: everything the user can connect or set up.
	bool IsListed(const FKismetAIProviderProfile& Profile)
	{
		return TakesUserKey(Profile) || Profile.bLocal;
	}

	FString EnvValue(const FString& EnvVarName)
	{
		return EnvVarName.IsEmpty() ? FString() : FPlatformMisc::GetEnvironmentVariable(*EnvVarName);
	}

	FString VendorOf(const FKismetAIProviderProfile& Profile)
	{
		if (!Profile.Vendor.IsEmpty()) return Profile.Vendor;
		return Profile.DisplayName.IsEmpty() ? Profile.Id : Profile.DisplayName;
	}

	FString OptionLabel(const FKismetAIProviderProfile& Profile)
	{
		if (!Profile.Option.IsEmpty()) return Profile.Option;
		return Profile.DisplayName.IsEmpty() ? Profile.Id : Profile.DisplayName;
	}

	bool IsSignedIn(const FKismetAIProviderProfile& Profile)
	{
		return Profile.SignIn != EKismetAISignInFlow::None && FKismetAISignInStore::Get().Has(Profile.Id);
	}

	bool HasEnvKey(const FKismetAIProviderProfile& Profile)
	{
		return !Profile.KeySlot.IsEmpty() && !EnvValue(Profile.KeyEnvVar).IsEmpty();
	}

	bool HasStoredKey(const FKismetAIProviderProfile& Profile)
	{
		return !Profile.KeySlot.IsEmpty() && KismetAIKeyStore::HasProviderKey(Profile.KeySlot);
	}

	bool IsConnected(const FKismetAIProviderProfile& Profile)
	{
		return TakesUserKey(Profile) && (IsSignedIn(Profile) || HasEnvKey(Profile) || HasStoredKey(Profile));
	}

	// What a sign-in has shown so far. Static so a reopened window can show the
	// code again while the provider still waits for approval.
	struct FSignInView
	{
		FString UserCode;
		FString Url;
		double ExpiresAt = 0.0;   // FPlatformTime::Seconds; 0 = no expiry known
		bool bFinishing = false;
		FString Error;            // last failure, shown until the next attempt
	};

	TMap<FString, FSignInView>& SignInViews()
	{
		static TMap<FString, FSignInView> Views;
		return Views;
	}

	const FSignInView* FindView(const FString& ProviderId)
	{
		return SignInViews().Find(ProviderId);
	}

	bool HasCode(const FString& ProviderId)
	{
		const FSignInView* View = FindView(ProviderId);
		return View && !View->UserCode.IsEmpty();
	}

	// Allocated once and never freed: brushes must outlive every widget using them.
	const FSlateBrush* CardBrush()
	{
		static const FSlateRoundedBoxBrush* Brush = new FSlateRoundedBoxBrush(FStyleColors::Header, 4.f);
		return Brush;
	}

	const FSlateBrush* TagBrush()
	{
		static const FSlateRoundedBoxBrush* Brush = new FSlateRoundedBoxBrush(FStyleColors::Recessed, 8.f);
		return Brush;
	}

	FSlateColor ErrorColor() { return FSlateColor(FLinearColor(0.9f, 0.4f, 0.4f)); }
	FSlateColor SubscriptionColor() { return FSlateColor(FLinearColor(0.72f, 0.44f, 0.99f)); }

	TSharedRef<SWidget> MakeTag(const FString& Label)
	{
		const bool bSubscription = Label == TEXT("Subscription");
		return SNew(SBorder)
			.BorderImage(TagBrush())
			.Padding(FMargin(6.f, 1.f))
			[
				SNew(STextBlock)
				.Text(FText::FromString(Label))
				.Font(FCoreStyle::GetDefaultFontStyle("Regular", 8))
				.ColorAndOpacity(bSubscription ? SubscriptionColor() : FSlateColor::UseSubduedForeground())
			];
	}

	TSharedRef<SWidget> MakeSubdued(const FString& Text)
	{
		return SNew(STextBlock)
			.Text(FText::FromString(Text))
			.Font(FCoreStyle::GetDefaultFontStyle("Regular", 9))
			.ColorAndOpacity(FSlateColor::UseSubduedForeground())
			.AutoWrapText(true);
	}

	TSharedRef<SWidget> MakeCaption(const FString& Text)
	{
		return SNew(STextBlock)
			.Text(FText::FromString(Text))
			.Font(FCoreStyle::GetDefaultFontStyle("Bold", 8))
			.ColorAndOpacity(FSlateColor::UseSubduedForeground());
	}

	TSharedRef<SWidget> MakeStep(int32 Number, const FString& Title, const TSharedRef<SWidget>& Body)
	{
		return SNew(SHorizontalBox)
			+ SHorizontalBox::Slot()
			.AutoWidth()
			.Padding(0.f, 0.f, 8.f, 0.f)
			[
				SNew(SBox)
				.WidthOverride(16.f)
				[
					SNew(STextBlock)
					.Text(FText::AsNumber(Number))
					.Font(FCoreStyle::GetDefaultFontStyle("Bold", 11))
				]
			]
			+ SHorizontalBox::Slot()
			.FillWidth(1.f)
			[
				SNew(SVerticalBox)
				+ SVerticalBox::Slot()
				.AutoHeight()
				[
					SNew(STextBlock)
					.Text(FText::FromString(Title))
					.Font(FCoreStyle::GetDefaultFontStyle("Bold", 10))
				]
				+ SVerticalBox::Slot()
				.AutoHeight()
				.Padding(0.f, 3.f, 0.f, 0.f)
				[
					Body
				]
			];
	}

	// Kind tags a set of profiles offers, in a fixed order.
	TArray<FString> KindTags(bool bSubscription, bool bApiKey, bool bLocal)
	{
		TArray<FString> Tags;
		if (bSubscription) Tags.Add(TEXT("Subscription"));
		if (bApiKey) Tags.Add(TEXT("API key"));
		if (bLocal) Tags.Add(TEXT("Local"));
		return Tags;
	}
}

FOnKismetAIConnectionChanged& SKismetAISettingsDialog::OnConnectionChanged()
{
	static FOnKismetAIConnectionChanged Delegate;
	return Delegate;
}

TArray<FString> SKismetAISettingsDialog::GetKeyProviderIds()
{
	TArray<FString> Ids;
	for (const FKismetAIProviderProfile& Profile : FKismetAIProviderRegistry::Get().GetProfiles())
	{
		if (TakesUserKey(Profile))
		{
			Ids.Add(Profile.Id);
		}
	}
	return Ids;
}

TArray<FString> SKismetAISettingsDialog::GetVendorNames()
{
	TArray<FString> Names;
	for (const FKismetAIProviderProfile& Profile : FKismetAIProviderRegistry::Get().GetProfiles())
	{
		if (IsListed(Profile))
		{
			Names.AddUnique(VendorOf(Profile));
		}
	}
	return Names;
}

void SKismetAISettingsDialog::Construct(const FArguments& InArgs)
{
	for (const FKismetAIProviderProfile& Profile : FKismetAIProviderRegistry::Get().GetProfiles())
	{
		if (!IsListed(Profile))
		{
			continue;
		}
		const FString Name = VendorOf(Profile);
		FVendor* Vendor = Vendors.FindByPredicate([&Name](const FVendor& V) { return V.Name == Name; });
		if (!Vendor)
		{
			Vendor = &Vendors.AddDefaulted_GetRef();
			Vendor->Name = Name;
		}
		Vendor->ProfileIds.Add(Profile.Id);
		Vendor->bSubscription |= Profile.bPlan;
		Vendor->bApiKey |= !Profile.KeySlot.IsEmpty() && !Profile.bPlan && !Profile.bLocal;
		Vendor->bLocal |= Profile.bLocal;

		// A sign-in still waiting for approval from an earlier window stays in front.
		if (Profile.SignIn != EKismetAISignInFlow::None && KismetAISignIn::IsInProgress(Profile.Id))
		{
			ExpandedVendor = Name;
			ChosenProfile.Add(Name, Profile.Id);
		}
	}

	TSharedRef<SHorizontalBox> FilterRow = SNew(SHorizontalBox);
	const EKindFilter Filters[] = { EKindFilter::All, EKindFilter::Subscription, EKindFilter::ApiKey, EKindFilter::Local };
	const TCHAR* FilterLabels[] = { TEXT("All"), TEXT("Subscription"), TEXT("API key"), TEXT("Local") };
	for (int32 Index = 0; Index < UE_ARRAY_COUNT(Filters); ++Index)
	{
		FilterRow->AddSlot()
			.AutoWidth()
			.Padding(0.f, 0.f, 4.f, 0.f)
			[
				BuildFilterButton(Filters[Index], FilterLabels[Index])
			];
	}

	ChildSlot
	[
		SNew(SBorder)
		.BorderImage(FAppStyle::Get().GetBrush("ToolPanel.GroupBorder"))
		.Padding(FMargin(14.f))
		[
			SNew(SVerticalBox)

			+ SVerticalBox::Slot()
			.AutoHeight()
			.Padding(0.f, 0.f, 0.f, 2.f)
			[
				SNew(STextBlock)
				.Text(FText::FromString(TEXT("Models and accounts")))
				.Font(FCoreStyle::GetDefaultFontStyle("Bold", 12))
			]
			+ SVerticalBox::Slot()
			.AutoHeight()
			.Padding(0.f, 0.f, 0.f, 8.f)
			[
				MakeSubdued(TEXT("Connect what you already pay for. Keys and sign-ins are stored encrypted on this machine and never sent to Kismet."))
			]
			+ SVerticalBox::Slot()
			.AutoHeight()
			.Padding(0.f, 0.f, 0.f, 6.f)
			[
				SNew(SSeparator)
			]

			+ SVerticalBox::Slot()
			.FillHeight(1.f)
			[
				SAssignNew(ScrollBox, SScrollBox)
				+ SScrollBox::Slot()
				.Padding(0.f, 0.f, 6.f, 0.f)
				[
					SNew(SVerticalBox)

					+ SVerticalBox::Slot()
					.AutoHeight()
					.Padding(0.f, 4.f, 0.f, 6.f)
					[
						MakeCaption(TEXT("CONNECTED"))
					]
					+ SVerticalBox::Slot()
					.AutoHeight()
					[
						SAssignNew(ConnectedBox, SVerticalBox)
					]

					+ SVerticalBox::Slot()
					.AutoHeight()
					.Padding(0.f, 14.f, 0.f, 6.f)
					[
						MakeCaption(TEXT("ADD A PROVIDER"))
					]
					+ SVerticalBox::Slot()
					.AutoHeight()
					.Padding(0.f, 0.f, 0.f, 6.f)
					[
						SAssignNew(SearchBox, SSearchBox)
						.HintText(FText::FromString(TEXT("Search providers")))
						.OnTextChanged_Lambda([this](const FText& Text)
						{
							SearchText = Text.ToString().TrimStartAndEnd();
							RebuildLists();
						})
					]
					+ SVerticalBox::Slot()
					.AutoHeight()
					.Padding(0.f, 0.f, 0.f, 8.f)
					[
						FilterRow
					]
					+ SVerticalBox::Slot()
					.AutoHeight()
					[
						SAssignNew(VendorBox, SVerticalBox)
					]
				]
			]

			+ SVerticalBox::Slot()
			.AutoHeight()
			.Padding(0.f, 10.f, 0.f, 0.f)
			.HAlign(HAlign_Right)
			[
				SNew(SButton)
				.Text(FText::FromString(TEXT("Close")))
				.OnClicked_Lambda([this]() -> FReply
				{
					CloseHostingWindow();
					return FReply::Handled();
				})
			]
		]
	];

	// The sign-in countdown is a bound attribute; this keeps the window
	// repainting once a second while it sits idle.
	RegisterActiveTimer(1.f, FWidgetActiveTimerDelegate::CreateLambda([](double, float)
	{
		return EActiveTimerReturnType::Continue;
	}));

	RebuildLists();
}

TSharedRef<SWidget> SKismetAISettingsDialog::BuildFilterButton(EKindFilter InFilter, const FString& Label)
{
	return SNew(SCheckBox)
		.Style(&FAppStyle::Get().GetWidgetStyle<FCheckBoxStyle>("ToggleButtonCheckbox"))
		.IsChecked_Lambda([this, InFilter]()
		{
			return Filter == InFilter ? ECheckBoxState::Checked : ECheckBoxState::Unchecked;
		})
		.OnCheckStateChanged_Lambda([this, InFilter](ECheckBoxState)
		{
			// One filter is always active, so pressing the active one keeps it.
			Filter = InFilter;
			RebuildLists();
		})
		[
			SNew(SBox)
			.Padding(FMargin(8.f, 2.f))
			[
				SNew(STextBlock)
				.Text(FText::FromString(Label))
				.Font(FCoreStyle::GetDefaultFontStyle("Regular", 9))
			]
		];
}

bool SKismetAISettingsDialog::VendorPassesFilters(const FVendor& Vendor) const
{
	switch (Filter)
	{
	case EKindFilter::Subscription: if (!Vendor.bSubscription) return false; break;
	case EKindFilter::ApiKey:       if (!Vendor.bApiKey) return false; break;
	case EKindFilter::Local:        if (!Vendor.bLocal) return false; break;
	default: break;
	}
	if (SearchText.IsEmpty() || Vendor.Name.Contains(SearchText))
	{
		return true;
	}
	for (const FString& Id : Vendor.ProfileIds)
	{
		if (const FKismetAIProviderProfile* Profile = FKismetAIProviderRegistry::Get().Find(Id))
		{
			if (Profile->Option.Contains(SearchText) || Profile->DisplayName.Contains(SearchText))
			{
				return true;
			}
		}
	}
	return false;
}

TArray<FString> SKismetAISettingsDialog::UnconnectedProfiles(const FVendor& Vendor) const
{
	TArray<FString> Ids;
	for (const FString& Id : Vendor.ProfileIds)
	{
		const FKismetAIProviderProfile* Profile = FKismetAIProviderRegistry::Get().Find(Id);
		if (Profile && !IsConnected(*Profile))
		{
			Ids.Add(Id);
		}
	}
	return Ids;
}

const SKismetAISettingsDialog::FVendor* SKismetAISettingsDialog::FindVendorOf(const FString& ProviderId) const
{
	return Vendors.FindByPredicate([&ProviderId](const FVendor& V) { return V.ProfileIds.Contains(ProviderId); });
}

void SKismetAISettingsDialog::ToggleVendor(const FString& VendorName)
{
	ExpandedVendor = ExpandedVendor == VendorName ? FString() : VendorName;
	RebuildLists();
}

void SKismetAISettingsDialog::RebuildLists()
{
	if (!ConnectedBox.IsValid() || !VendorBox.IsValid())
	{
		return;
	}
	CardWidgets.Reset();
	VendorWidgets.Reset();
	KeyInputs.Reset();
	DomainInputs.Reset();

	ConnectedBox->ClearChildren();
	bool bAnyConnected = false;
	for (const FKismetAIProviderProfile& Profile : FKismetAIProviderRegistry::Get().GetProfiles())
	{
		if (Profile.bLocal || !IsConnected(Profile))
		{
			continue;
		}
		bAnyConnected = true;
		ConnectedBox->AddSlot()
			.AutoHeight()
			.Padding(0.f, 0.f, 0.f, 6.f)
			[
				BuildConnectedCard(Profile)
			];
	}
	if (!bAnyConnected)
	{
		ConnectedBox->AddSlot()
			.AutoHeight()
			[
				MakeSubdued(TEXT("Nothing connected yet. Pick a provider below."))
			];
	}

	VendorBox->ClearChildren();
	for (const FVendor& Vendor : Vendors)
	{
		// A vendor whose every profile is connected lives only in Connected.
		if (UnconnectedProfiles(Vendor).Num() == 0 || !VendorPassesFilters(Vendor))
		{
			continue;
		}
		VendorBox->AddSlot()
			.AutoHeight()
			.Padding(0.f, 0.f, 0.f, 6.f)
			[
				BuildVendorRow(Vendor)
			];
	}
}

TSharedRef<SWidget> SKismetAISettingsDialog::BuildConnectedCard(const FKismetAIProviderProfile& Profile)
{
	const FString Id = Profile.Id;

	// A sign-in is the credential in use while it lasts, then the environment
	// variable, which wins over the stored key at request time.
	FString Status;
	if (IsSignedIn(Profile))
	{
		Status = TEXT("Signed in. Usage counts against your plan.");
	}
	else if (HasEnvKey(Profile))
	{
		Status = FString::Printf(TEXT("Key from %s."), *Profile.KeyEnvVar);
	}
	else if (Profile.bPlan)
	{
		Status = TEXT("Plan key saved. Usage counts against your plan.");
	}
	else
	{
		Status = TEXT("API key saved. Pay per use.");
	}

	TSharedRef<SHorizontalBox> NameRow = SNew(SHorizontalBox)
		+ SHorizontalBox::Slot()
		.AutoWidth()
		.VAlign(VAlign_Center)
		[
			SNew(STextBlock)
			.Text(FText::FromString(VendorOf(Profile)))
			.Font(FCoreStyle::GetDefaultFontStyle("Bold", 10))
		];
	if (!Profile.Option.IsEmpty())
	{
		NameRow->AddSlot()
			.AutoWidth()
			.VAlign(VAlign_Center)
			.Padding(6.f, 0.f, 0.f, 0.f)
			[
				SNew(STextBlock)
				.Text(FText::FromString(Profile.Option))
				.Font(FCoreStyle::GetDefaultFontStyle("Regular", 9))
				.ColorAndOpacity(FSlateColor::UseSubduedForeground())
			];
	}
	for (const FString& KindTag : KindTags(Profile.bPlan, !Profile.KeySlot.IsEmpty() && !Profile.bPlan, false))
	{
		NameRow->AddSlot()
			.AutoWidth()
			.VAlign(VAlign_Center)
			.Padding(6.f, 0.f, 0.f, 0.f)
			[
				MakeTag(KindTag)
			];
	}

	TSharedRef<SVerticalBox> Content = SNew(SVerticalBox)
		+ SVerticalBox::Slot()
		.AutoHeight()
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot()
			.FillWidth(1.f)
			.VAlign(VAlign_Center)
			[
				SNew(SVerticalBox)
				+ SVerticalBox::Slot()
				.AutoHeight()
				[
					NameRow
				]
				+ SVerticalBox::Slot()
				.AutoHeight()
				.Padding(0.f, 2.f, 0.f, 0.f)
				[
					MakeSubdued(Status)
				]
				// What the connection test found, when it was not a plain success.
				+ SVerticalBox::Slot()
				.AutoHeight()
				.Padding(0.f, 2.f, 0.f, 0.f)
				[
					SNew(STextBlock)
					.Font(FCoreStyle::GetDefaultFontStyle("Regular", 9))
					.AutoWrapText(true)
					.ColorAndOpacity_Lambda([Id]()
					{
						const FKismetAIModule::FConnectionTest* Test = FKismetAIModule::Get().FindConnectionTest(Id);
						return Test && !Test->bRunning && Test->Result.Blocks() ? ErrorColor() : FSlateColor::UseSubduedForeground();
					})
					.Text_Lambda([Id]()
					{
						const FKismetAIModule::FConnectionTest* Test = FKismetAIModule::Get().FindConnectionTest(Id);
						if (!Test) return FText::GetEmpty();
						return FText::FromString(Test->bRunning
							? FString::Printf(TEXT("Testing %s with a tiny tool call."), *Test->Model) : Test->Result.Message);
					})
					.Visibility_Lambda([Id]()
					{
						const FKismetAIModule::FConnectionTest* Test = FKismetAIModule::Get().FindConnectionTest(Id);
						return Test && (Test->bRunning || !Test->Result.Message.IsEmpty()) ? EVisibility::Visible : EVisibility::Collapsed;
					})
				]
			]
			+ SHorizontalBox::Slot()
			.AutoWidth()
			.VAlign(VAlign_Center)
			.Padding(8.f, 0.f)
			[
				SNew(STextBlock)
				.Font(FCoreStyle::GetDefaultFontStyle("Bold", 9))
				.Text_Lambda([Id]()
				{
					const FKismetAIModule::FConnectionTest* Test = FKismetAIModule::Get().FindConnectionTest(Id);
					return FText::FromString(!Test ? TEXT("Connected") : Test->bRunning ? TEXT("Testing")
						: Test->Result.Blocks() ? TEXT("Not working")
						: Test->Result.Status == EKismetAIProviderCheckStatus::Ok ? TEXT("Ready") : TEXT("Not confirmed"));
				})
				.ColorAndOpacity_Lambda([Id]() -> FSlateColor
				{
					const FKismetAIModule::FConnectionTest* Test = FKismetAIModule::Get().FindConnectionTest(Id);
					if (Test && !Test->bRunning && Test->Result.Blocks()) return ErrorColor();
					if (Test && (Test->bRunning || Test->Result.Status != EKismetAIProviderCheckStatus::Ok)) return FSlateColor::UseSubduedForeground();
					return FStyleColors::AccentGreen;
				})
			]
			+ SHorizontalBox::Slot()
			.AutoWidth()
			.VAlign(VAlign_Center)
			[
				SNew(SButton)
				.Text(FText::FromString(TEXT("Manage")))
				.OnClicked_Lambda([this, Id]()
				{
					ManageOpenId = ManageOpenId == Id ? FString() : Id;
					RebuildLists();
					return FReply::Handled();
				})
			]
		];

	if (ManageOpenId == Id)
	{
		Content->AddSlot()
			.AutoHeight()
			.Padding(0.f, 8.f, 0.f, 0.f)
			[
				BuildManageArea(Profile)
			];
	}

	TSharedRef<SWidget> Card = SNew(SBorder)
		.BorderImage(CardBrush())
		.Padding(FMargin(10.f, 8.f))
		[
			Content
		];
	CardWidgets.Add(Id, Card);
	return Card;
}

TSharedRef<SWidget> SKismetAISettingsDialog::BuildManageArea(const FKismetAIProviderProfile& Profile)
{
	const FString Id = Profile.Id;
	TSharedRef<SVerticalBox> Box = SNew(SVerticalBox);

	if (IsSignedIn(Profile))
	{
		Box->AddSlot()
			.AutoHeight()
			.Padding(0.f, 0.f, 0.f, 4.f)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				[
					SNew(SButton)
					.Text(FText::FromString(TEXT("Sign out")))
					.OnClicked_Lambda([this, Id]()
					{
						SignOut(Id);
						return FReply::Handled();
					})
				]
				+ SHorizontalBox::Slot()
				.FillWidth(1.f)
				.VAlign(VAlign_Center)
				.Padding(8.f, 0.f, 0.f, 0.f)
				[
					MakeSubdued(TEXT("Forgets the sign-in on this machine. Nothing is revoked at the provider."))
				]
			];
	}

	if (HasEnvKey(Profile))
	{
		Box->AddSlot()
			.AutoHeight()
			[
				MakeSubdued(FString::Printf(TEXT("The key comes from %s, which is set outside Kismet, so it cannot be removed here."),
					*Profile.KeyEnvVar))
			];
	}
	else if (HasStoredKey(Profile))
	{
		Box->AddSlot()
			.AutoHeight()
			[
				BuildKeyField(Profile, TEXT("Paste a new key"))
			];
		Box->AddSlot()
			.AutoHeight()
			.Padding(0.f, 4.f, 0.f, 0.f)
			.HAlign(HAlign_Left)
			[
				SNew(SButton)
				.Text(FText::FromString(TEXT("Remove key")))
				.OnClicked_Lambda([this, Id]() { return RemoveKey(Id); })
			];
	}
	return Box;
}

TSharedRef<SWidget> SKismetAISettingsDialog::BuildVendorRow(const FVendor& Vendor)
{
	const FString Name = Vendor.Name;
	const bool bAllLocal = Vendor.bLocal && !Vendor.bSubscription && !Vendor.bApiKey;
	const bool bExpanded = ExpandedVendor == Name;

	TSharedRef<SHorizontalBox> Header = SNew(SHorizontalBox)
		+ SHorizontalBox::Slot()
		.AutoWidth()
		.VAlign(VAlign_Center)
		[
			SNew(STextBlock)
			.Text(FText::FromString(Name))
			.Font(FCoreStyle::GetDefaultFontStyle("Bold", 10))
		];
	for (const FString& KindTag : KindTags(Vendor.bSubscription, Vendor.bApiKey, Vendor.bLocal))
	{
		Header->AddSlot()
			.AutoWidth()
			.VAlign(VAlign_Center)
			.Padding(6.f, 0.f, 0.f, 0.f)
			[
				MakeTag(KindTag)
			];
	}
	Header->AddSlot()
		.FillWidth(1.f)
		.HAlign(HAlign_Right)
		.VAlign(VAlign_Center)
		[
			SNew(SButton)
			.Text(FText::FromString(bAllLocal ? TEXT("Set up") : TEXT("Connect")))
			.OnClicked_Lambda([this, Name]()
			{
				ToggleVendor(Name);
				return FReply::Handled();
			})
		];

	TSharedRef<SVerticalBox> Content = SNew(SVerticalBox)
		+ SVerticalBox::Slot()
		.AutoHeight()
		[
			Header
		];

	if (bExpanded)
	{
		const TArray<FString> Choices = UnconnectedProfiles(Vendor);
		FString* Chosen = ChosenProfile.Find(Name);
		if (!Chosen || !Choices.Contains(*Chosen))
		{
			Chosen = &ChosenProfile.Add(Name, Choices[0]);
		}
		const FString ChosenId = *Chosen;

		if (Choices.Num() > 1)
		{
			Content->AddSlot()
				.AutoHeight()
				.Padding(0.f, 8.f, 0.f, 2.f)
				[
					MakeSubdued(TEXT("Which one do you have?"))
				];
			for (const FString& ChoiceId : Choices)
			{
				const FKismetAIProviderProfile* Choice = FKismetAIProviderRegistry::Get().Find(ChoiceId);
				if (!Choice)
				{
					continue;
				}
				Content->AddSlot()
					.AutoHeight()
					.Padding(0.f, 1.f)
					[
						SNew(SCheckBox)
						.Style(&FAppStyle::Get().GetWidgetStyle<FCheckBoxStyle>("RadioButton"))
						.IsChecked_Lambda([this, Name, ChoiceId]()
						{
							const FString* Current = ChosenProfile.Find(Name);
							return Current && *Current == ChoiceId ? ECheckBoxState::Checked : ECheckBoxState::Unchecked;
						})
						.OnCheckStateChanged_Lambda([this, Name, ChoiceId](ECheckBoxState)
						{
							ChosenProfile.Add(Name, ChoiceId);
							RebuildLists();
						})
						[
							SNew(STextBlock)
							.Text(FText::FromString(OptionLabel(*Choice)))
							.Font(FCoreStyle::GetDefaultFontStyle("Regular", 9))
						]
					];
			}
		}

		if (const FKismetAIProviderProfile* Profile = FKismetAIProviderRegistry::Get().Find(ChosenId))
		{
			Content->AddSlot()
				.AutoHeight()
				.Padding(0.f, 8.f, 0.f, 0.f)
				[
					BuildConnectControls(Vendor, *Profile)
				];
		}
	}

	TSharedRef<SWidget> Row = SNew(SBorder)
		.BorderImage(CardBrush())
		.Padding(FMargin(10.f, 8.f))
		[
			Content
		];
	VendorWidgets.Add(Name, Row);
	return Row;
}

TSharedRef<SWidget> SKismetAISettingsDialog::BuildConnectControls(const FVendor& Vendor, const FKismetAIProviderProfile& Profile)
{
	TSharedRef<SVerticalBox> Box = SNew(SVerticalBox);

	if (Profile.bLocal)
	{
		Box->AddSlot()
			.AutoHeight()
			[
				MakeSubdued(FString::Printf(TEXT("No key needed. Start %s and its models appear in the model menu."), *Vendor.Name))
			];
		return Box;
	}

	// A plan's own limits sit next to where it is connected, so they are read first.
	if (!Profile.PlanNotice.IsEmpty())
	{
		Box->AddSlot()
			.AutoHeight()
			.Padding(0.f, 0.f, 0.f, 6.f)
			[
				MakeSubdued(Profile.PlanNotice)
			];
	}

	const bool bSignIn = Profile.SignIn != EKismetAISignInFlow::None;
	if (bSignIn)
	{
		Box->AddSlot()
			.AutoHeight()
			[
				BuildSignInFlow(Profile)
			];
	}

	if (!Profile.KeySlot.IsEmpty())
	{
		if (bSignIn)
		{
			Box->AddSlot()
				.AutoHeight()
				.Padding(0.f, 8.f, 0.f, 4.f)
				[
					MakeSubdued(TEXT("or paste the plan's key"))
				];
		}

		const FString Base = Profile.bPlan ? TEXT("Paste your plan key") : TEXT("Paste your key");
		const FString Hint = Profile.KeyEnvVar.IsEmpty()
			? Base
			: FString::Printf(TEXT("%s (or set %s)"), *Base, *Profile.KeyEnvVar);
		Box->AddSlot()
			.AutoHeight()
			[
				BuildKeyField(Profile, Hint)
			];
		Box->AddSlot()
			.AutoHeight()
			.Padding(0.f, 4.f, 0.f, 0.f)
			[
				MakeSubdued(Profile.bPlan
					? TEXT("Saving runs a tiny test. It counts against your plan.")
					: TEXT("Saving runs a tiny test. It usually costs less than a cent."))
			];

		if (!Profile.KeyUrl.IsEmpty())
		{
			const FString Url = Profile.KeyUrl;
			Box->AddSlot()
				.AutoHeight()
				.Padding(0.f, 4.f, 0.f, 0.f)
				.HAlign(HAlign_Left)
				[
					SNew(SHyperlink)
					.Text(FText::FromString(TEXT("Get a key")))
					.ToolTipText(FText::FromString(Url))
					.OnNavigate_Lambda([Url]() { FPlatformProcess::LaunchURL(*Url, nullptr, nullptr); })
				];
		}
	}

	// The custom endpoints have no address until the user gives one.
	if (Profile.bCustomModels && Profile.BaseUrl.IsEmpty())
	{
		Box->AddSlot()
			.AutoHeight()
			.Padding(0.f, 6.f, 0.f, 0.f)
			[
				MakeSubdued(FString::Printf(TEXT("Set its address in the panel with /provider %s <model> <url>."), *Profile.Id))
			];
	}
	return Box;
}

TSharedRef<SWidget> SKismetAISettingsDialog::BuildKeyField(const FKismetAIProviderProfile& Profile, const FString& Hint)
{
	const FString Id = Profile.Id;
	TSharedPtr<SEditableTextBox> Input;

	TSharedRef<SWidget> Widget = SNew(SVerticalBox)
		+ SVerticalBox::Slot()
		.AutoHeight()
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot()
			.FillWidth(1.f)
			.VAlign(VAlign_Center)
			[
				SAssignNew(Input, SEditableTextBox)
				.IsPassword(true)
				.HintText(FText::FromString(Hint))
				.OnTextCommitted_Lambda([this, Id](const FText&, ETextCommit::Type CommitType)
				{
					if (CommitType == ETextCommit::OnEnter)
					{
						SaveKey(Id);
					}
				})
			]
			+ SHorizontalBox::Slot()
			.AutoWidth()
			.Padding(6.f, 0.f, 0.f, 0.f)
			[
				SNew(SButton)
				.Text(FText::FromString(TEXT("Save")))
				.OnClicked_Lambda([this, Id]() { return SaveKey(Id); })
			]
		]
		+ SVerticalBox::Slot()
		.AutoHeight()
		[
			SNew(STextBlock)
			.Font(FCoreStyle::GetDefaultFontStyle("Regular", 9))
			.ColorAndOpacity(ErrorColor())
			.Text_Lambda([this, Id]() { return FText::FromString(KeyErrors.FindRef(Id)); })
			.Visibility_Lambda([this, Id]() { return KeyErrors.Contains(Id) ? EVisibility::Visible : EVisibility::Collapsed; })
		];

	KeyInputs.Add(Id, Input);
	return Widget;
}

TSharedRef<SWidget> SKismetAISettingsDialog::BuildSignInFlow(const FKismetAIProviderProfile& Profile)
{
	const FString Id = Profile.Id;
	const auto WhenIdle = [Id]() { return KismetAISignIn::IsInProgress(Id) ? EVisibility::Collapsed : EVisibility::Visible; };
	const auto WhenBusy = [Id]() { return KismetAISignIn::IsInProgress(Id) ? EVisibility::Visible : EVisibility::Collapsed; };

	TSharedRef<SVerticalBox> Box = SNew(SVerticalBox);

	if (Profile.SignIn == EKismetAISignInFlow::GitHubCopilot)
	{
		TSharedPtr<SEditableTextBox> Domain;
		Box->AddSlot()
			.AutoHeight()
			.Padding(0.f, 0.f, 0.f, 4.f)
			[
				SAssignNew(Domain, SEditableTextBox)
				.HintText(FText::FromString(TEXT("GitHub Enterprise domain (blank for github.com)")))
				.Visibility_Lambda(WhenIdle)
			];
		DomainInputs.Add(Id, Domain);
	}

	Box->AddSlot()
		.AutoHeight()
		.HAlign(HAlign_Left)
		[
			SNew(SButton)
			.Text(FText::FromString(TEXT("Sign in")))
			.Visibility_Lambda(WhenIdle)
			.OnClicked_Lambda([this, Id]()
			{
				BeginSignIn(Id);
				return FReply::Handled();
			})
		];

	Box->AddSlot()
		.AutoHeight()
		.Padding(0.f, 4.f, 0.f, 0.f)
		[
			SNew(STextBlock)
			.Font(FCoreStyle::GetDefaultFontStyle("Regular", 9))
			.ColorAndOpacity(ErrorColor())
			.AutoWrapText(true)
			.Text_Lambda([Id]()
			{
				const FSignInView* View = FindView(Id);
				return FText::FromString(View ? View->Error : FString());
			})
			.Visibility_Lambda([Id]()
			{
				const FSignInView* View = FindView(Id);
				return !KismetAISignIn::IsInProgress(Id) && View && !View->Error.IsEmpty() ? EVisibility::Visible : EVisibility::Collapsed;
			})
		];

	// Before the code arrives, or when this window cannot know it (the
	// sign-in was started somewhere it was not recorded).
	Box->AddSlot()
		.AutoHeight()
		[
			SNew(STextBlock)
			.Font(FCoreStyle::GetDefaultFontStyle("Regular", 9))
			.ColorAndOpacity(FSlateColor::UseSubduedForeground())
			.AutoWrapText(true)
			.Text_Lambda([Id]()
			{
				return FText::FromString(FindView(Id)
					? TEXT("Contacting the sign-in server.")
					: TEXT("Waiting for approval. Press Cancel to start over."));
			})
			.Visibility_Lambda([Id]()
			{
				return KismetAISignIn::IsInProgress(Id) && !HasCode(Id) ? EVisibility::Visible : EVisibility::Collapsed;
			})
		];

	const TSharedRef<SWidget> OpenPage = SNew(SButton)
		.Text(FText::FromString(TEXT("Open page")))
		.OnClicked_Lambda([Id]()
		{
			if (const FSignInView* View = FindView(Id))
			{
				if (!View->Url.IsEmpty())
				{
					FPlatformProcess::LaunchURL(*View->Url, nullptr, nullptr);
				}
			}
			return FReply::Handled();
		});

	// The code is typed on the provider's page, so it is selectable and copyable.
	const TSharedRef<SWidget> CodeRow = SNew(SHorizontalBox)
		+ SHorizontalBox::Slot()
		.AutoWidth()
		.VAlign(VAlign_Center)
		[
			SNew(SBox)
			.MinDesiredWidth(180.f)
			[
				SNew(SEditableTextBox)
				.IsReadOnly(true)
				.Font(FCoreStyle::GetDefaultFontStyle("Bold", 18))
				.Text_Lambda([Id]()
				{
					const FSignInView* View = FindView(Id);
					return FText::FromString(View ? View->UserCode : FString());
				})
			]
		]
		+ SHorizontalBox::Slot()
		.AutoWidth()
		.VAlign(VAlign_Center)
		.Padding(6.f, 0.f, 0.f, 0.f)
		[
			SNew(SButton)
			.Text(FText::FromString(TEXT("Copy")))
			.OnClicked_Lambda([Id]()
			{
				if (const FSignInView* View = FindView(Id))
				{
					FPlatformApplicationMisc::ClipboardCopy(*View->UserCode);
				}
				return FReply::Handled();
			})
		];

	const TSharedRef<SWidget> ApproveStatus = SNew(STextBlock)
		.Font(FCoreStyle::GetDefaultFontStyle("Regular", 9))
		.ColorAndOpacity(FSlateColor::UseSubduedForeground())
		.AutoWrapText(true)
		.Text_Lambda([Id]()
		{
			const FSignInView* View = FindView(Id);
			if (!View)
			{
				return FText::GetEmpty();
			}
			if (View->bFinishing)
			{
				return FText::FromString(TEXT("Approved. Finishing."));
			}
			FString Text = TEXT("Waiting for approval.");
			if (View->ExpiresAt > 0.0)
			{
				const int32 Left = FMath::Max(0, FMath::CeilToInt32(View->ExpiresAt - FPlatformTime::Seconds()));
				Text += Left > 0
					? FString::Printf(TEXT(" The code expires in %d:%02d."), Left / 60, Left % 60)
					: FString(TEXT(" The code has expired. Press Cancel to start over."));
			}
			return FText::FromString(Text);
		});

	Box->AddSlot()
		.AutoHeight()
		[
			SNew(SVerticalBox)
			.Visibility_Lambda([Id]()
			{
				return KismetAISignIn::IsInProgress(Id) && HasCode(Id) ? EVisibility::Visible : EVisibility::Collapsed;
			})
			+ SVerticalBox::Slot()
			.AutoHeight()
			.Padding(0.f, 0.f, 0.f, 8.f)
			[
				MakeStep(1, TEXT("Open the sign-in page"), OpenPage)
			]
			+ SVerticalBox::Slot()
			.AutoHeight()
			.Padding(0.f, 0.f, 0.f, 8.f)
			[
				MakeStep(2, TEXT("Enter this code there"), CodeRow)
			]
			+ SVerticalBox::Slot()
			.AutoHeight()
			[
				MakeStep(3, TEXT("Approve in the browser"), ApproveStatus)
			]
		];

	Box->AddSlot()
		.AutoHeight()
		.Padding(0.f, 6.f, 0.f, 0.f)
		.HAlign(HAlign_Left)
		[
			SNew(SButton)
			.Text(FText::FromString(TEXT("Cancel")))
			.Visibility_Lambda(WhenBusy)
			.OnClicked_Lambda([Id]()
			{
				KismetAISignIn::Cancel(Id);
				SignInViews().Remove(Id);
				return FReply::Handled();
			})
		];

	return Box;
}

void SKismetAISettingsDialog::BeginSignIn(const FString& ProviderId)
{
	const FKismetAIProviderProfile* Profile = FKismetAIProviderRegistry::Get().Find(ProviderId);
	if (!Profile || Profile->SignIn == EKismetAISignInFlow::None)
	{
		return;
	}

	KismetAISignIn::FOptions Options;
	if (const TSharedPtr<SEditableTextBox> Domain = DomainInputs.FindRef(ProviderId))
	{
		Options.EnterpriseDomain = Domain->GetText().ToString();
	}

	// A fresh view, so the window reads "contacting" until the code arrives.
	SignInViews().Add(ProviderId, FSignInView());

	// The callback does not capture the widget: the window can close, or be
	// reopened as a new widget, while the provider waits for approval.
	const FString Id = ProviderId;
	KismetAISignIn::Begin(ProviderId, Profile->SignIn, Options, [Id](const KismetAISignIn::FProgress& Progress)
	{
		HandleSignInProgress(Id, Progress);
	});
}

void SKismetAISettingsDialog::HandleSignInProgress(const FString& ProviderId, const KismetAISignIn::FProgress& Progress)
{
	using EStage = KismetAISignIn::FProgress::EStage;
	switch (Progress.Stage)
	{
	case EStage::ShowCode:
	{
		FSignInView& View = SignInViews().FindOrAdd(ProviderId);
		View = FSignInView();
		View.UserCode = Progress.Device.UserCode;
		View.Url = Progress.Device.VerificationUrl;
		if (Progress.Device.ExpiresInSeconds > 0)
		{
			View.ExpiresAt = FPlatformTime::Seconds() + Progress.Device.ExpiresInSeconds;
		}
		if (!View.Url.IsEmpty())
		{
			FPlatformProcess::LaunchURL(*View.Url, nullptr, nullptr);
		}
		break;
	}
	case EStage::Finishing:
		SignInViews().FindOrAdd(ProviderId).bFinishing = true;
		break;
	case EStage::Done:
		SignInViews().Remove(ProviderId);
		// Before the widget check: the panel listens even when this window is closed.
		OnConnectionChanged().Broadcast(ProviderId, true);
		break;
	case EStage::Failed:
	{
		FSignInView& View = SignInViews().FindOrAdd(ProviderId);
		View = FSignInView();
		View.Error = Progress.Error.IsEmpty() ? FString(TEXT("Sign-in failed.")) : Progress.Error;
		break;
	}
	}

	// The other stages are drawn through bound attributes; only a new
	// connection changes which rows exist.
	const TSharedPtr<SKismetAISettingsDialog> Dialog = OpenDialog.Pin();
	if (Dialog.IsValid() && Progress.Stage == EStage::Done)
	{
		if (const FVendor* Vendor = Dialog->FindVendorOf(ProviderId))
		{
			if (Dialog->ExpandedVendor == Vendor->Name)
			{
				Dialog->ExpandedVendor.Reset();
			}
		}
		Dialog->RebuildLists();
	}
}

void SKismetAISettingsDialog::SignOut(const FString& ProviderId)
{
	const FKismetAIProviderProfile* Profile = FKismetAIProviderRegistry::Get().Find(ProviderId);
	if (!Profile)
	{
		return;
	}
	// Local only: this forgets the credential here and revokes nothing at the provider.
	FKismetAISignInStore::Get().Clear(ProviderId);
	const bool bStillConnected = IsConnected(*Profile);
	if (!bStillConnected)
	{
		ManageOpenId.Reset();
	}
	OnConnectionChanged().Broadcast(ProviderId, bStillConnected);
	RebuildLists();
}

FReply SKismetAISettingsDialog::SaveKey(const FString& ProviderId)
{
	const FKismetAIProviderProfile* Profile = FKismetAIProviderRegistry::Get().Find(ProviderId);
	const TSharedPtr<SEditableTextBox> Input = KeyInputs.FindRef(ProviderId);
	if (!Profile || Profile->KeySlot.IsEmpty() || !Input.IsValid())
	{
		return FReply::Handled();
	}

	FString Key = Input->GetText().ToString();
	Key.TrimStartAndEndInline();
	if (Key.IsEmpty())
	{
		return FReply::Handled();
	}

	if (!KismetAIKeyStore::SaveProviderKey(Profile->KeySlot, Key))
	{
		// Rows are not rebuilt here, so the pasted key stays for another try.
		KeyErrors.Add(ProviderId, TEXT("Could not save the key."));
		return FReply::Handled();
	}

	// An environment variable keeps precedence, as it does at startup.
	const FString Env = EnvValue(Profile->KeyEnvVar);
	FKismetAIAgentConfig Config = FKismetAIModule::Get().GetAgentConfig();
	KismetAIProviders::SetApiKey(Config, Profile->KeySlot, Env.IsEmpty() ? Key : Env);
	FKismetAIModule::Get().SetAgentConfig(Config);

	// Never keep the plaintext in the widget after a successful save.
	Input->SetText(FText::GetEmpty());
	KeyErrors.Remove(ProviderId);

	// The profile moves to Connected, so its row (if it was the one open) closes.
	if (const FVendor* Vendor = FindVendorOf(ProviderId))
	{
		if (ExpandedVendor == Vendor->Name && ChosenProfile.FindRef(Vendor->Name) == ProviderId)
		{
			ExpandedVendor.Reset();
		}
	}
	OnConnectionChanged().Broadcast(ProviderId, true);
	RebuildLists();
	return FReply::Handled();
}

FReply SKismetAISettingsDialog::RemoveKey(const FString& ProviderId)
{
	const FKismetAIProviderProfile* Profile = FKismetAIProviderRegistry::Get().Find(ProviderId);
	if (!Profile || Profile->KeySlot.IsEmpty())
	{
		return FReply::Handled();
	}
	KismetAIKeyStore::ClearProviderKey(Profile->KeySlot);

	// Revert the running config to the environment variable (empty if unset).
	FKismetAIAgentConfig Config = FKismetAIModule::Get().GetAgentConfig();
	KismetAIProviders::SetApiKey(Config, Profile->KeySlot, EnvValue(Profile->KeyEnvVar));
	FKismetAIModule::Get().SetAgentConfig(Config);

	KeyErrors.Remove(ProviderId);
	const bool bStillConnected = IsConnected(*Profile);
	if (!bStillConnected)
	{
		ManageOpenId.Reset();
	}
	OnConnectionChanged().Broadcast(ProviderId, bStillConnected);
	RebuildLists();
	return FReply::Handled();
}

void SKismetAISettingsDialog::FocusProvider(const FString& ProviderId)
{
	const FKismetAIProviderProfile* Profile = FKismetAIProviderRegistry::Get().Find(ProviderId);
	const FVendor* Vendor = FindVendorOf(ProviderId);
	if (!Profile || !Vendor)
	{
		return;
	}

	const bool bConnected = !Profile->bLocal && IsConnected(*Profile);
	if (!bConnected)
	{
		ExpandedVendor = Vendor->Name;
		ChosenProfile.Add(Vendor->Name, ProviderId);
		// A search or filter that hides the row would make the focus a no-op.
		Filter = EKindFilter::All;
		SearchText.Reset();
		if (SearchBox.IsValid())
		{
			SearchBox->SetText(FText::GetEmpty());
		}
	}
	RebuildLists();

	// New rows have no geometry until the next layout pass.
	const TWeakPtr<SKismetAISettingsDialog> WeakSelf = SharedThis(this);
	const FString Id = ProviderId;
	const FString VendorName = Vendor->Name;
	FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([WeakSelf, Id, VendorName, bConnected](float) -> bool
	{
		const TSharedPtr<SKismetAISettingsDialog> Self = WeakSelf.Pin();
		if (!Self.IsValid() || !Self->ScrollBox.IsValid())
		{
			return false;
		}
		const TSharedPtr<SWidget> Target = bConnected ? Self->CardWidgets.FindRef(Id) : Self->VendorWidgets.FindRef(VendorName);
		if (Target.IsValid())
		{
			Self->ScrollBox->ScrollDescendantIntoView(Target, /*InAnimateScroll=*/false, EDescendantScrollDestination::Center);
		}
		// A sign-in-only or local profile has no key field to focus.
		const TSharedPtr<SEditableTextBox> Input = Self->KeyInputs.FindRef(Id);
		if (!bConnected && Input.IsValid())
		{
			FSlateApplication::Get().SetKeyboardFocus(Input, EFocusCause::SetDirectly);
		}
		return false;
	}));
}

void SKismetAISettingsDialog::OpenAndSignIn(const FString& ProviderId)
{
	OpenAsWindow(ProviderId);
	const FKismetAIProviderProfile* Profile = FKismetAIProviderRegistry::Get().Find(ProviderId);
	const TSharedPtr<SKismetAISettingsDialog> Dialog = OpenDialog.Pin();
	if (Dialog.IsValid() && Profile && Profile->SignIn != EKismetAISignInFlow::None
		&& !IsSignedIn(*Profile) && !KismetAISignIn::IsInProgress(ProviderId))
	{
		Dialog->BeginSignIn(ProviderId);
	}
}

void SKismetAISettingsDialog::CloseHostingWindow()
{
	if (TSharedPtr<SWindow> Window = FSlateApplication::Get().FindWidgetWindow(AsShared()))
	{
		Window->RequestDestroyWindow();
	}
}

void SKismetAISettingsDialog::OpenAsWindow(const FString& FocusProviderId)
{
	// One window: a second request (the model menu's "Add key" after "API
	// keys", say) brings it forward and moves focus to the asked-for provider.
	TSharedPtr<SWindow> Existing = OpenWindow.Pin();
	TSharedPtr<SKismetAISettingsDialog> ExistingDialog = OpenDialog.Pin();
	if (Existing.IsValid() && ExistingDialog.IsValid())
	{
		Existing->BringToFront();
		if (!FocusProviderId.IsEmpty())
		{
			ExistingDialog->FocusProvider(FocusProviderId);
		}
		return;
	}

	TSharedRef<SWindow> Window = SNew(SWindow)
		.Title(FText::FromString(TEXT("Kismet Settings")))
		.ClientSize(FVector2D(560.f, 720.f))
		.SupportsMaximize(false)
		.SupportsMinimize(false)
		.SizingRule(ESizingRule::UserSized);

	TSharedRef<SKismetAISettingsDialog> Dialog = SNew(SKismetAISettingsDialog);
	Window->SetContent(Dialog);
	OpenWindow = Window;
	OpenDialog = Dialog;

	TSharedPtr<SWindow> ParentWindow;
	if (FSlateApplication::IsInitialized())
	{
		ParentWindow = FSlateApplication::Get().GetActiveTopLevelWindow();
	}

	if (ParentWindow.IsValid())
	{
		FSlateApplication::Get().AddWindowAsNativeChild(Window, ParentWindow.ToSharedRef());
	}
	else
	{
		FSlateApplication::Get().AddWindow(Window);
	}

	// FocusProvider scrolls on the next tick, after the window's first layout.
	if (!FocusProviderId.IsEmpty())
	{
		Dialog->FocusProvider(FocusProviderId);
	}
}
