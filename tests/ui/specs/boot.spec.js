// Startup: the page must come up, tell the editor it is ready, and survive the
// bridge arriving late or never — the editor binds it asynchronously.
import { test, expect } from '../support/panel.js';

test('boots, shows the plugin version and tells the editor it is ready', async ({ panel }) => {
	await panel.open({ html: { version: '9.8.7' } });
	await expect(panel.page.locator('.intro-version')).toHaveText('9.8.7');
	expect(await panel.callCount('notifyuiready')).toBe(1);
	// The startup hydration the editor relies on.
	const names = (await panel.calls()).map(c => c.name);
	for (const name of ['loadtabstate', 'listsessions', 'getqueuejson', 'autocheckforupdate']) expect(names).toContain(name);
});

test('waits for a bridge that is bound after the page loads', async ({ panel }) => {
	await panel.open({ bridge: 'late', bridgeDelayMs: 600 });
	expect(await panel.callCount('notifyuiready')).toBe(1);
});

test('renders without a bridge and never reports ready', async ({ panel }) => {
	await panel.open({ bridge: 'absent' });
	await expect(panel.page.locator('.intro-screen')).toBeVisible();
	await panel.page.waitForTimeout(300);
	expect(await panel.page.evaluate(() => typeof window.ue)).toBe('undefined');
});

test('restores the saved tab layout from the editor', async ({ panel }) => {
	await panel.open({
		responses: {
			loadtabstate: JSON.stringify({ tabs: [{ id: 't1', sessionId: 's1', title: 'Door logic' }, { id: 't2', sessionId: 's2', title: 'Inventory' }], activeTabId: 't2' }),
			loadsession: '[]',
		},
	});
	await expect(panel.page.locator('#tab-bar')).toContainText('Door logic');
	await expect(panel.page.locator('#tab-bar')).toContainText('Inventory');
});

test('renders markdown in CEF, which lacks Array.prototype.at', async ({ panel }) => {
	// UE's embedded CEF rejects .at despite reporting Chromium 128; marked needs it.
	await panel.page.addInitScript(() => { delete Array.prototype.at; delete String.prototype.at; });
	await panel.open();
	await panel.emitAll([['text_start', {}], ['text_delta', { text: 'a **bold** word' }], ['text_end', {}]]);
	await expect(panel.page.locator('#chat .msg strong')).toHaveText('bold');
});

