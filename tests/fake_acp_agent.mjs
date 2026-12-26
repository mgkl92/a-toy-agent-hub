#!/usr/bin/env node
// Deterministic ACP agent fixture used by automated tests.
//
// Speaks ACP JSON-RPC 2.0 over newline-delimited stdin/stdout. Supports a
// small scripted subset of ACP v1 needed by Agent Hub M0/M1 tests:
// initialize, session/new, session/load, session/prompt, session/cancel,
// session/close and agent-initiated session/request_permission.
//
// Modes:
//   success    - stream reasoning, text chunks, a tool call + update, usage,
//                then finish with end_turn.
//   slow       - emit a start chunk and stay running until session/cancel.
//   permission - ask the client for permission before answering.
//   error      - fail session/prompt with a JSON-RPC error.
//   crash      - exit unexpectedly during session/prompt.
//
// Usage: node fake_acp_agent.mjs [--mode=success] [--delay-ms=0]
//                               [--startup-prelude] [--no-load-session]

import { isAbsolute } from 'node:path';
import process from 'node:process';

const args = new Map();
let startupPrelude = false;
let noLoadSession = false;
for (const arg of process.argv.slice(2)) {
  if (arg === '--startup-prelude') {
    startupPrelude = true;
  } else if (arg === '--no-load-session') {
    noLoadSession = true;
  } else if (arg.startsWith('--') && arg.includes('=')) {
    const index = arg.indexOf('=');
    args.set(arg.slice(2, index), arg.slice(index + 1));
  }
}

const mode = args.get('mode') ?? 'success';
const delayMs = Number.parseInt(args.get('delay-ms') ?? '0', 10);
const validModes = new Set(['success', 'slow', 'permission', 'error', 'crash']);
if (!validModes.has(mode)) {
  process.stderr.write(`fake_acp_agent: unknown mode: ${mode}\n`);
  process.exit(2);
}

const send = (message) => {
  process.stdout.write(`${JSON.stringify(message)}\n`);
};

const notify = (method, params) => {
  send({ jsonrpc: '2.0', method, params });
};

let nextSessionId = 1;
let nextPermissionId = 1;
const sessions = new Map();
const pendingPermissions = new Map();

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

function emitUpdate(sessionId, update) {
  notify('session/update', { sessionId, update });
}

function cancelTurnPermissions(turn) {
  for (const requestId of [...turn.permissions]) {
    const pending = pendingPermissions.get(requestId);
    if (pending) {
      pending.cancel();
    } else {
      turn.permissions.delete(requestId);
    }
  }
}

function finishPrompt(session, result) {
  if (!session.activeTurn) {
    return;
  }
  const turn = session.activeTurn;
  session.activeTurn = null;
  turn.timer && clearTimeout(turn.timer);
  cancelTurnPermissions(turn);
  send({ jsonrpc: '2.0', id: turn.requestId, result });
}

function failPrompt(session, code, message) {
  if (!session.activeTurn) {
    return;
  }
  const turn = session.activeTurn;
  session.activeTurn = null;
  turn.timer && clearTimeout(turn.timer);
  cancelTurnPermissions(turn);
  send({
    jsonrpc: '2.0',
    id: turn.requestId,
    error: { code, message },
  });
}

function requestPermission(session, turn, options) {
  return new Promise((resolve) => {
    const requestId = `perm-${nextPermissionId++}`;
    const settle = (outcome) => {
      turn.permissions.delete(requestId);
      pendingPermissions.delete(requestId);
      resolve(outcome);
    };
    turn.permissions.add(requestId);
    pendingPermissions.set(requestId, {
      respond(message) {
        if (message.error || !message.result?.outcome) {
          settle({ outcome: 'cancelled' });
          return;
        }
        settle(message.result.outcome);
      },
      cancel() {
        settle({ outcome: 'cancelled' });
      },
    });
    send({
      jsonrpc: '2.0',
      id: requestId,
      method: 'session/request_permission',
      params: {
        sessionId: session.sessionId,
        toolCall: {
          toolCallId: 'perm-tool-1',
          title: 'Fake extension confirmation',
          kind: 'other',
          status: 'pending',
          rawInput: { prompt: 'Allow fake action?' },
        },
        options,
      },
    });
  });
}

