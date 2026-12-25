#!/usr/bin/env node
// Explicit, non-CI ACP compatibility smoke for a locally installed Pi runtime.
// Drives initialize, session/new, prompt streaming, cancellation and close over
// newline-delimited ACP JSON-RPC without printing credentials or environment.
//
// Usage:
//   node scripts/real_pi_acp_smoke.mjs \
//     --adapter-entry /path/to/pi-acp/dist/index.js

import { spawn } from 'node:child_process';
import { mkdir, mkdtemp, rm } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import process from 'node:process';

const kDefaultPrompt = 'Reply with exactly ACP_SMOKE_OK and nothing else.';
const kDefaultCancelPrompt =
  'Write a very long, detailed explanation of every file in the current ' +
  'workspace. Do not stop until you have covered every file.';

function usage() {
  return `Usage: node scripts/real_pi_acp_smoke.mjs [options]

Runs an explicit ACP v1 compatibility smoke against a local Pi adapter such as
pi-acp. This script is intentionally not part of CI and needs a configured Pi
profile and model access.

Adapter options:
  --adapter COMMAND       Adapter executable (default: node when using
                          --adapter-entry)
  --adapter-arg VALUE     Extra adapter argument (repeatable)
  --adapter-entry PATH    Adapter JS entrypoint passed to node; falls back to
                          PI_ACP_ENTRY
  --workspace PATH        Workspace directory (default: temporary directory)

Prompt options:
  --prompt TEXT           Normal prompt (default: "${kDefaultPrompt}")
  --cancel-prompt TEXT    Prompt used for cancellation (default: long prompt)
  --cancel-delay-ms N     Delay before session/cancel (default: 1500)
  --timeout-ms N          Per-request timeout in ms (default: 120000)
  --no-cancel             Skip the cancellation probe
  --require-cancel        Fail unless cancellation returns stopReason=cancelled
  --keep-workspace        Keep a temporary workspace after the run
  --verbose               Print truncated streamed text samples.

Other:
  -h, --help              Show this help

Agent Hub observation ingestion variables AGENT_HUB_INGEST_URL,
AGENT_HUB_INGEST_TOKEN and AGENT_HUB_SESSION_ID are removed from the adapter
environment to avoid duplicate observation ingestion.
`;
}

function failUsage(message) {
  process.stderr.write(`error: ${message}\n\n${usage()}`);
  process.exit(2);
}

function parsePositiveInt(raw, name) {
  const value = Number.parseInt(raw, 10);
  if (!Number.isFinite(value) || value <= 0) {
    failUsage(`${name} must be a positive integer`);
  }
  return value;
}

function parseArgs(argv) {
  const options = {
    adapter: '',
    adapterArgs: [],
    adapterEntry: '',
    workspace: '',
    prompt: kDefaultPrompt,
    cancelPrompt: kDefaultCancelPrompt,
    cancelDelayMs: 1500,
    timeoutMs: 120000,
    noCancel: false,
    requireCancel: false,
    keepWorkspace: false,
    verbose: false,
  };
  for (let index = 0; index < argv.length; index += 1) {
    const raw = argv[index];
    if (raw === '-h' || raw === '--help') {
      process.stdout.write(usage());
      process.exit(0);
    }
    if (raw === '--no-cancel') {
      options.noCancel = true;
      continue;
    }
    if (raw === '--require-cancel') {
      options.requireCancel = true;
      continue;
    }
    if (raw === '--keep-workspace') {
      options.keepWorkspace = true;
      continue;
    }
    if (raw === '--verbose') {
      options.verbose = true;
      continue;
    }
    let key = raw;
    let inlineValue = null;
    if (raw.startsWith('--')) {
      const equals = raw.indexOf('=');
      if (equals > 0) {
        key = raw.slice(0, equals);
        inlineValue = raw.slice(equals + 1);
      }
    }
    const takeValue = () => {
      if (inlineValue !== null) {
        return inlineValue;
      }
      index += 1;
      if (index >= argv.length) {
        failUsage(`${key} requires a value`);
      }
      return argv[index];
    };
    switch (key) {
      case '--adapter':
        options.adapter = takeValue();
        break;
      case '--adapter-arg':
        options.adapterArgs.push(takeValue());
        break;
      case '--adapter-entry':
        options.adapterEntry = takeValue();
        break;
      case '--workspace':
        options.workspace = takeValue();
        break;
      case '--prompt':
        options.prompt = takeValue();
        break;
      case '--cancel-prompt':
        options.cancelPrompt = takeValue();
        break;
      case '--cancel-delay-ms':
        options.cancelDelayMs = parsePositiveInt(
          takeValue(),
          '--cancel-delay-ms',
        );
        break;
      case '--timeout-ms':
        options.timeoutMs = parsePositiveInt(takeValue(), '--timeout-ms');
        break;
      default:
        failUsage(`unknown option: ${raw}`);
    }
  }
  return options;
}

