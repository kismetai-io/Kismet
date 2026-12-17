// First run: connect a model, hear how its test went, make a first change.
import { test, expect } from '../support/panel.js';

const provider = (id, over = {}) => ({ id, display_name: id, needs_key: true, has_key: false, local: false, plan: false, active: false, ...over });
const MODELS = [
	{ alias: 'opus', model_id: 'claude-opus-5-5', display_name: 'Claude Opus 5.5', provider: 'anthropic', tool_calls: true },
	{ alias: 'codex', model_id: 'gpt-6-codex', display_name: 'GPT-6 Codex', provider: 'openai-codex', tool_calls: true, plan: true },
];
const LOCAL = [
	{ alias: 'gemma2:2b', model_id: 'gemma2:2b', display_name: 'gemma2:2b', provider: 'ollama', tool_calls: false, discovered: true },
	{ alias: 'qwen3', model_id: 'qwen3', display_name: 'qwen3', provider: 'ollama', tool_calls: true, discovered: true },
];
const providers = (over = {}) => JSON.stringify([
	provider('anthropic', { active: true, ...over.anthropic }),
	provider('openai'), provider('google'), provider('openrouter'),
	provider('openai-codex', { display_name: 'ChatGPT plan (Codex)', plan: true, sign_in: true, ...over.codex }),
	provider('github-copilot', { display_name: 'GitHub Copilot', plan: true, sign_in: true }),
	provider('ollama', { needs_key: false, local: true, ...over.ollama }),
]);

async function open(panel, { over, models = MODELS, responses = {} } = {}) {
	await panel.open({ responses: {
		getproviders: providers(over), getavailablemodels: JSON.stringify(models), getmodel: 'claude-opus-5-5', ...responses,
	} });
	await panel.initialState({ hasSession: false, hasApiKey: false, email: '' });
	await panel.editor('onProviderCheck', {});
}
const card = panel => panel.page.locator('#chat .intro-connect');

test('a new user is asked to connect a model, not to create an account', async ({ panel }) => {
	await open(panel);
	await expect(card(panel).getByRole('heading')).toHaveText('Connect a model');
	await expect(panel.page.locator('#login-prompt')).toBeHidden();
	await expect(panel.page.locator('#account-hint')).toBeHidden();
	await expect(panel.page.locator('.intro-starters')).toBeHidden();
	// Plans come before API keys, and the cost of the test is stated up front.
	await expect(card(panel).locator('.connect-option-name')).toHaveText(['ChatGPT', 'GitHub Copilot', 'Anthropic', 'OpenAI', 'Google', 'OpenRouter']);
	await expect(card(panel)).toContainText('less than a cent');
});

test('nothing to start is offered before the editor says which models are connected', async ({ panel }) => {
	// The editor binds the bridge after the page has run.
	await panel.open({ bridge: 'late', bridgeDelayMs: 800, waitForReady: false, responses: { getproviders: providers(), getavailablemodels: JSON.stringify(MODELS) } });
	await expect(panel.page.locator('.intro-screen')).toBeVisible();
	await expect(panel.page.locator('.intro-starters')).toBeHidden();
	await expect.poll(() => panel.callCount('notifyuiready')).toBe(1);
	await panel.initialState({ hasSession: false, hasApiKey: false, email: '' });
	await panel.editor('onProviderCheck', {});
	await expect(card(panel).getByRole('heading')).toHaveText('Connect a model');
	await expect(panel.page.locator('.intro-starters')).toBeHidden();
});

test('each choice goes to the right place', async ({ panel }) => {
	await open(panel);
	await card(panel).getByRole('button', { name: 'ChatGPT' }).click();
	expect(await panel.calls('startprovidersignin')).toEqual([['openai-codex']]);
	await card(panel).getByRole('button', { name: 'Anthropic' }).click();
	expect(await panel.calls('openapikeys')).toEqual([['anthropic']]);
});

test('a running local server is offered before API keys, and tested once picked', async ({ panel }) => {
	await open(panel, { models: [...MODELS, ...LOCAL], responses: { setprovider: 'qwen3' } });
	await expect(card(panel).locator('.connect-option-name')).toHaveText(['ChatGPT', 'GitHub Copilot', 'Ollama (local)', 'Anthropic', 'OpenAI', 'Google', 'OpenRouter']);
	await card(panel).getByRole('button', { name: 'Ollama (local)' }).click();
	// The first model without tool support is skipped.
	await expect.poll(() => panel.calls('setprovider')).toEqual([['ollama', 'qwen3', '']]);
	await expect.poll(() => panel.callCount('testconnection')).toBe(1);
});

test('a finished sign-in selects the model the editor tests', async ({ panel }) => {
	await open(panel, { responses: { setprovider: 'gpt-6-codex' } });
	await panel.respond('getproviders', providers({ codex: { has_key: true } }));
	await panel.editor('onProvidersChanged', 'openai-codex', true, 'gpt-6-codex');
	await expect.poll(() => panel.calls('setprovider')).toEqual([['openai-codex', 'gpt-6-codex', '']]);
	// The editor runs the test itself after a sign-in; the page must not pay twice.
	expect(await panel.callCount('testconnection')).toBe(0);
});