test.describe('sign-in and consent state', () => {
	test('a signed-in user with an unacknowledged telemetry notice sees it once', async ({ panel }) => {
		await panel.open();
		await panel.initialState({ hasSession: true, consentKnown: true, consented: false });
		const notice = panel.page.locator('#login-state-telemetry');
		await expect(notice).toBeVisible();
		await notice.getByRole('button').first().click();
		expect(await panel.callCount('accepttelemetryconsent')).toBe(1);
		await expect(notice).toBeHidden();
	});

	test('the share-sessions question offers two equal answers with nothing preselected', async ({ panel }) => {
		await panel.open();
		await panel.initialState({ askShareSessions: true });
		const question = panel.page.locator('#login-state-share');
		await expect(question).toBeVisible();
		const buttons = question.getByRole('button');
		await expect(buttons).toHaveText(['Share sessions', 'Not now']);
		const styles = await buttons.evaluateAll(els => els.map(el => {
			const s = getComputedStyle(el);
			return [s.backgroundColor, s.color, s.borderColor, s.fontWeight, s.fontSize].join('|');
		}));
		expect(styles[0]).toBe(styles[1]);
		await expect(question.locator('input')).toHaveCount(0);
		expect(await panel.callCount('setsharesessionschoice')).toBe(0);
	});

	test('sharing counts only once the editor confirms it was recorded', async ({ panel }) => {
		await panel.open();
		await panel.initialState({ askShareSessions: true });
		const question = panel.page.locator('#login-state-share');
		await question.getByRole('button', { name: 'Share sessions' }).click();
		expect(await panel.calls('setsharesessionschoice')).toEqual([['opt_in']]);
		await expect(question).toBeVisible();
		await expect(question.getByRole('button', { name: 'Share sessions' })).toBeDisabled();

		await panel.editor('onShareSessionsResult', false, 'opt_in');
		await expect(question).toBeVisible();
		await expect(panel.page.locator('#kismet-share-error')).toContainText('Could not save your choice');
		await expect(question.getByRole('button', { name: 'Share sessions' })).toBeEnabled();

		await question.getByRole('button', { name: 'Share sessions' }).click();
		await panel.editor('onShareSessionsResult', true, 'opt_in');
		await expect(question).toBeHidden();
		await expect(panel.page.locator('#input')).toBeVisible();
		// A late state push must not bring the question back.
		await panel.initialState({ askShareSessions: true });
		await expect(question).toBeHidden();
	});

	test('"Not now" closes the question at once, even if it cannot be recorded', async ({ panel }) => {
		await panel.open();
		await panel.initialState({ askShareSessions: true });
		const question = panel.page.locator('#login-state-share');
		await question.getByRole('button', { name: 'Not now' }).click();
		await expect(question).toBeHidden();
		expect(await panel.calls('setsharesessionschoice')).toEqual([['not_now']]);
		await panel.editor('onShareSessionsResult', false, 'not_now');
		await expect(question).toBeHidden();
		await expect(panel.page.locator('#input')).toBeVisible();
	});

	test('the share-sessions question waits behind the telemetry notice and is never shown unasked', async ({ panel }) => {
		await panel.open();
		await panel.initialState({ askShareSessions: false });
		await expect(panel.page.locator('#login-state-share')).toBeHidden();
		await panel.initialState({ hasSession: false, askShareSessions: true });
		await expect(panel.page.locator('#login-state-share')).toBeHidden();

		await panel.initialState({ consentKnown: true, consented: false, askShareSessions: true });
		await expect(panel.page.locator('#login-state-telemetry')).toBeVisible();
		await expect(panel.page.locator('#login-state-share')).toBeHidden();
		await panel.page.locator('#login-state-telemetry').getByRole('button').first().click();
		await expect(panel.page.locator('#login-state-share')).toBeVisible();
	});

	test('the More menu shows the sharing state only once the account has confirmed it', async ({ panel }) => {
		await panel.open();
		const item = panel.page.locator('#more-share');
		const shown = () => item.evaluate(el => el.style.display !== 'none');
		await panel.initialState({ shareSessionsState: '' });
		expect(await shown()).toBe(false);
		await panel.initialState({ shareSessionsState: 'off' });
		expect(await shown()).toBe(true);
		expect(await item.textContent()).toBe('Share sessions: Off');
		await panel.initialState({ shareSessionsState: 'on' });
		expect(await item.textContent()).toBe('Share sessions: On');
		await panel.initialState({ shareSessionsState: 'blocked' });
		expect(await item.textContent()).toBe('Share sessions: Off for this project');
		await panel.initialState({ hasSession: false, shareSessionsState: 'on' });
		expect(await shown()).toBe(false);
	});

	test('sharing can be turned on later from the menu, after the question was declined', async ({ panel }) => {
		await panel.open();
		await panel.initialState({ shareSessionsState: 'off' });
		const screen = panel.page.locator('#login-state-share');
		await expect(screen).toBeHidden();
		await panel.run('openShareSessions');
		await expect(screen).toBeVisible();
		await expect(screen.getByRole('heading')).toHaveText('Share your sessions with Kismet?');
		await expect(screen.getByRole('button')).toHaveText(['Share sessions', 'Not now']);

		// "Not now" here only closes: the question was settled long ago.
		await screen.getByRole('button', { name: 'Not now' }).click();
		await expect(screen).toBeHidden();
		expect(await panel.callCount('setsharesessionschoice')).toBe(0);

		await panel.run('openShareSessions');
		await screen.getByRole('button', { name: 'Share sessions' }).click();
		expect(await panel.calls('setsharesessionschoice')).toEqual([['opt_in']]);
		await expect(screen).toBeVisible();
		await panel.editor('onShareSessionsResult', true, 'opt_in');
		await expect(screen).toBeHidden();
		await expect(panel.page.getByText('Session sharing is on.')).toBeVisible();
		expect(await panel.page.locator('#more-share').textContent()).toBe('Share sessions: On');
	});

	test('a sharing account can stop from the menu, and is told only once the server confirms', async ({ panel }) => {
		await panel.open();
		await panel.initialState({ shareSessionsState: 'on' });
		const screen = panel.page.locator('#login-state-share');
		await panel.run('openShareSessions');
		await expect(screen.getByRole('heading')).toHaveText('You are sharing sessions with Kismet');
		await expect(screen.getByRole('button')).toHaveText(['Stop sharing', 'Keep sharing']);

		// "Keep sharing" changes nothing.
		await screen.getByRole('button', { name: 'Keep sharing' }).click();
		await expect(screen).toBeHidden();
		expect(await panel.callCount('setsharesessionschoice')).toBe(0);

		// A failed save leaves the account sharing, and says so.
		await panel.run('openShareSessions');
		await screen.getByRole('button', { name: 'Stop sharing' }).click();
		expect(await panel.calls('setsharesessionschoice')).toEqual([['opt_out']]);
		await panel.editor('onShareSessionsResult', false, 'opt_out');
		await expect(screen).toBeVisible();
		await expect(panel.page.locator('#kismet-share-error')).toContainText('You are still sharing');
		expect(await panel.page.locator('#more-share').textContent()).toBe('Share sessions: On');

		await screen.getByRole('button', { name: 'Stop sharing' }).click();
		await panel.editor('onShareSessionsResult', true, 'opt_out');
		await expect(screen).toBeHidden();
		await expect(panel.page.getByText('Session sharing is off. Sessions already shared stay')).toBeVisible();
		expect(await panel.page.locator('#more-share').textContent()).toBe('Share sessions: Off');
	});

	test('the sharing screen does not open where sharing is unavailable', async ({ panel }) => {
		await panel.open();
		const screen = panel.page.locator('#login-state-share');
		await panel.initialState({ shareSessionsState: 'blocked' });
		await panel.run('openShareSessions');
		await expect(screen).toBeHidden();
		await expect(panel.page.getByText('Session sharing is turned off for this project.')).toBeVisible();
		await panel.initialState({ shareSessionsState: '' });
		await panel.run('openShareSessions');
		await expect(screen).toBeHidden();
		await panel.initialState({ hasSession: false });
		await panel.run('openShareSessions');
		await expect(screen).toBeHidden();
		await expect(panel.page.getByText('Sign in to Kismet to share sessions.')).toBeVisible();
	});

	test('the telemetry notice does not claim transcripts are collected', async ({ panel }) => {
		await panel.open();
		await panel.initialState({ consentKnown: true, consented: false });
		const notice = panel.page.locator('#login-state-telemetry');
		await expect(notice).not.toContainText('transcript');
		await expect(notice).toContainText('prompts and the assistant\'s replies are not included');
	});

	test('an unconfirmed consent value never blocks the chat', async ({ panel }) => {
		await panel.open();
		await panel.initialState({ hasSession: true, consentKnown: false, consented: false });
		await expect(panel.page.locator('#login-state-telemetry')).toBeHidden();
		await expect(panel.page.locator('#input')).toBeVisible();
	});

	for (const [shape, value] of [['a primitive', false], ['{ReturnValue}', { ReturnValue: false }], ['an array', [false]], ['a string', 'false']]) {
		test(`a missing API key reported as ${shape} opens Settings instead of sending`, async ({ panel }) => {
			// UE may resolve bool UFUNCTIONs as wrappers; `!!{ReturnValue:false}` is true.
			await panel.open({ responses: { hasapikey: value } });
			await panel.initialState();
			await panel.send('make a door');
			await expect.poll(() => panel.callCount('opensettings')).toBe(1);
			expect(await panel.callCount('sendmessagewithrefs')).toBe(0);
		});
	}
});
