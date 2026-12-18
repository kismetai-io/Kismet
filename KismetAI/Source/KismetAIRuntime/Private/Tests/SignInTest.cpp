// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#include "KismetAISignIn.h"
#include "KismetAIAgent.h"
#include "KismetAILLMProvider.h"
#include "KismetAIProviderProfile.h"

#include "Dom/JsonObject.h"
#include "Misc/AutomationTest.h"
#include "Misc/Base64.h"

#if WITH_DEV_AUTOMATION_TESTS

// Subscription sign-in: the request and response shapes of each flow, the
// credential store, and what a signed-in profile sends. No network: the flows
// are driven through their builders and parsers.

namespace
{
	constexpr auto SignInTestFlags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;
	const int64 Now = 1800000000;

	// A JWT whose payload is PayloadJson. Only the payload is ever read.
	FString MakeJwt(const FString& PayloadJson)
	{
		FString Payload = FBase64::Encode(PayloadJson);
		Payload = Payload.Replace(TEXT("+"), TEXT("-")).Replace(TEXT("/"), TEXT("_")).Replace(TEXT("="), TEXT(""));
		return TEXT("eyJhbGciOiJub25lIn0.") + Payload + TEXT(".sig");
	}

	// The editor loads this machine's real sign-ins at startup. A test that
	// reads the store starts from none and puts them back, in memory only.
	struct FScopedEmptyStore
	{
		TMap<FString, FKismetAISignInCredential> Saved;
		FScopedEmptyStore()
		{
			for (const FKismetAIProviderProfile& Each : FKismetAIProviderRegistry::Get().GetProfiles())
			{
				FKismetAISignInCredential Credential;
				if (FKismetAISignInStore::Get().Find(Each.Id, Credential))
				{
					Saved.Add(Each.Id, Credential);
					FKismetAISignInStore::Get().Clear(Each.Id, /*bPersist=*/false);
				}
			}
		}
		~FScopedEmptyStore()
		{
			for (const TPair<FString, FKismetAISignInCredential>& Each : Saved)
			{
				FKismetAISignInStore::Get().Set(Each.Key, Each.Value, /*bPersist=*/false);
			}
		}
	};

	// Removes a test credential when the test ends, pass or fail.
	struct FScopedSignIn
	{
		FString ProviderId;
		FScopedSignIn(const FString& InProviderId, const FKismetAISignInCredential& Credential) : ProviderId(InProviderId)
		{
			FKismetAISignInStore::Get().Set(ProviderId, Credential, /*bPersist=*/false);
		}
		~FScopedSignIn()
		{
			FKismetAISignInStore::Get().Clear(ProviderId, /*bPersist=*/false);
		}
	};