test('looking for local models says when there are none', async ({ panel }) => {
	await open(panel);
	await card(panel).getByRole('button', { name: 'Find local models' }).click();
	expect(await panel.callCount('refreshmodels')).toBe(1);
	await expect(card(panel).getByRole('status')).toContainText('Looking for Ollama');
	await expect(card(panel).getByRole('status')).toContainText('No local model', { timeout: 6000 });
});

test.describe('connection test', () => {
	const event = over => ({ provider: 'anthropic', model: 'claude-opus-5-5', ...over });
	const connected = { over: { anthropic: { has_key: true } } };

	test('shows progress, then success with the starters', async ({ panel }) => {
		await open(panel, connected);
		await panel.editor('onConnectionTest', event({ state: 'running' }));
		await expect(card(panel)).toContainText('Testing Anthropic');
		await panel.editor('onConnectionTest', event({ state: 'done', status: 'ok' }));
		await expect(card(panel)).toContainText('Anthropic works');
		// No account pitch before the first completed run.
		await expect(panel.page.locator('#account-hint')).toBeHidden();
		await expect(panel.page.locator('.intro-starters')).toBeVisible();
	});

	test('an empty account says so and links the billing page', async ({ panel }) => {
		await open(panel, connected);
		await panel.editor('onConnectionTest', event({ state: 'done', status: 'blocked', code: 'provider_no_credit',
			message: 'Your Anthropic account has no credit left.', action_url: 'https://billing.test/', action_label: 'Open Anthropic billing' }));
		await expect(card(panel)).toContainText('no credit left');
		await card(panel).getByRole('button', { name: 'Open Anthropic billing' }).click();
		expect(await panel.calls('openinbrowser')).toEqual([['https://billing.test/']]);
		await card(panel).getByRole('button', { name: 'Test again' }).click();
		expect(await panel.callCount('testconnection')).toBe(1);
	});

	test('provider text is shown as text', async ({ panel }) => {
		await open(panel, connected);
		await panel.editor('onConnectionTest', event({ state: 'done', status: 'warning', message: 'failed: <img src=x onerror=alert(1)>' }));
		await expect(card(panel)).toContainText('<img src=x');
		expect(await card(panel).locator('img').count()).toBe(0);
	});
});

test('the demo is sent on click and its Blueprint opens when the run ends', async ({ panel }) => {
	await open(panel, { over: { anthropic: { has_key: true } }, responses: { hasapikey: true, openasset: true } });
	await panel.page.getByRole('button', { name: 'Build a demo Blueprint' }).click();
	await expect.poll(() => panel.callCount('sendmessagewithrefs')).toBe(1);
	expect((await panel.calls('sendmessagewithrefs'))[0][0]).toContain('/Game/KismetDemo/BP_KismetDemo');
	await panel.editor('onAgentStarted');
	await panel.emit('done', { status: 'completed' });
	expect(await panel.callCount('openasset')).toBe(0);
	await panel.editor('onAgentStopped', false);
	expect(await panel.calls('openasset')).toEqual([['/Game/KismetDemo/BP_KismetDemo']]);
	// Only the demo run opens it.
	await panel.editor('onAgentStarted');
	await panel.editor('onAgentStopped', false);
	expect(await panel.callCount('openasset')).toBe(1);
});

test.describe('account', () => {
	const nudge = over => JSON.stringify({ signedIn: false, accountAsked: false, completedRuns: 0, ...over });
	const finish = async (panel, type, data) => {
		await panel.editor('onAgentStarted');
		await panel.emit(type, data);
		await panel.editor('onAgentStopped', false);
	};

	test('is offered after the first completed run, once', async ({ panel }) => {
		await open(panel, { over: { anthropic: { has_key: true } }, responses: { getnudgestate: nudge() } });
		await finish(panel, 'done', { status: 'completed' });
		await expect(panel.page.locator('#kismet-nudge')).toContainText('Create a free Kismet account?');
		expect(await panel.callCount('markaccountwelcomeseen')).toBe(1);
		await panel.page.locator('#kismet-nudge').getByRole('button', { name: 'Sign in' }).click();
		await expect(panel.page.locator('#login-state-kismet')).toBeVisible();
	});

	test('is offered when the web view wraps the bridge answer', async ({ panel }) => {
		// What the macOS editor returns for a string UFUNCTION.
		await open(panel, { over: { anthropic: { has_key: true } }, responses: { getnudgestate: { ReturnValue: nudge() } } });
		await finish(panel, 'done', { status: 'completed' });
		await expect(panel.page.locator('#kismet-nudge')).toContainText('Create a free Kismet account?');
	});

	test('is not offered after a failed run', async ({ panel }) => {
		await open(panel, { over: { anthropic: { has_key: true } }, responses: { getnudgestate: nudge() } });
		await finish(panel, 'error', { message: 'no credit' });
		await panel.page.waitForTimeout(1800);
		await expect(panel.page.locator('#kismet-nudge')).toBeHidden();
	});
});
