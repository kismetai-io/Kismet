// Waiting on a slow local model: the panel says what is happening, says when a
// request timed out and is sent again, and goes back to normal on output.
import { test, expect } from '../support/panel.js';

const status = (state, extra = {}) => ['model_request_status', { status: state, local: true, model: 'qwen3:8b', attempt: 0, ...extra }];
const READING = /^Local model is reading the prompt\. This can take several minutes \(/;

test.beforeEach(async ({ panel }) => {
	await panel.open();
	await panel.initialState();
	await panel.editor('onAgentStarted');
});

test('a local request with no output yet says the model is reading the prompt', async ({ panel }) => {
	const text = panel.page.locator('.agent-waiting-text');
	await panel.emit(...status('waiting'));
	await expect(text).toHaveCount(1);
	await expect(text).toHaveText(READING);
	await expect(text).toContainText(/\d+s \u2022 esc to interrupt\)$/);
	await expect(text).not.toContainText('\u00b7');
});

test('the normal text returns once output arrives, also for a tool call with no text', async ({ panel }) => {
	const text = panel.page.locator('.agent-waiting-text');
	await panel.emit(...status('waiting'));
	await panel.emit(...status('output'));
	await expect(text).toHaveText(/^Working \(/);
});

test('streamed text clears the reading status for the following gap', async ({ panel }) => {
	await panel.emit(...status('waiting'));
	await panel.emit('text_start', {});
	await panel.emit('text_delta', { text: 'Hello' });
	await panel.emit('text_end', {});
	await expect(panel.page.locator('.agent-waiting-text')).toHaveText(/^Working \(/);
});

test('a cloud request keeps the normal text', async ({ panel }) => {
	await panel.emit('tool_result', { tool: 'read_blueprint', result: {} });
	await panel.emit('model_request_status', { status: 'waiting', local: false });
	await expect(panel.page.locator('.agent-waiting-text')).toHaveText(/^Working \(/);
});

test('long waits are shown in minutes and seconds', async ({ panel }) => {
	await panel.emit(...status('waiting'));
	await panel.page.evaluate(() => { agentRunStartedAtMs = Date.now() - 1264 * 1000; updateWaitingText(); });
	await expect(panel.page.locator('.agent-waiting-text')).toContainText(/\(21m [45]s/);
});

test('a timed-out request that is sent again is announced', async ({ panel }) => {
	const message = 'The local model did not start answering within 60 minutes.';
	await panel.emit(...status('waiting'));
	await panel.emit(...status('retrying', { message }));
	const notice = panel.page.locator('.msg-outcome');
	await expect(notice).toHaveCount(1);
	await expect(notice).toContainText('Model request timed out');
	await expect(notice).toContainText(message);
	await expect(notice).toContainText('Kismet is sending the request again.');
	await panel.emit(...status('waiting', { attempt: 1 }));
	await expect(panel.page.locator('.agent-waiting-text')).toHaveText(READING);
});

test('stopping the run removes the status and the next run starts clean', async ({ panel }) => {
	await panel.emit(...status('waiting'));
	await panel.editor('onAgentStopped', false);
	await expect(panel.page.locator('.agent-waiting')).toHaveCount(0);
	await panel.editor('onAgentStarted');
	await panel.emit('tool_result', { tool: 'read_blueprint', result: {} });
	await expect(panel.page.locator('.agent-waiting-text')).toHaveText(/^Working \(/);
});

test('a context window that is too small is shown as text with its remedy', async ({ panel }) => {
	const message = 'Ollama loaded <b>qwen3:8b</b> with a context window of 4096 tokens. Set OLLAMA_CONTEXT_LENGTH=65536.';
	await panel.emit('context_window_warning', { message });
	const notice = panel.page.locator('.msg-outcome');
	await expect(notice).toContainText('Ollama context window is too small');
	await expect(notice).toContainText(message);
	await expect(notice.locator('b')).toHaveCount(0);
});

test('a reopened session still shows that a request timed out and was repeated', async ({ panel }) => {
	const entry = { status: 'interrupted', will_retry: true, error_code: 'network_timeout', message: 'No answer within 60 minutes.' };
	await panel.page.evaluate((e) => {
		replayModelAttempt(e);
		replayModelAttempt({ ...e, error_code: 'rate_limited' });
		replayModelAttempt({ ...e, will_retry: false });
	}, entry);
	await expect(panel.page.locator('.msg-outcome')).toHaveCount(1);
	await expect(panel.page.locator('.msg-outcome')).toContainText(entry.message);
});
