#!/usr/bin/env node
// Self-test for tests/fake_acp_agent.mjs. It acts as the ACP client through
// the same public wire contract that the future worker runtime host uses.

import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import process from 'node:process';

const fixturePath = process.argv[2];
if (!fixturePath) {
  process.stderr.write('usage: node acp_fixture_test.mjs <fake_acp_agent.mjs>\n');
  process.exit(2);
}

class FakeClient {
  constructor(mode, extraArgs = []) {
    this.child = spawn(
      process.execPath,
      [fixturePath, `--mode=${mode}`, ...extraArgs],
      { stdio: ['pipe', 'pipe', 'pipe'] },
    );
    this.buffer = '';
    this.nextId = 1;
    this.pending = new Map();
    this.updates = [];
    this.notifications = [];
    this.waiters = new Set();
    this.stderr = '';
    this.permissionHandler = null;
    this.child.stdout.setEncoding('utf8');
    this.child.stderr.setEncoding('utf8');
    this.child.stderr.on('data', (chunk) => {
      this.stderr += chunk;
    });
    this.child.stdout.on('data', (chunk) => {
      this.buffer += chunk;
      this.drain();
    });
    this.exit = new Promise((resolve) => {
      this.child.on('exit', (code, signal) => resolve({ code, signal }));
    });
  }

  drain() {
    for (;;) {
      const newline = this.buffer.indexOf('\n');
      if (newline < 0) return;
      const line = this.buffer.slice(0, newline).replace(/\r$/, '');
      this.buffer = this.buffer.slice(newline + 1);
      if (!line.trim()) continue;
      const message = JSON.parse(line);
      this.handle(message);
    }
  }

  handle(message) {
    if (message.id !== undefined && message.method === 'session/request_permission') {
      assert.ok(this.permissionHandler, 'unexpected permission request');
      const outcome = this.permissionHandler(message.params);
      this.write({
        jsonrpc: '2.0',
        id: message.id,
        result: { outcome },
      });
      return;
    }
    if (message.id !== undefined && (Object.hasOwn(message, 'result') ||
        Object.hasOwn(message, 'error'))) {
      const pending = this.pending.get(message.id);
      if (!pending) return;
      this.pending.delete(message.id);
      if (message.error) {
        pending.reject(Object.assign(new Error(message.error.message), message.error));
      } else {
        pending.resolve(message.result);
      }
      return;
    }
    if (message.method === 'session/update') {
      this.updates.push(message.params.update);
      for (const wait of [...this.waiters]) {
        if (wait.predicate(message.params.update)) {
          this.waiters.delete(wait);
          wait.resolve(message.params.update);
        }
      }
    } else if (message.method) {
      this.notifications.push(message);
    }
  }

  write(message) {
    this.child.stdin.write(`${JSON.stringify(message)}\n`);
  }

  request(method, params, timeoutMs = 5000) {
    const id = this.nextId++;
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        this.pending.delete(id);
        reject(new Error(`timeout waiting for ${method}; stderr=${this.stderr}`));
      }, timeoutMs);
      this.pending.set(id, {
        resolve: (value) => { clearTimeout(timer); resolve(value); },
        reject: (error) => { clearTimeout(timer); reject(error); },
      });
      this.write({ jsonrpc: '2.0', id, method, params });
    });
  }

  notify(method, params) {
    this.write({ jsonrpc: '2.0', method, params });
  }

  waitForUpdate(predicate, timeoutMs = 5000) {
    const existing = this.updates.find(predicate);
    if (existing) return Promise.resolve(existing);
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        this.waiters.delete(wait);
        reject(new Error(`timeout waiting for update; stderr=${this.stderr}`));
      }, timeoutMs);
      const wait = {
        predicate,
        resolve: (value) => { clearTimeout(timer); resolve(value); },
      };
      this.waiters.add(wait);
    });
  }

  async initialize() {
    const result = await this.request('initialize', {
      protocolVersion: 1,
      clientCapabilities: {
        fs: { readTextFile: false, writeTextFile: false },
        terminal: false,
      },
      clientInfo: { name: 'acp-fixture-test', version: '0.0.1' },
    });
    assert.equal(result.protocolVersion, 1);
    assert.equal(result.agentInfo.name, 'fake-acp-agent');
  }

  async newSession() {
    const result = await this.request('session/new', {
      cwd: process.cwd(),
      mcpServers: [],
    });
    assert.match(result.sessionId, /^fake-session-/);
    return result.sessionId;
  }

  async closeSession(sessionId) {
    const result = await this.request('session/close', { sessionId });
    assert.deepEqual(result, {});
  }

  endInput() {
    this.child.stdin.end();
  }

  async stop() {
    this.endInput();
    const { code, signal } = await this.exit;
    assert.equal(signal, null, `child signal: ${signal}`);
    assert.equal(code, 0, `child exit ${code}; stderr=${this.stderr}`);
  }
}