	const FKismetAIProviderProfile& Profile(FAutomationTestBase& Test, const TCHAR* Id)
	{
		const FKismetAIProviderProfile* Found = FKismetAIProviderRegistry::Get().Find(Id);
		Test.TestNotNull(FString::Printf(TEXT("profile %s exists"), Id), Found);
		static const FKismetAIProviderProfile Empty;
		return Found ? *Found : Empty;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSignIn_Profiles, "KismetAI.SignIn.Profiles", SignInTestFlags)
bool FSignIn_Profiles::RunTest(const FString& Parameters)
{
	const FScopedEmptyStore EmptyStore;
	struct FCase { const TCHAR* Id; EKismetAISignInFlow Flow; bool bAlsoTakesKey; };
	for (const FCase& Case : {
		FCase{ TEXT("kimi-coding"), EKismetAISignInFlow::KimiCoding, true },
		FCase{ TEXT("xai"), EKismetAISignInFlow::Xai, true },
		FCase{ TEXT("meta"), EKismetAISignInFlow::Meta, true },
		FCase{ TEXT("github-copilot"), EKismetAISignInFlow::GitHubCopilot, false },
		FCase{ TEXT("openai-codex"), EKismetAISignInFlow::OpenAICodex, false } })
	{
		const FKismetAIProviderProfile& P = Profile(*this, Case.Id);
		TestTrue(FString(Case.Id) + TEXT(": flow"), P.SignIn == Case.Flow);
		TestEqual(FString(Case.Id) + TEXT(": takes a key too"), !P.KeySlot.IsEmpty(), Case.bAlsoTakesKey);
		TestTrue(FString(Case.Id) + TEXT(": is a plan"), P.bPlan);
		TestFalse(FString(Case.Id) + TEXT(": says whose client the sign-in uses"), P.PlanNotice.IsEmpty());
		TestEqual(FString(Case.Id) + TEXT(": flow name round trip"), KismetAISignIn::FlowName(P.SignIn), FString(Case.Id));
	}
	TestTrue(TEXT("pay-per-use profiles have no sign-in"), Profile(*this, TEXT("openai")).SignIn == EKismetAISignInFlow::None);
	TestTrue(TEXT("Anthropic has no sign-in"), Profile(*this, TEXT("anthropic")).SignIn == EKismetAISignInFlow::None);

	FString Error;
	FKismetAIProviderRegistry Registry;
	TestFalse(TEXT("unknown sign_in"), Registry.LoadFromJson(TEXT(R"({"schema_version":1,"providers":[
		{"id":"a","protocol":"openai_chat","auth":"bearer","sign_in":"claude-ai"}]})"), Error));
	TestFalse(TEXT("a sign-in needs bearer auth"), Registry.LoadFromJson(TEXT(R"({"schema_version":1,"providers":[
		{"id":"a","protocol":"anthropic_messages","auth":"x-api-key","key_slot":"a","sign_in":"xai"}]})"), Error));
	TestTrue(TEXT("a sign-in-only profile needs no key slot"), Registry.LoadFromJson(TEXT(R"({"schema_version":1,"providers":[
		{"id":"a","protocol":"openai_chat","auth":"bearer","sign_in":"xai"}]})"), Error));
	TestFalse(TEXT("responses_path on another protocol"), Registry.LoadFromJson(TEXT(R"({"schema_version":1,"providers":[
		{"id":"a","protocol":"openai_chat","auth":"none","responses_path":"/x"}]})"), Error));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSignIn_CredentialRoundTrip, "KismetAI.SignIn.CredentialRoundTrip", SignInTestFlags)
bool FSignIn_CredentialRoundTrip::RunTest(const FString& Parameters)
{
	const FScopedEmptyStore EmptyStore;
	FKismetAISignInCredential In;
	In.Access = TEXT("access \"quoted\"");
	In.Refresh = TEXT("refresh");
	In.ExpiresAtUnix = 4102444800123;   // past 2^32, so a float would lose it
	In.Extra.Add(TEXT("account_id"), TEXT("acct-1"));

	FKismetAISignInCredential Out;
	TestTrue(TEXT("parses its own JSON"), FKismetAISignInCredential::FromJson(In.ToJson(), Out));
	TestEqual(TEXT("access"), Out.Access, In.Access);
	TestEqual(TEXT("refresh"), Out.Refresh, In.Refresh);
	TestTrue(TEXT("expiry survives exactly"), Out.ExpiresAtUnix == In.ExpiresAtUnix);
	TestEqual(TEXT("extra"), Out.Extra.FindRef(TEXT("account_id")), FString(TEXT("acct-1")));

	TestFalse(TEXT("garbage is refused"), FKismetAISignInCredential::FromJson(TEXT("not json"), Out));
	TestFalse(TEXT("no access token is not a credential"), FKismetAISignInCredential::FromJson(TEXT(R"({"refresh":"r"})"), Out));

	TestFalse(TEXT("not due well before expiry"), In.NeedsRefresh(In.ExpiresAtUnix - 3600, 600));
	TestTrue(TEXT("due inside the margin"), In.NeedsRefresh(In.ExpiresAtUnix - 300, 600));
	TestTrue(TEXT("expired at the deadline"), In.IsExpired(In.ExpiresAtUnix));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSignIn_Helpers, "KismetAI.SignIn.Helpers", SignInTestFlags)
bool FSignIn_Helpers::RunTest(const FString& Parameters)
{
	const FScopedEmptyStore EmptyStore;
	TestEqual(TEXT("bare host"), KismetAISignIn::NormalizeDomain(TEXT(" Company.GHE.com ")), FString(TEXT("company.ghe.com")));
	TestEqual(TEXT("URL"), KismetAISignIn::NormalizeDomain(TEXT("https://company.ghe.com/login?x=1")), FString(TEXT("company.ghe.com")));
	TestEqual(TEXT("blank"), KismetAISignIn::NormalizeDomain(TEXT("  ")), FString());
	TestEqual(TEXT("not a host"), KismetAISignIn::NormalizeDomain(TEXT("bad host!")), FString());
	TestEqual(TEXT("credentials in a URL do not become the host"),
		KismetAISignIn::NormalizeDomain(TEXT("https://github.com@evil.example/")), FString(TEXT("evil.example")));

	TestTrue(TEXT("https link"), KismetAISignIn::IsTrustedHttpUrl(TEXT("https://github.com/login/device")));
	TestFalse(TEXT("file link"), KismetAISignIn::IsTrustedHttpUrl(TEXT("file:///etc/passwd")));
	TestFalse(TEXT("javascript link"), KismetAISignIn::IsTrustedHttpUrl(TEXT("javascript:alert(1)")));
	TestFalse(TEXT("a link with a space"), KismetAISignIn::IsTrustedHttpUrl(TEXT("https://a.example/ --flag")));

	TestEqual(TEXT("Copilot endpoint from the token"),
		KismetAISignIn::CopilotBaseUrl(TEXT("tid=1;exp=2;proxy-ep=proxy.business.githubcopilot.com;st=x"), FString()),
		FString(TEXT("https://api.business.githubcopilot.com")));
	TestEqual(TEXT("Copilot enterprise fallback"),
		KismetAISignIn::CopilotBaseUrl(TEXT("tid=1"), TEXT("company.ghe.com")), FString(TEXT("https://copilot-api.company.ghe.com")));
	TestEqual(TEXT("Copilot public fallback"),
		KismetAISignIn::CopilotBaseUrl(TEXT("tid=1"), FString()), FString(TEXT("https://api.individual.githubcopilot.com")));

	const TSharedPtr<FJsonObject> Payload = KismetAISignIn::DecodeJwtPayload(MakeJwt(TEXT(R"({"sub":"u?~1"})")));
	TestTrue(TEXT("JWT payload decodes"), Payload.IsValid() && Payload->GetStringField(TEXT("sub")) == TEXT("u?~1"));
	TestFalse(TEXT("not a JWT"), KismetAISignIn::DecodeJwtPayload(TEXT("opaque-token")).IsValid());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSignIn_DeviceGrant, "KismetAI.SignIn.DeviceGrant", SignInTestFlags)
bool FSignIn_DeviceGrant::RunTest(const FString& Parameters)
{
	const FScopedEmptyStore EmptyStore;
	using namespace KismetAISignIn;
	const FOptions NoOptions;

	// Kimi: tokens arrive with the approval.
	{
		const FRequest Start = BuildStartRequest(EKismetAISignInFlow::KimiCoding, NoOptions);
		TestEqual(TEXT("kimi start URL"), Start.Url, FString(TEXT("https://auth.kimi.com/api/oauth/device_authorization")));
		TestEqual(TEXT("kimi start body"), Start.Body, FString(TEXT("client_id=17e5f671-d194-4dfb-9706-5516cb48c098")));

		FDeviceAuthorization Device;
		FString Error;
		TestTrue(TEXT("kimi start parses"), ParseStartResponse(EKismetAISignInFlow::KimiCoding, 200, TEXT(R"({
			"device_code":"dc","user_code":"ABCD-1234","verification_uri":"https://www.kimi.com/device",
			"verification_uri_complete":"https://www.kimi.com/device?code=ABCD-1234","interval":7,"expires_in":600})"), Device, Error));
		TestEqual(TEXT("kimi opens the link that carries the code"), Device.VerificationUrl, FString(TEXT("https://www.kimi.com/device?code=ABCD-1234")));
		TestEqual(TEXT("kimi interval"), Device.IntervalSeconds, 7);
		TestEqual(TEXT("kimi lifetime"), Device.ExpiresInSeconds, 600);

		const FRequest Poll = BuildPollRequest(EKismetAISignInFlow::KimiCoding, NoOptions, Device);
		TestEqual(TEXT("kimi poll URL"), Poll.Url, FString(TEXT("https://auth.kimi.com/api/oauth/token")));
		TestTrue(TEXT("kimi poll sends the device grant"), Poll.Body.Contains(TEXT("grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Adevice_code")));

		TestTrue(TEXT("pending"), ParsePollResponse(EKismetAISignInFlow::KimiCoding, 400, TEXT(R"({"error":"authorization_pending"})"), Now).Status == EPollStatus::Pending);
		const FPollResult Slow = ParsePollResponse(EKismetAISignInFlow::KimiCoding, 400, TEXT(R"({"error":"slow_down","interval":12})"), Now);
		TestTrue(TEXT("slow_down"), Slow.Status == EPollStatus::SlowDown && Slow.SlowDownIntervalSeconds == 12);
		TestTrue(TEXT("denied"), ParsePollResponse(EKismetAISignInFlow::KimiCoding, 400, TEXT(R"({"error":"access_denied"})"), Now).Status == EPollStatus::Failed);
		TestTrue(TEXT("expired"), ParsePollResponse(EKismetAISignInFlow::KimiCoding, 400, TEXT(R"({"error":"expired_token"})"), Now).Status == EPollStatus::Failed);
		TestTrue(TEXT("a server error stops the flow"), ParsePollResponse(EKismetAISignInFlow::KimiCoding, 503, TEXT("busy"), Now).Status == EPollStatus::Failed);

		const FPollResult Done = ParsePollResponse(EKismetAISignInFlow::KimiCoding, 200, TEXT(R"({"access_token":"at","refresh_token":"rt","expires_in":900})"), Now);
		TestTrue(TEXT("kimi complete"), Done.Status == EPollStatus::Complete);
		TestEqual(TEXT("kimi access"), Done.Credential.Access, FString(TEXT("at")));
		TestTrue(TEXT("kimi expiry"), Done.Credential.ExpiresAtUnix == Now + 900);
		TestTrue(TEXT("a token reply without a refresh token is refused"),
			ParsePollResponse(EKismetAISignInFlow::KimiCoding, 200, TEXT(R"({"access_token":"at","expires_in":900})"), Now).Status == EPollStatus::Failed);
		TestFalse(TEXT("kimi has no exchange step"), HasExchangeStep(EKismetAISignInFlow::KimiCoding));
	}

	// A link that is not a web address is never opened.
	{
		FDeviceAuthorization Device;
		FString Error;
		TestFalse(TEXT("untrusted verification link"), ParseStartResponse(EKismetAISignInFlow::Meta, 200, TEXT(R"({
			"device_code":"dc","user_code":"U","verification_uri":"file:///Applications/Calculator.app"})"), Device, Error));
		TestFalse(TEXT("refused start"), ParseStartResponse(EKismetAISignInFlow::Xai, 403, TEXT(R"({"error":"forbidden"})"), Device, Error));
		TestTrue(TEXT("the refusal names the status"), Error.Contains(TEXT("403")));
	}

	// xAI: identifies the client, keeps the old refresh token when none is sent.
	{
		const FRequest Start = BuildStartRequest(EKismetAISignInFlow::Xai, NoOptions);
		TestEqual(TEXT("xai start URL"), Start.Url, FString(TEXT("https://auth.x.ai/oauth2/device/code")));
		TestTrue(TEXT("xai names this client"), Start.Body.Contains(TEXT("referrer=kismet")));

		const FPollResult Done = ParsePollResponse(EKismetAISignInFlow::Xai, 200, TEXT(R"({"access_token":"at","refresh_token":"rt"})"), Now);
		TestTrue(TEXT("xai complete"), Done.Status == EPollStatus::Complete);
		TestTrue(TEXT("xai default lifetime less the margin"), Done.Credential.ExpiresAtUnix == Now + 3600 - 300);

		FKismetAISignInCredential Renewed;
		FString Error;
		bool bSignInAgain = false;
		TestTrue(TEXT("xai refresh without rotation"), ParseRefreshResponse(EKismetAISignInFlow::Xai, Done.Credential, 200,
			TEXT(R"({"access_token":"at2","expires_in":1200})"), Now, Renewed, Error, bSignInAgain));
		TestEqual(TEXT("xai keeps the refresh token"), Renewed.Refresh, FString(TEXT("rt")));
		TestEqual(TEXT("xai new access token"), Renewed.Access, FString(TEXT("at2")));
		TestFalse(TEXT("xai refused grant"), ParseRefreshResponse(EKismetAISignInFlow::Xai, Done.Credential, 400,
			TEXT(R"({"error":"invalid_grant"})"), Now, Renewed, Error, bSignInAgain));
		TestTrue(TEXT("a refused grant asks for a new sign-in"), bSignInAgain);
		TestFalse(TEXT("xai busy"), ParseRefreshResponse(EKismetAISignInFlow::Xai, Done.Credential, 503, TEXT("busy"), Now, Renewed, Error, bSignInAgain));
		TestFalse(TEXT("a busy server does not sign the user out"), bSignInAgain);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSignIn_ExchangeFlows, "KismetAI.SignIn.ExchangeFlows", SignInTestFlags)
bool FSignIn_ExchangeFlows::RunTest(const FString& Parameters)
{
	const FScopedEmptyStore EmptyStore;
	using namespace KismetAISignIn;
	FString Error;

	// Meta: the identity token buys a one-day API key and renews it the same way.
	{
		const FOptions NoOptions;
		const FPollResult Approved = ParsePollResponse(EKismetAISignInFlow::Meta, 200, TEXT(R"({"access_token":"identity"})"), Now);
		TestTrue(TEXT("meta approved"), Approved.Status == EPollStatus::Complete && Approved.Grant == TEXT("identity"));
		TestTrue(TEXT("meta has an exchange step"), HasExchangeStep(EKismetAISignInFlow::Meta));

		const FRequest Mint = BuildExchangeRequest(EKismetAISignInFlow::Meta, NoOptions, Approved);
		TestEqual(TEXT("meta mint URL"), Mint.Url, FString(TEXT("https://api.meta.ai/muse-code/key")));
		TestEqual(TEXT("meta mint auth"), Mint.Headers.FindRef(TEXT("Authorization")), FString(TEXT("Bearer identity")));

		FKismetAISignInCredential Credential;
		TestTrue(TEXT("meta key"), ParseExchangeResponse(EKismetAISignInFlow::Meta, NoOptions, Approved, 200, TEXT(R"({"api_key":"mk"})"), Now, Credential, Error));
		TestEqual(TEXT("meta sends the key"), Credential.Access, FString(TEXT("mk")));
		TestEqual(TEXT("meta renews with the identity token"), Credential.Refresh, FString(TEXT("identity")));
		TestTrue(TEXT("meta key lasts a day"), Credential.ExpiresAtUnix == Now + 86400);

		TestFalse(TEXT("meta without a key"), ParseExchangeResponse(EKismetAISignInFlow::Meta, NoOptions, Approved, 200,
			TEXT(R"({"action_url":"https://dev.meta.ai/setup"})"), Now, Credential, Error));
		TestTrue(TEXT("meta points at the setup page"), Error.Contains(TEXT("https://dev.meta.ai/setup")));

		FKismetAISignInCredential Renewed;
		bool bSignInAgain = false;
		TestEqual(TEXT("meta refresh is the mint"), BuildRefreshRequest(EKismetAISignInFlow::Meta, Credential).Url, Mint.Url);
		TestFalse(TEXT("meta ended session"), ParseRefreshResponse(EKismetAISignInFlow::Meta, Credential, 401, TEXT("{}"), Now, Renewed, Error, bSignInAgain));
		TestTrue(TEXT("meta ended session asks for a new sign-in"), bSignInAgain);
	}

	// Copilot: the GitHub token buys a short-lived Copilot token.
	{
		FOptions Enterprise;
		Enterprise.EnterpriseDomain = TEXT("https://company.ghe.com/");
		TestEqual(TEXT("copilot enterprise start URL"), BuildStartRequest(EKismetAISignInFlow::GitHubCopilot, Enterprise).Url,
			FString(TEXT("https://company.ghe.com/login/device/code")));
		TestEqual(TEXT("copilot public start URL"), BuildStartRequest(EKismetAISignInFlow::GitHubCopilot, FOptions()).Url,
			FString(TEXT("https://github.com/login/device/code")));

		FDeviceAuthorization Device;
		TestTrue(TEXT("copilot start parses"), ParseStartResponse(EKismetAISignInFlow::GitHubCopilot, 200, TEXT(R"({
			"device_code":"dc","user_code":"WXYZ-0000","verification_uri":"https://github.com/login/device","expires_in":900,"interval":5})"), Device, Error));

		// GitHub answers 200 while pending.
		TestTrue(TEXT("copilot pending"), ParsePollResponse(EKismetAISignInFlow::GitHubCopilot, 200, TEXT(R"({"error":"authorization_pending"})"), Now).Status == EPollStatus::Pending);
		const FPollResult Approved = ParsePollResponse(EKismetAISignInFlow::GitHubCopilot, 200, TEXT(R"({"access_token":"gho_x","token_type":"bearer"})"), Now);
		TestTrue(TEXT("copilot approved"), Approved.Status == EPollStatus::Complete && Approved.Grant == TEXT("gho_x"));

		const FRequest Token = BuildExchangeRequest(EKismetAISignInFlow::GitHubCopilot, Enterprise, Approved);
		TestEqual(TEXT("copilot token verb"), Token.Verb, FString(TEXT("GET")));
		TestEqual(TEXT("copilot token URL"), Token.Url, FString(TEXT("https://api.company.ghe.com/copilot_internal/v2/token")));

		FKismetAISignInCredential Credential;
		TestTrue(TEXT("copilot token"), ParseExchangeResponse(EKismetAISignInFlow::GitHubCopilot, Enterprise, Approved, 200,
			TEXT(R"({"token":"tid=1;proxy-ep=proxy.enterprise.githubcopilot.com","expires_at":1800001800})"), Now, Credential, Error));
		TestTrue(TEXT("copilot renews five minutes early"), Credential.ExpiresAtUnix == 1800001800 - 300);
		TestEqual(TEXT("copilot keeps the GitHub token to renew with"), Credential.Refresh, FString(TEXT("gho_x")));
		TestEqual(TEXT("copilot remembers the enterprise host"), Credential.Extra.FindRef(TEXT("enterprise_domain")), FString(TEXT("company.ghe.com")));
		TestEqual(TEXT("copilot refresh goes to the same host"), BuildRefreshRequest(EKismetAISignInFlow::GitHubCopilot, Credential).Url, Token.Url);
	}

	// Codex: approval yields a code, the code yields tokens, the token names the account.
	{
		const FOptions NoOptions;
		FDeviceAuthorization Device;
		TestTrue(TEXT("codex start parses a string interval"), ParseStartResponse(EKismetAISignInFlow::OpenAICodex, 200,
			TEXT(R"({"device_auth_id":"da","user_code":"CODE-9","interval":"5"})"), Device, Error));
		TestEqual(TEXT("codex verification page"), Device.VerificationUrl, FString(TEXT("https://auth.openai.com/codex/device")));
		TestEqual(TEXT("codex interval"), Device.IntervalSeconds, 5);
		FDeviceAuthorization Unused;
		TestFalse(TEXT("codex device sign-in switched off"), ParseStartResponse(EKismetAISignInFlow::OpenAICodex, 404, TEXT(""), Unused, Error));

		const FRequest Poll = BuildPollRequest(EKismetAISignInFlow::OpenAICodex, NoOptions, Device);
		TestEqual(TEXT("codex poll body"), Poll.Body, FString(TEXT(R"({"device_auth_id":"da","user_code":"CODE-9"})")));
		TestTrue(TEXT("codex 403 is pending"), ParsePollResponse(EKismetAISignInFlow::OpenAICodex, 403, TEXT(""), Now).Status == EPollStatus::Pending);
		TestTrue(TEXT("codex pending code"), ParsePollResponse(EKismetAISignInFlow::OpenAICodex, 400,
			TEXT(R"({"error":{"code":"deviceauth_authorization_pending"}})"), Now).Status == EPollStatus::Pending);
		TestTrue(TEXT("codex other error fails"), ParsePollResponse(EKismetAISignInFlow::OpenAICodex, 400, TEXT(R"({"error":"nope"})"), Now).Status == EPollStatus::Failed);

		const FPollResult Approved = ParsePollResponse(EKismetAISignInFlow::OpenAICodex, 200, TEXT(R"({"authorization_code":"ac","code_verifier":"cv"})"), Now);
		TestTrue(TEXT("codex approved"), Approved.Status == EPollStatus::Complete);
		const FRequest Exchange = BuildExchangeRequest(EKismetAISignInFlow::OpenAICodex, NoOptions, Approved);
		TestEqual(TEXT("codex token URL"), Exchange.Url, FString(TEXT("https://auth.openai.com/oauth/token")));
		TestTrue(TEXT("codex sends the verifier it was given"), Exchange.Body.Contains(TEXT("code_verifier=cv")) && Exchange.Body.Contains(TEXT("code=ac")));

		const FString Access = MakeJwt(TEXT(R"({"https://api.openai.com/auth":{"chatgpt_account_id":"acct-7"}})"));
		FKismetAISignInCredential Credential;
		TestTrue(TEXT("codex tokens"), ParseExchangeResponse(EKismetAISignInFlow::OpenAICodex, NoOptions, Approved, 200,
			FString::Printf(TEXT(R"({"access_token":"%s","refresh_token":"rt","expires_in":3600})"), *Access), Now, Credential, Error));
		TestEqual(TEXT("codex account id"), Credential.Extra.FindRef(TEXT("account_id")), FString(TEXT("acct-7")));
		TestFalse(TEXT("a token with no account is refused"), ParseExchangeResponse(EKismetAISignInFlow::OpenAICodex, NoOptions, Approved, 200,
			TEXT(R"({"access_token":"opaque","refresh_token":"rt","expires_in":3600})"), Now, Credential, Error));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSignIn_SignedInRequests, "KismetAI.SignIn.SignedInRequests", SignInTestFlags)
bool FSignIn_SignedInRequests::RunTest(const FString& Parameters)
{
	const FScopedEmptyStore EmptyStore;
	const auto ConfigFor = [](const TCHAR* Model, const TCHAR* ProviderId)
	{
		FKismetAIAgentConfig Cfg;
		Cfg.Model = Model;
		Cfg.ProviderId = ProviderId;
		Cfg.bProviderEnvironmentResolved = true;
		return Cfg;
	};

	// Codex: the plan's endpoint, the account header, no stored responses.
	{
		const FKismetAIProviderProfile& Codex = Profile(*this, TEXT("openai-codex"));
		FKismetAIAgentConfig Cfg = ConfigFor(TEXT("gpt-6.1-sol"), TEXT("openai-codex"));
		TestFalse(TEXT("signed out: not usable"), KismetAIProviders::HasUsableKey(Cfg, Codex));
		Cfg.OpenAIApiKey = TEXT("sk-oai");
		TestEqual(TEXT("an OpenAI API key never reaches the ChatGPT backend"), KismetAIProviders::GetApiKey(Cfg, Codex), FString());

		FKismetAISignInCredential Credential;
		Credential.Access = TEXT("chatgpt-access");
		Credential.Refresh = TEXT("rt");
		Credential.Extra.Add(TEXT("account_id"), TEXT("acct-7"));
		const FScopedSignIn SignedIn(TEXT("openai-codex"), Credential);

		TestTrue(TEXT("signed in: usable"), KismetAIProviders::HasUsableKey(Cfg, Codex));
		const TUniquePtr<ILLMProvider> Provider = MakeProviderForConfig(Cfg);
		TestEqual(TEXT("codex endpoint"), Provider->GetEndpointUrl(Cfg), FString(TEXT("https://chatgpt.com/backend-api/codex/responses")));
		const TArray<FString> Headers = KismetAIProviders::BuildAuthHeaders(Cfg, Codex);
		TestTrue(TEXT("bearer is the sign-in token"), Headers.Contains(TEXT("Authorization: Bearer chatgpt-access")));
		TestTrue(TEXT("account header"), Headers.Contains(TEXT("chatgpt-account-id: acct-7")));
		TestTrue(TEXT("originator"), Headers.Contains(TEXT("originator: kismet")));
		Cfg.PromptCacheKey = TEXT("session-1");
		TestTrue(TEXT("session header, for the prompt cache"),
			Provider->GetExtraCurlHeaders(Cfg, FLLMRequestShape()).Contains(TEXT("session-id: session-1")));

		TArray<TSharedPtr<FJsonValue>> Tools;
		FLLMRequestShape Shape;
		const TSharedPtr<FJsonObject> Body = Provider->BuildRequestBody(Cfg, TArray<FAgentMessage>(), Tools, TEXT("system"), Shape);
		bool bStore = true;
		TestTrue(TEXT("store is sent"), Body.IsValid() && Body->TryGetBoolField(TEXT("store"), bStore));
		TestFalse(TEXT("store is false"), bStore);
		TestTrue(TEXT("asks for encrypted reasoning"), Body.IsValid() && Body->HasField(TEXT("include")));

		// The public API profile is untouched by the plan's request shape.
		FKismetAIAgentConfig Api = ConfigFor(TEXT("gpt-6.1-sol"), TEXT("openai"));
		Api.OpenAIApiKey = TEXT("sk-oai");
		const TUniquePtr<ILLMProvider> ApiProvider = MakeProviderForConfig(Api);
		Api.PromptCacheKey = TEXT("session-1");
		TestFalse(TEXT("the public API is sent no session header"),
			ApiProvider->GetExtraCurlHeaders(Api, FLLMRequestShape()).Contains(TEXT("session-id: session-1")));
		TestEqual(TEXT("openai endpoint unchanged"), ApiProvider->GetEndpointUrl(Api), FString(TEXT("https://api.openai.com/v1/responses")));
		TestFalse(TEXT("openai body has no store field"),
			ApiProvider->BuildRequestBody(Api, TArray<FAgentMessage>(), Tools, TEXT("system"), Shape)->HasField(TEXT("store")));
		TestFalse(TEXT("openai sends no account header"),
			KismetAIProviders::BuildAuthHeaders(Api, Profile(*this, TEXT("openai"))).ContainsByPredicate(
				[](const FString& Header) { return Header.StartsWith(TEXT("chatgpt-account-id")); }));
	}
	TestFalse(TEXT("signing out makes it unusable again"),
		KismetAIProviders::HasUsableKey(ConfigFor(TEXT("gpt-6.1-sol"), TEXT("openai-codex")), Profile(*this, TEXT("openai-codex"))));

	// Copilot: endpoint from the token, a user override still wins.
	{
		const FKismetAIProviderProfile& Copilot = Profile(*this, TEXT("github-copilot"));
		FKismetAIAgentConfig Cfg = ConfigFor(TEXT("gpt-6.1-sol"), TEXT("github-copilot"));
		TestEqual(TEXT("signed out: default endpoint"), KismetAIProviders::GetBaseUrl(Cfg, Copilot), FString(TEXT("https://api.individual.githubcopilot.com")));

		FKismetAISignInCredential Credential;
		Credential.Access = TEXT("tid=1;proxy-ep=proxy.business.githubcopilot.com");
		Credential.Refresh = TEXT("gho_x");
		const FScopedSignIn SignedIn(TEXT("github-copilot"), Credential);
		TestEqual(TEXT("signed in: the account's endpoint"), MakeProviderForConfig(Cfg)->GetEndpointUrl(Cfg),
			FString(TEXT("https://api.business.githubcopilot.com/chat/completions")));
		TestTrue(TEXT("copilot client headers"), KismetAIProviders::BuildAuthHeaders(Cfg, Copilot).Contains(TEXT("Copilot-Integration-Id: vscode-chat")));
		Cfg.ProviderBaseUrls.Add(TEXT("github-copilot"), TEXT("http://127.0.0.1:9999"));
		TestEqual(TEXT("a user override wins"), KismetAIProviders::GetBaseUrl(Cfg, Copilot), FString(TEXT("http://127.0.0.1:9999")));
	}

	// Kimi: a sign-in is used ahead of the plan key, and adds nothing else.
	{
		const FKismetAIProviderProfile& Kimi = Profile(*this, TEXT("kimi-coding"));
		FKismetAIAgentConfig Cfg = ConfigFor(TEXT("k3.1-pro"), TEXT("kimi-coding"));
		KismetAIProviders::SetApiKey(Cfg, TEXT("kimi-coding"), TEXT("plan-key"));
		TestEqual(TEXT("signed out: the plan key"), KismetAIProviders::GetApiKey(Cfg, Kimi), FString(TEXT("plan-key")));
		FKismetAISignInCredential Credential;
		Credential.Access = TEXT("kimi-access");
		const FScopedSignIn SignedIn(TEXT("kimi-coding"), Credential);
		TestEqual(TEXT("signed in: the sign-in token"), KismetAIProviders::GetApiKey(Cfg, Kimi), FString(TEXT("kimi-access")));
		TestEqual(TEXT("kimi sends only the bearer"), KismetAIProviders::BuildAuthHeaders(Cfg, Kimi).Num(), 1);
		// Another profile never sees it.
		TestEqual(TEXT("moonshot is not signed in by kimi-coding"),
			KismetAIProviders::GetApiKey(Cfg, Profile(*this, TEXT("moonshot"))), FString());
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