async function runPrompt(session, requestId, promptBlocks) {
  const text = (promptBlocks ?? [])
    .filter((block) => block?.type === 'text')
    .map((block) => block.text ?? '')
    .join('');
  const turn = {
    requestId,
    timer: null,
    permissions: new Set(),
    cancelled: false,
  };
  session.activeTurn = turn;

  if (mode === 'crash') {
    process.stderr.write('fake_acp_agent: intentional crash\n');
    process.exit(3);
  }
  if (mode === 'error') {
    setTimeout(() => {
      if (session.activeTurn === turn) {
        failPrompt(session, -32000, 'fake prompt failure');
      }
    }, delayMs);
    return;
  }

  if (mode === 'slow') {
    emitUpdate(session.sessionId, {
      sessionUpdate: 'agent_message_chunk',
      content: { type: 'text', text: 'slow-start' },
    });
    return;
  }

  if (mode === 'permission') {
    const outcome = await requestPermission(session, turn, [
      { optionId: 'allow_once', name: 'Allow once', kind: 'allow_once' },
      { optionId: 'reject_once', name: 'Reject once', kind: 'reject_once' },
    ]);
    if (session.activeTurn !== turn) {
      return;
    }
    const allowed =
      outcome.outcome === 'selected' && outcome.optionId === 'allow_once';
    emitUpdate(session.sessionId, {
      sessionUpdate: 'agent_message_chunk',
      content: {
        type: 'text',
        text: allowed ? 'PERMISSION_ALLOWED' : 'PERMISSION_DENIED',
      },
    });
    finishPrompt(session, { stopReason: 'end_turn' });
    return;
  }

  emitUpdate(session.sessionId, {
    sessionUpdate: 'agent_thought_chunk',
    content: { type: 'text', text: 'fake ' },
  });
  await sleep(delayMs);
  if (session.activeTurn !== turn) return;
  emitUpdate(session.sessionId, {
    sessionUpdate: 'agent_thought_chunk',
    content: { type: 'text', text: 'reasoning' },
  });
  await sleep(delayMs);
  if (session.activeTurn !== turn) return;

  emitUpdate(session.sessionId, {
    sessionUpdate: 'tool_call',
    toolCallId: 'call-1',
    title: 'Run fake tool',
    kind: 'execute',
    status: 'pending',
    rawInput: { command: 'echo fake' },
  });
  await sleep(delayMs);
  if (session.activeTurn !== turn) return;
  emitUpdate(session.sessionId, {
    sessionUpdate: 'tool_call_update',
    toolCallId: 'call-1',
    status: 'completed',
    rawOutput: { text: 'fake output' },
  });
  await sleep(delayMs);
  if (session.activeTurn !== turn) return;

  emitUpdate(session.sessionId, {
    sessionUpdate: 'agent_message_chunk',
    content: { type: 'text', text: 'FAKE_' },
  });
  await sleep(delayMs);
  if (session.activeTurn !== turn) return;
  emitUpdate(session.sessionId, {
    sessionUpdate: 'agent_message_chunk',
    content: { type: 'text', text: 'ACP_OK' },
  });
  await sleep(delayMs);
  if (session.activeTurn !== turn) return;

  emitUpdate(session.sessionId, {
    sessionUpdate: 'usage_update',
    used: 42,
    size: 1000,
    cost: { amount: 0.001, currency: 'USD' },
  });
  finishPrompt(session, {
    stopReason: 'end_turn',
    usage: { inputTokens: 10, outputTokens: 12 },
  });
  void text;
}

const sessionClose = (session) => {
  if (session.activeTurn) {
    finishPrompt(session, { stopReason: 'cancelled' });
  }
};