function extractText(content) {
  if (!content) {
    return '';
  }
  if (Array.isArray(content)) {
    return content.map((block) => extractText(block)).join('');
  }
  if (typeof content === 'object' && content.type === 'text') {
    return typeof content.text === 'string' ? content.text : '';
  }
  return '';
}

function truncate(text, limit) {
  if (text.length <= limit) {
    return text;
  }
  return `${text.slice(0, limit)}... (${text.length} chars)`;
}

class AcpClient {
  constructor(child, timeoutMs) {
    this.child = child;
    this.timeoutMs = timeoutMs;
    this.nextId = 1;
    this.pending = new Map();
    this.onUpdate = null;
    this.notificationCounts = new Map();
    this.protocolErrors = [];
    this.stderrTail = '';
    this.exitInfo = null;
    this.exitWaiters = [];
    this.fatal = null;
    this.buffer = '';

    this.exitPromise = new Promise((resolveExit) => {
      this.resolveExit = resolveExit;
    });

    child.stdout.setEncoding('utf8');
    child.stdout.on('data', (chunk) => this.onStdout(chunk));
    child.stderr.setEncoding('utf8');
    child.stderr.on('data', (chunk) => {
      this.stderrTail = (this.stderrTail + chunk).slice(-8000);
    });
    child.stdin.on('error', (error) => {
      this.failPending(`adapter stdin error: ${error.message}`);
    });
    child.on('error', (error) => {
      this.failPending(`adapter process error: ${error.message}`);
    });
    child.on('exit', (code, signal) => {
      this.exitInfo = { code, signal };
      this.resolveExit(this.exitInfo);
      if (this.pending.size > 0) {
        this.failPending(
          `adapter exited before answering (code=${code} signal=${signal})`,
        );
      }
    });
  }

  stderrSummary() {
    const text = this.stderrTail.trim();
    return text ? `\nadapter stderr:\n${text}` : '';
  }

  failPending(message) {
    for (const pending of this.pending.values()) {
      clearTimeout(pending.timer);
      pending.reject(
        new Error(`${message}${this.stderrSummary()}`),
      );
    }
    this.pending.clear();
  }

  onStdout(chunk) {
    this.buffer += chunk;
    for (;;) {
      const newline = this.buffer.indexOf('\n');
      if (newline < 0) {
        break;
      }
      const line = this.buffer.slice(0, newline).replace(/\r$/, '');
      this.buffer = this.buffer.slice(newline + 1);
      if (!line.trim()) {
        continue;
      }
      let message;
      try {
        message = JSON.parse(line);
      } catch (error) {
        const detail = `adapter wrote non-JSON stdout line: ${truncate(line, 200)}`;
        this.protocolErrors.push(detail);
        this.failPending(detail);
        continue;
      }
      this.handleMessage(message);
    }
  }

  handleMessage(message) {
    if (typeof message !== 'object' || message === null || Array.isArray(message)) {
      this.protocolErrors.push('adapter wrote a non-object JSON-RPC message');
      return;
    }
    if (typeof message.method === 'string') {
      if (message.id === undefined) {
        this.handleNotification(message);
        return;
      }
      if (Object.hasOwn(message, 'result') || Object.hasOwn(message, 'error')) {
        return;
      }
      this.handleAgentRequest(message);
      return;
    }
    if (message.id === undefined) {
      return;
    }
    const pending = this.pending.get(message.id);
    if (!pending) {
      return;
    }
    this.pending.delete(message.id);
    clearTimeout(pending.timer);
    if (message.error) {
      const code = message.error.code ?? 'unknown';
      const text = message.error.message ?? 'unknown error';
      pending.reject(new Error(`${pending.method} failed (${code}): ${text}`));
      return;
    }
    pending.resolve(message.result);
  }