async function testSuccess() {
  const client = new FakeClient('success', ['--delay-ms=1', '--startup-prelude']);
  try {
    await client.initialize();
    const sessionId = await client.newSession();
    const result = await client.request('session/prompt', {
      sessionId,
      prompt: [{ type: 'text', text: 'hello' }],
    });
    assert.equal(result.stopReason, 'end_turn');
    const kinds = client.updates.map((update) => update.sessionUpdate);
    assert.ok(kinds.includes('agent_message_chunk'));
    assert.ok(kinds.includes('agent_thought_chunk'));
    assert.ok(kinds.includes('tool_call'));
    assert.ok(kinds.includes('tool_call_update'));
    assert.ok(kinds.includes('usage_update'));

    const prelude = client.updates[0];
    assert.equal(prelude.sessionUpdate, 'agent_message_chunk');
    assert.match(prelude.content.text, /startup prelude/);

    const message = client.updates
      .filter((update) => update.sessionUpdate === 'agent_message_chunk')
      .map((update) => update.content[0]?.text ?? update.content.text ?? '')
      .join('');
    assert.match(message, /FAKE_ACP_OK/);

    const toolCall = client.updates.find((u) => u.sessionUpdate === 'tool_call');
    const toolUpdate = client.updates.find(
      (u) => u.sessionUpdate === 'tool_call_update');
    assert.equal(toolCall.toolCallId, 'call-1');
    assert.equal(toolUpdate.toolCallId, 'call-1');
    assert.equal(toolUpdate.status, 'completed');

    const usage = client.updates.find((u) => u.sessionUpdate === 'usage_update');
    assert.equal(usage.used, 42);

    await client.closeSession(sessionId);
    await client.stop();
  } catch (error) {
    client.child.kill();
    throw error;
  }
}

async function testCancel() {
  const client = new FakeClient('slow');
  try {
    await client.initialize();
    const sessionId = await client.newSession();
    const prompt = client.request('session/prompt', {
      sessionId,
      prompt: [{ type: 'text', text: 'wait' }],
    });
    await client.waitForUpdate(
      (update) => update.sessionUpdate === 'agent_message_chunk' &&
        update.content?.text === 'slow-start');
    client.notify('session/cancel', { sessionId });
    const result = await prompt;
    assert.equal(result.stopReason, 'cancelled');
    await client.closeSession(sessionId);
    await client.stop();
  } catch (error) {
    client.child.kill();
    throw error;
  }
}

async function testPermissionAllowed() {
  const client = new FakeClient('permission');
  client.permissionHandler = (params) => {
    assert.ok(params.options.some((option) => option.optionId === 'allow_once'));
    return { outcome: 'selected', optionId: 'allow_once' };
  };
  try {
    await client.initialize();
    const sessionId = await client.newSession();
    const result = await client.request('session/prompt', {
      sessionId,
      prompt: [{ type: 'text', text: 'ask' }],
    });
    assert.equal(result.stopReason, 'end_turn');
    const message = client.updates
      .filter((update) => update.sessionUpdate === 'agent_message_chunk')
      .map((update) => update.content?.text ?? '')
      .join('');
    assert.equal(message, 'PERMISSION_ALLOWED');
    await client.closeSession(sessionId);
    await client.stop();
  } catch (error) {
    client.child.kill();
    throw error;
  }
}

async function testPermissionDenied() {
  const client = new FakeClient('permission');
  client.permissionHandler = () => ({ outcome: 'cancelled' });
  try {
    await client.initialize();
    const sessionId = await client.newSession();
    const result = await client.request('session/prompt', {
      sessionId,
      prompt: [{ type: 'text', text: 'ask' }],
    });
    assert.equal(result.stopReason, 'end_turn');
    const message = client.updates
      .filter((update) => update.sessionUpdate === 'agent_message_chunk')
      .map((update) => update.content?.text ?? '')
      .join('');
    assert.equal(message, 'PERMISSION_DENIED');
    await client.closeSession(sessionId);
    await client.stop();
  } catch (error) {
    client.child.kill();
    throw error;
  }
}

async function testError() {
  const client = new FakeClient('error');
  try {
    await client.initialize();
    const sessionId = await client.newSession();
    await assert.rejects(
      client.request('session/prompt', {
        sessionId,
        prompt: [{ type: 'text', text: 'fail' }],
      }),
      (error) => error.code === -32000,
    );
    await client.closeSession(sessionId);
    await client.stop();
  } catch (error) {
    client.child.kill();
    throw error;
  }
}

async function testUnknownMethod() {
  const client = new FakeClient('success');
  try {
    await assert.rejects(
      client.request('fake/unknown', {}),
      (error) => error.code === -32601,
    );
    await client.stop();
  } catch (error) {
    client.child.kill();
    throw error;
  }
}

await testSuccess();
await testCancel();
await testPermissionAllowed();
await testPermissionDenied();
await testError();
await testUnknownMethod();
process.stdout.write('acp fixture tests passed\n');