function handleRequest(message) {
  const { id, method, params = {} } = message;
  if (method === 'initialize') {
    if (params.protocolVersion !== 1) {
      send({
        jsonrpc: '2.0',
        id,
        error: { code: -32602, message: 'protocolVersion must be 1' },
      });
      return;
    }
    send({
      jsonrpc: '2.0',
      id,
      result: {
        protocolVersion: 1,
        agentInfo: { name: 'fake-acp-agent', version: '0.0.1' },
        agentCapabilities: {
          loadSession: !noLoadSession,
          mcpCapabilities: { http: false, sse: false },
          promptCapabilities: {
            image: false,
            audio: false,
            embeddedContext: false,
          },
          sessionCapabilities: { close: {} },
        },
      },
    });
    return;
  }
  if (method === 'session/new') {
    if (typeof params.cwd !== 'string' || !isAbsolute(params.cwd)) {
      send({
        jsonrpc: '2.0',
        id,
        error: { code: -32602, message: 'cwd must be an absolute path' },
      });
      return;
    }
    if (!Array.isArray(params.mcpServers)) {
      send({
        jsonrpc: '2.0',
        id,
        error: { code: -32602, message: 'mcpServers must be an array' },
      });
      return;
    }
    const sessionId = `fake-session-${nextSessionId++}`;
    const session = { sessionId, activeTurn: null };
    sessions.set(sessionId, session);
    send({
      jsonrpc: '2.0',
      id,
      result: {
        sessionId,
        configOptions: [],
        models: [],
        modes: null,
      },
    });
    if (startupPrelude) {
      emitUpdate(sessionId, {
        sessionUpdate: 'agent_message_chunk',
        content: { type: 'text', text: 'fake startup prelude\n' },
      });
    }
    return;
  }
  if (method === 'session/load') {
    if (noLoadSession) {
      send({
        jsonrpc: '2.0',
        id,
        error: { code: -32601, message: 'session/load is not supported' },
      });
      return;
    }
    if (typeof params.cwd !== 'string' || !isAbsolute(params.cwd)) {
      send({
        jsonrpc: '2.0',
        id,
        error: { code: -32602, message: 'cwd must be an absolute path' },
      });
      return;
    }
    if (!Array.isArray(params.mcpServers)) {
      send({
        jsonrpc: '2.0',
        id,
        error: { code: -32602, message: 'mcpServers must be an array' },
      });
      return;
    }
    if (
      typeof params.sessionId !== 'string' ||
      !params.sessionId.startsWith('history-') ||
      params.sessionId === 'history-missing'
    ) {
      send({
        jsonrpc: '2.0',
        id,
        error: {
          code: -32602,
          message: `Unknown sessionId: ${String(params.sessionId)}`,
        },
      });
      return;
    }
    const session = { sessionId: params.sessionId, activeTurn: null };
    sessions.set(params.sessionId, session);
    emitUpdate(params.sessionId, {
      sessionUpdate: 'user_message_chunk',
      content: { type: 'text', text: 'FAKE_HISTORY_USER' },
    });
    emitUpdate(params.sessionId, {
      sessionUpdate: 'agent_message_chunk',
      content: { type: 'text', text: 'FAKE_HISTORY_REPLAY' },
    });
    emitUpdate(params.sessionId, {
      sessionUpdate: 'usage_update',
      used: 7,
      size: 1000,
    });
    send({
      jsonrpc: '2.0',
      id,
      result: {
        configOptions: [],
        models: [],
        modes: null,
      },
    });
    return;
  }
  if (method === 'session/prompt') {
    if (typeof params.sessionId !== 'string') {
      send({
        jsonrpc: '2.0',
        id,
        error: { code: -32602, message: 'sessionId must be a string' },
      });
      return;
    }
    if (!Array.isArray(params.prompt)) {
      send({
        jsonrpc: '2.0',
        id,
        error: { code: -32602, message: 'prompt must be an array' },
      });
      return;
    }
    const session = sessions.get(params.sessionId);
    if (!session) {
      send({
        jsonrpc: '2.0',
        id,
        error: { code: -32602, message: 'unknown session' },
      });
      return;
    }
    if (session.activeTurn) {
      send({
        jsonrpc: '2.0',
        id,
        error: { code: -32001, message: 'turn already active' },
      });
      return;
    }
    void runPrompt(session, id, params.prompt);
    return;
  }
  if (method === 'session/close') {
    if (typeof params.sessionId !== 'string') {
      send({
        jsonrpc: '2.0',
        id,
        error: { code: -32602, message: 'sessionId must be a string' },
      });
      return;
    }
    const session = sessions.get(params.sessionId);
    if (session) {
      sessionClose(session);
      sessions.delete(params.sessionId);
    }
    send({ jsonrpc: '2.0', id, result: {} });
    return;
  }
  send({
    jsonrpc: '2.0',
    id,
    error: { code: -32601, message: `unknown method: ${method}` },
  });
}

function handleNotification(message) {
  if (message.method === 'session/cancel') {
    const session = sessions.get(message.params?.sessionId);
    if (session?.activeTurn) {
      finishPrompt(session, { stopReason: 'cancelled' });
    }
  }
}

function handleMessage(message) {
  if (typeof message !== 'object' || message === null || Array.isArray(message)) {
    return;
  }
  if (typeof message.method === 'string') {
    if (message.id === undefined) {
      handleNotification(message);
      return;
    }
    if (Object.hasOwn(message, 'result') || Object.hasOwn(message, 'error')) {
      return;
    }
    handleRequest(message);
    return;
  }
  if (message.id !== undefined) {
    const pending = pendingPermissions.get(message.id);
    if (pending) {
      pending.respond(message);
    }
  }
}

const decoder = new TextDecoder();
let buffer = '';
process.stdin.on('data', (chunk) => {
  buffer += decoder.decode(chunk, { stream: true });
  for (;;) {
    const newline = buffer.indexOf('\n');
    if (newline < 0) {
      break;
    }
    const line = buffer.slice(0, newline).replace(/\r$/, '');
    buffer = buffer.slice(newline + 1);
    if (!line.trim()) {
      continue;
    }
    let message;
    try {
      message = JSON.parse(line);
    } catch {
      // Ignore malformed input so the fixture behaves like a JSONL protocol
      // peer that reports parse errors only when a request id is present.
      process.stderr.write('fake_acp_agent: invalid json line\n');
      continue;
    }
    handleMessage(message);
  }
});
process.stdin.on('end', () => {
  for (const session of sessions.values()) {
    sessionClose(session);
  }
  process.exit(0);
});