  handleNotification(message) {
    const method = message.method;
    this.notificationCounts.set(
      method,
      (this.notificationCounts.get(method) ?? 0) + 1,
    );
    if (method === 'session/update' && this.onUpdate) {
      this.onUpdate(message.params ?? {});
    }
  }

  handleAgentRequest(message) {
    if (message.method === 'session/request_permission') {
      const params = message.params ?? {};
      const options = Array.isArray(params.options) ? params.options : [];
      const selected =
        options.find((option) => option?.kind === 'allow_once') ??
        options.find((option) => option?.kind === 'allow_always') ??
        options[0];
      const outcome = selected
        ? { outcome: 'selected', optionId: selected.optionId }
        : { outcome: 'cancelled' };
      this.send({ jsonrpc: '2.0', id: message.id, result: { outcome } });
      return;
    }
    this.send({
      jsonrpc: '2.0',
      id: message.id,
      error: {
        code: -32601,
        message: `client does not implement ${message.method}`,
      },
    });
  }

  send(message) {
    if (this.child.stdin.destroyed) {
      return;
    }
    this.child.stdin.write(`${JSON.stringify(message)}\n`);
  }

  notify(method, params) {
    this.send({ jsonrpc: '2.0', method, params });
  }

  request(method, params) {
    const id = `smoke-${this.nextId++}`;
    return new Promise((resolveRequest, rejectRequest) => {
      if (this.exitInfo !== null) {
        rejectRequest(
          new Error(
            `cannot send ${method}: adapter already exited` +
              this.stderrSummary(),
          ),
        );
        return;
      }
      const timer = setTimeout(() => {
        const pending = this.pending.get(id);
        if (!pending) {
          return;
        }
        this.pending.delete(id);
        rejectRequest(
          new Error(
            `${method} timed out after ${this.timeoutMs} ms` +
              this.stderrSummary(),
          ),
        );
      }, this.timeoutMs);
      this.pending.set(id, {
        method,
        resolve: resolveRequest,
        reject: rejectRequest,
        timer,
      });
      this.send({ jsonrpc: '2.0', id, method, params });
    });
  }

  endInput() {
    if (!this.child.stdin.destroyed) {
      this.child.stdin.end();
    }
  }

  async waitForExit(timeoutMs) {
    if (this.exitInfo !== null) {
      return this.exitInfo;
    }
    let timer = null;
    const timeout = new Promise((resolveTimeout) => {
      timer = setTimeout(() => resolveTimeout(null), timeoutMs);
    });
    const result = await Promise.race([this.exitPromise, timeout]);
    clearTimeout(timer);
    return result;
  }

  kill() {
    if (this.exitInfo === null) {
      this.child.kill('SIGTERM');
    }
  }
}

async function runPrompt(client, sessionId, text, cancelAfterMs, verbose) {
  const stats = {
    chunks: 0,
    chars: 0,
    thoughts: 0,
    toolCalls: 0,
    toolUpdates: 0,
    usageUpdates: 0,
    infoUpdates: 0,
    otherUpdates: 0,
    sample: '',
  };
  let cancelSent = false;
  let settled = false;
  let cancelTimer = null;
  const previous = client.onUpdate;
  client.onUpdate = (params) => {
    if (params.sessionId !== sessionId) {
      return;
    }
    const update = params.update;
    if (!update || typeof update !== 'object') {
      return;
    }
    switch (update.sessionUpdate) {
      case 'agent_message_chunk': {
        const chunk = extractText(update.content);
        stats.chunks += 1;
        stats.chars += chunk.length;
        if (stats.sample.length < 400) {
          stats.sample += chunk;
        }
        if (verbose && chunk) {
          console.log(`  text: ${JSON.stringify(truncate(chunk, 200))}`);
        }
        break;
      }
      case 'agent_thought_chunk':
        stats.thoughts += extractText(update.content).length;
        break;
      case 'tool_call':
        stats.toolCalls += 1;
        break;
      case 'tool_call_update':
        stats.toolUpdates += 1;
        break;
      case 'usage_update':
        stats.usageUpdates += 1;
        break;
      case 'session_info_update':
        stats.infoUpdates += 1;
        break;
      default:
        stats.otherUpdates += 1;
        break;
    }
  };

  try {
    const promptPromise = client
      .request('session/prompt', {
        sessionId,
        prompt: [{ type: 'text', text }],
      })
      .then((result) => {
        settled = true;
        return result;
      });
    if (cancelAfterMs !== null) {
      cancelTimer = setTimeout(() => {
        if (settled) {
          return;
        }
        client.notify('session/cancel', { sessionId });
        cancelSent = true;
      }, cancelAfterMs);
    }
    const result = await promptPromise;
    if (!result || typeof result !== 'object') {
      throw new Error('session/prompt returned a non-object result');
    }
    return {
      stopReason: typeof result.stopReason === 'string' ? result.stopReason : '',
      stats,
      cancelSent,
    };
  } finally {
    settled = true;
    if (cancelTimer !== null) {
      clearTimeout(cancelTimer);
    }
    client.onUpdate = previous;
  }
}

async function main() {
  const options = parseArgs(process.argv.slice(2));
  let adapterEntry = options.adapterEntry;
  if (!adapterEntry && !options.adapter) {
    adapterEntry = process.env.PI_ACP_ENTRY ?? '';
  }
  if (!adapterEntry && !options.adapter) {
    failUsage(
      'provide --adapter-entry PATH, --adapter COMMAND or PI_ACP_ENTRY',
    );
  }
  const explicitAdapter = options.adapter;
  const command = explicitAdapter
    ? (explicitAdapter.includes('/') || explicitAdapter.includes('\\')
        ? resolve(explicitAdapter)
        : explicitAdapter)
    : process.execPath;
  const adapterArgs = [];
  if (adapterEntry) {
    adapterArgs.push(resolve(adapterEntry));
  }
  adapterArgs.push(...options.adapterArgs);

  const stripEnv = [
    'AGENT_HUB_INGEST_URL',
    'AGENT_HUB_INGEST_TOKEN',
    'AGENT_HUB_SESSION_ID',
  ];
  const childEnv = { ...process.env };
  const stripped = [];
  for (const key of stripEnv) {
    if (Object.hasOwn(childEnv, key)) {
      delete childEnv[key];
      stripped.push(key);
    }
  }
  if (stripped.length > 0) {
    console.error(
      `note: removed observation ingestion environment: ${stripped.join(', ')}`,
    );
  }

  const workspace = options.workspace
    ? resolve(options.workspace)
    : await mkdtemp(join(tmpdir(), 'agent-hub-pi-smoke-'));
  const removeWorkspace = !options.workspace && !options.keepWorkspace
    ? workspace
    : null;
  await mkdir(workspace, { recursive: true });

  let child = null;
  let client = null;
  let exitCode = 0;
  try {
    child = spawn(command, adapterArgs, {
      cwd: workspace,
      env: childEnv,
      stdio: ['pipe', 'pipe', 'pipe'],
      windowsHide: true,
    });
    const spawned = new Promise((resolveSpawn, rejectSpawn) => {
      child.once('spawn', () => resolveSpawn());
      child.once('error', rejectSpawn);
    });
    client = new AcpClient(child, options.timeoutMs);
    await spawned;

    const init = await client.request('initialize', {
      protocolVersion: 1,
      clientCapabilities: {
        fs: { readTextFile: false, writeTextFile: false },
        terminal: false,
      },
      clientInfo: {
        name: 'agent-hub-real-pi-acp-smoke',
        version: '1.0.0',
      },
    });
    if (!init || typeof init !== 'object') {
      throw new Error('initialize returned a non-object result');
    }
    if (init.protocolVersion !== 1) {
      throw new Error(
        `adapter negotiated unsupported protocolVersion ${init.protocolVersion}`,
      );
    }
    const agentInfo = init.agentInfo ?? {};
    console.log(
      `initialize: protocolVersion=1 agent=${agentInfo.name ?? 'unknown'} ` +
        `${agentInfo.version ?? ''}`.trim(),
    );

    const created = await client.request('session/new', {
      cwd: workspace,
      mcpServers: [],
    });
    if (!created || typeof created !== 'object') {
      throw new Error('session/new returned a non-object result');
    }
    const sessionId = created.sessionId;
    if (typeof sessionId !== 'string' || sessionId.length === 0) {
      throw new Error('session/new did not return a non-empty sessionId');
    }
    console.log(`session/new: sessionId=${sessionId}`);

    const normal = await runPrompt(
      client,
      sessionId,
      options.prompt,
      null,
      options.verbose,
    );
    if (normal.stopReason !== 'end_turn') {
      throw new Error(
        `normal prompt finished with stopReason=${normal.stopReason || 'missing'}`,
      );
    }
    if (normal.stats.chunks === 0) {
      throw new Error('normal prompt produced no agent_message_chunk updates');
    }
    console.log(
      `prompt: stopReason=${normal.stopReason} chunks=${normal.stats.chunks} ` +
        `chars=${normal.stats.chars} thoughts=${normal.stats.thoughts} ` +
        `toolCalls=${normal.stats.toolCalls} ` +
        `usageUpdates=${normal.stats.usageUpdates}`,
    );
    if (options.verbose) {
      console.log(`  sample: ${JSON.stringify(truncate(normal.stats.sample, 200))}`);
    }

    if (!options.noCancel) {
      const cancelled = await runPrompt(
        client,
        sessionId,
        options.cancelPrompt,
        options.cancelDelayMs,
        options.verbose,
      );
      console.log(
        `cancel: sent=${cancelled.cancelSent} ` +
          `stopReason=${cancelled.stopReason || 'missing'} ` +
          `chunks=${cancelled.stats.chunks}`,
      );
      if (!cancelled.cancelSent) {
        const message =
          'cancellation probe was skipped because the prompt completed first';
        if (options.requireCancel) {
          throw new Error(message);
        }
        console.warn(`warning: ${message}`);
      } else if (cancelled.stopReason !== 'cancelled') {
        const message =
          `cancellation probe returned stopReason=${cancelled.stopReason || 'missing'}`;
        if (options.requireCancel) {
          throw new Error(message);
        }
        console.warn(`warning: ${message}`);
      }
    }

    const closed = await client.request('session/close', { sessionId });
    if (!closed || typeof closed !== 'object') {
      throw new Error('session/close returned a non-object result');
    }
    client.endInput();
    const exit = await client.waitForExit(5000);
    if (exit === null) {
      throw new Error('adapter did not exit within 5000 ms after session/close');
    }
    if (exit.code !== 0) {
      throw new Error(
        `adapter exited with code=${exit.code} signal=${exit.signal} ` +
          'after session/close',
      );
    }
    if (client.protocolErrors.length > 0) {
      throw new Error(`protocol errors: ${client.protocolErrors.join('; ')}`);
    }
    console.log('real Pi ACP smoke: OK');
  } catch (error) {
    exitCode = 1;
    const detail = error instanceof Error ? error.message : String(error);
    console.error(`real Pi ACP smoke failed: ${detail}`);
    if (client !== null) {
      const protocolErrors = client.protocolErrors.join('; ');
      if (protocolErrors) {
        console.error(`protocol errors: ${protocolErrors}`);
      }
      const stderr = client.stderrTail.trim();
      if (stderr && !detail.includes(stderr)) {
        console.error(`adapter stderr:\n${truncate(stderr, 4000)}`);
      }
    }
  } finally {
    if (client !== null) {
      client.kill();
    } else if (child !== null) {
      child.kill();
    }
    if (removeWorkspace !== null) {
      let removed = false;
      let lastError = null;
      for (let attempt = 0; attempt < 5; attempt += 1) {
        try {
          await rm(removeWorkspace, { recursive: true, force: true });
          removed = true;
          break;
        } catch (error) {
          lastError = error;
          await new Promise((resolveWait) => {
            setTimeout(resolveWait, 200 * (attempt + 1));
          });
        }
      }
      if (!removed) {
        console.warn(
          `warning: could not remove temporary workspace ` +
            `${removeWorkspace}: ${lastError?.message ?? lastError}`,
        );
      }
    }
  }
  process.exitCode = exitCode;
}

await main();
