import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import fs from "node:fs";
import http from "node:http";
import net from "node:net";
import os from "node:os";
import path from "node:path";
import { pathToFileURL } from "node:url";

const extensionPath = process.argv[2];
const hubBin = process.argv[3];
const workerBin = process.argv[4];
if (!extensionPath || !hubBin || !workerBin) {
  console.error(
    "usage: node pi_extension_test.mjs <agent-hub.ts> <agent_hubd> <agent_worker>"
  );
  process.exit(2);
}

const extensionModule = await import(
  pathToFileURL(path.resolve(extensionPath)).href
);
const factory = extensionModule.default;
assert.equal(typeof factory, "function");
const cardModule = await import(
  pathToFileURL(
    path.resolve(
      path.dirname(path.resolve(extensionPath)),
      "web",
      "agent-hub-card.ts"
    )
  ).href
);
const cardFactory = cardModule.default;
assert.equal(typeof cardFactory, "function");

const envKeys = [
  "AGENT_HUB_INGEST_URL",
  "AGENT_HUB_INGEST_TOKEN",
  "AGENT_HUB_SESSION_ID",
];
const savedEnv = Object.fromEntries(
  envKeys.map((key) => [key, process.env[key]])
);
function setEnv(values) {
  for (const key of envKeys) {
    if (Object.prototype.hasOwnProperty.call(values, key)) {
      if (values[key] === undefined) {
        delete process.env[key];
      } else {
        process.env[key] = values[key];
      }
    } else {
      delete process.env[key];
    }
  }
}

function sleep(milliseconds) {
  return new Promise((resolve) => setTimeout(resolve, milliseconds));
}

async function waitFor(predicate, timeoutMs, label) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    const value = await predicate();
    if (value) {
      return value;
    }
    await sleep(30);
  }
  throw new Error(`timed out waiting for ${label}`);
}

function pickFreePort() {
  return new Promise((resolve, reject) => {
    const server = net.createServer();
    server.once("error", reject);
    server.listen(0, "127.0.0.1", () => {
      const port = server.address().port;
      server.close((error) => {
        if (error) {
          reject(error);
        } else {
          resolve(port);
        }
      });
    });
  });
}

function startProcess(bin, args) {
  const child = spawn(bin, args, {
    stdio: ["ignore", "pipe", "pipe"],
    windowsHide: true,
  });
  let log = "";
  child.stdout.on("data", (chunk) => {
    log += chunk.toString();
  });
  child.stderr.on("data", (chunk) => {
    log += chunk.toString();
  });
  return {
    child,
    log: () => log,
  };
}

async function stopProcess(processInfo) {
  if (!processInfo || !processInfo.child) {
    return;
  }
  const child = processInfo.child;
  if (child.exitCode !== null) {
    return;
  }
  await new Promise((resolve) => {
    const timer = setTimeout(() => {
      try {
        child.kill("SIGKILL");
      } catch {
        // Already gone.
      }
      resolve();
    }, 2000);
    child.once("exit", () => {
      clearTimeout(timer);
      resolve();
    });
    try {
      child.kill();
    } catch {
      clearTimeout(timer);
      resolve();
    }
  });
}

async function waitForHealth(url, headers, timeoutMs, processInfo) {
  try {
    await waitFor(
      async () => {
        try {
          const response = await fetch(url, { headers });
          return response.status === 200;
        } catch {
          return false;
        }
      },
      timeoutMs,
      `health at ${url}`
    );
  } catch (error) {
    throw new Error(`${error.message}\n${processInfo.log()}`);
  }
}

async function startHub(tempDir) {
  const port = await pickFreePort();
  const dbPath = path.join(tempDir, "hub.sqlite3");
  const processInfo = startProcess(hubBin, [
    "--bind",
    "127.0.0.1",
    "--port",
    String(port),
    "--db",
    dbPath,
    "--operator-token",
    "test-operator-token",
    "--worker-token",
    "machine-a=worker-secret-a",
  ]);
  const url = `http://127.0.0.1:${port}`;
  try {
    await waitForHealth(`${url}/healthz`, {}, 10000, processInfo);
    const login = await fetch(`${url}/api/login`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ token: "test-operator-token" }),
    });
    assert.equal(login.status, 200);
    const setCookie = login.headers.get("set-cookie");
    assert.ok(setCookie);
    const cookie = setCookie.split(";")[0];
    assert.match(cookie, /^agent_hub_session=/);
    return {
      url,
      wsUrl: `ws://127.0.0.1:${port}/ws/worker`,
      cookie,
      processInfo,
      port,
    };
  } catch (error) {
    await stopProcess(processInfo);
    throw error;
  }
}

async function startWorker(wsUrl, ingestPort, spoolPath) {
  const processInfo = startProcess(workerBin, [
    "run",
    "--hub-url",
    wsUrl,
    "--machine-id",
    "machine-a",
    "--token",
    "worker-secret-a",
    "--spool",
    spoolPath,
    "--heartbeat-interval-ms",
    "200",
    "--reconnect-min-ms",
    "50",
    "--reconnect-max-ms",
    "200",
    "--capability",
    "os:test",
    "--ingest-bind",
    "127.0.0.1",
    "--ingest-port",
    String(ingestPort),
    "--ingest-token",
    "test-ingest-token",
  ]);
  try {
    await waitForHealth(
      `http://127.0.0.1:${ingestPort}/healthz`,
      { Authorization: "Bearer test-ingest-token" },
      10000,
      processInfo
    );
    return processInfo;
  } catch (error) {
    await stopProcess(processInfo);
    throw error;
  }
}

async function fetchEvents(hub, sessionId) {
  const response = await fetch(
    `${hub.url}/api/events?limit=500&machine_id=machine-a&session_id=` +
      encodeURIComponent(sessionId),
    { headers: { Cookie: hub.cookie } }
  );
  assert.equal(response.status, 200);
  return response.json();
}

async function waitForEvents(hub, sessionId, count, timeoutMs = 10000) {
  const events = await waitFor(
    async () => {
      const current = await fetchEvents(hub, sessionId);
      return current.length >= count ? current : null;
    },
    timeoutMs,
    `events for ${sessionId}`
  );
  assert.equal(events.length, count);
  return events.sort((first, second) => first.seq - second.seq);
}

async function fetchSessions(hub) {
  const response = await fetch(`${hub.url}/api/sessions`, {
    headers: { Cookie: hub.cookie },
  });
  assert.equal(response.status, 200);
  return response.json();
}

function createFakePi() {
  const handlers = new Map();
  const sentMessages = [];
  const commands = new Map();
  const emittedEvents = [];
  return {
    sentMessages,
    commands,
    emittedEvents,
    api: {
      on(name, handler) {
        const list = handlers.get(name) ?? [];
        list.push(handler);
        handlers.set(name, list);
        return () => {};
      },
      sendMessage(message, options) {
        sentMessages.push({ message, options });
      },
      registerCommand(name, spec) {
        commands.set(name, spec);
      },
      events: {
        emit(name, payload) {
          emittedEvents.push({ name, payload });
        },
        on() {
          return () => {};
        },
      },
    },
    async emit(name, event, ctx) {
      for (const handler of handlers.get(name) ?? []) {
        await handler(event, ctx);
      }
    },
  };
}

function createFakeContext({
  hasUI = false,
  localSessionId = "pi-local-session-1",
  sessionName = "demo session",
  throwOnContextUsage = false,
} = {}) {
  const notifications = [];
  const customControls = {
    calls: 0,
    renderCount: 0,
    lastComponent: null,
    closeLast: null,
  };
  return {
    notifications,
    customControls,
    ctx: {
      cwd: "/repo",
      hasUI,
      mode: "tui",
      model: { provider: "anthropic", id: "claude-test" },
      sessionManager: {
        getSessionId: () => localSessionId,
        getSessionFile: () => "/home/user/.pi/sessions/session.jsonl",
        getSessionName: () => sessionName,
        getCwd: () => "/repo",
      },
      ui: {
        notify(message, type) {
          notifications.push({ message, type });
        },
        custom(factory) {
          customControls.calls += 1;
          let resolveDone;
          const done = new Promise((resolve) => {
            resolveDone = resolve;
          });
          const tui = {
            requestRender() {
              customControls.renderCount += 1;
            },
          };
          const component = factory(tui, {}, {}, resolveDone);
          customControls.lastComponent = component;
          customControls.closeLast = () => {
            if (component && typeof component.handleInput === "function") {
              component.handleInput("q");
            } else {
              resolveDone();
            }
          };
          return done;
        },
      },
      getContextUsage: () => {
        if (throwOnContextUsage) {
          throw new Error("context usage unavailable");
        }
        return {
          tokens: 1500,
          contextWindow: 200000,
          percent: 0.75,
        };
      },
    },
  };
}

async function runMainScenario(hub, ingestPort, spoolPath) {
  let workerProcess = null;
  try {
    setEnv({
      AGENT_HUB_INGEST_URL: `http://127.0.0.1:${ingestPort}/`,
      AGENT_HUB_INGEST_TOKEN: "test-ingest-token",
      AGENT_HUB_SESSION_ID: "task-session-42",
    });
    const { api, emit } = createFakePi();
    factory(api);
    const { ctx } = createFakeContext();

    await emit(
      "session_start",
      { type: "session_start", reason: "resume" },
      ctx
    );
    // Let the first delivery fail with connection refused so the extension
    // enters its retry path before the real worker ingest endpoint exists.
    await sleep(400);
    workerProcess = await startWorker(hub.wsUrl, ingestPort, spoolPath);

    await emit(
      "session_info_changed",
      { type: "session_info_changed", name: "renamed session" },
      ctx
    );
    await emit("agent_start", { type: "agent_start" }, ctx);
    await emit(
      "tool_execution_start",
      {
        type: "tool_execution_start",
        toolCallId: "call-1",
        toolName: "read",
        args: {
          path: "src/a.cc",
          content: "x".repeat(5000),
          nested: { arr: Array.from({ length: 20 }, (_, index) => index) },
        },
      },
      ctx
    );
    await emit(
      "tool_execution_end",
      {
        type: "tool_execution_end",
        toolCallId: "call-1",
        toolName: "read",
        result: {
          content: [
            { type: "text", text: "hello " + "a".repeat(10000) },
            { type: "image", data: "aGVsbG8=", mimeType: "image/png" },
          ],
        },
        isError: true,
        durationMs: 42,
      },
      ctx
    );
    await emit(
      "message_end",
      {
        type: "message_end",
        message: {
          role: "assistant",
          provider: "anthropic",
          model: "claude-test",
          stopReason: "stop",
          content: [],
          usage: {
            input: 100,
            output: 50,
            cacheRead: 20,
            cacheWrite: 30,
            reasoning: 7,
            totalTokens: 200,
            cost: {
              input: 0.01,
              output: 0.02,
              cacheRead: 0.001,
              cacheWrite: 0.002,
              total: 0.033,
            },
          },
        },
      },
      ctx
    );
    await emit(
      "message_end",
      {
        type: "message_end",
        message: {
          role: "toolResult",
          toolName: "read",
          usage: {
            input: 3,
            output: 4,
            cacheRead: 0,
            cacheWrite: 0,
            totalTokens: 7,
            cost: { total: 0.004 },
          },
        },
      },
      ctx
    );
    await emit(
      "session_compact",
      {
        type: "session_compact",
        reason: "threshold",
        willRetry: true,
        fromExtension: false,
        compactionEntry: {
          tokensBefore: 1200,
          usage: {
            input: 5,
            output: 6,
            cacheRead: 0,
            cacheWrite: 0,
            totalTokens: 11,
            cost: { total: 0.01 },
          },
        },
      },
      ctx
    );
    await emit(
      "agent_settled",
      { type: "agent_settled", aborted: true },
      ctx
    );
    await emit(
      "session_shutdown",
      { type: "session_shutdown", reason: "new" },
      ctx
    );

    const expectedTypes = [
      "session_start",
      "session_info_changed",
      "agent_start",
      "tool_call",
      "tool_result",
      "usage",
      "usage",
      "session_compact",
      "usage",
      "agent_settled",
      "session_shutdown",
    ];
    const events = await waitForEvents(
      hub,
      "task-session-42",
      expectedTypes.length
    );
    for (let i = 0; i < expectedTypes.length; i++) {
      assert.equal(events[i].seq, i + 1);
      assert.equal(events[i].machine_id, "machine-a");
      assert.equal(events[i].session_id, "task-session-42");
      assert.equal(events[i].event_type, expectedTypes[i]);
    }

    const sessionStart = events[0].payload;
    assert.equal(sessionStart.runtime, "pi");
    assert.equal(sessionStart.reason, "resume");
    assert.equal(sessionStart.local_session_id, "pi-local-session-1");
    assert.equal(sessionStart.label, "demo session");
    assert.equal(sessionStart.provider, "anthropic");
    assert.equal(sessionStart.model, "claude-test");
    assert.equal("cwd" in sessionStart, false);
    assert.equal("session_file" in sessionStart, false);
    assert.equal("previous_session_file" in sessionStart, false);

    const infoPayload = events[1].payload;
    assert.equal(infoPayload.runtime, "pi");
    assert.equal(infoPayload.label, "renamed session");
    assert.deepEqual(events[2].payload, {});

    const toolCall = events[3].payload;
    assert.equal(toolCall.tool, "read");
    assert.equal(toolCall.arguments.path, "src/a.cc");
    assert.equal(typeof toolCall.arguments.content, "string");
    assert.equal(toolCall.arguments.content.length <= 1024, true);
    assert.equal(toolCall.arguments.content.length < 5000, true);
    assert.equal(toolCall.arguments.nested.arr.length <= 17, true);
    assert.equal(
      JSON.stringify(toolCall.arguments).length <= 8192,
      true
    );

    const toolResult = events[4].payload;
    assert.equal(toolResult.tool, "read");
    assert.equal(toolResult.content.startsWith("hello "), true);
    assert.equal(toolResult.content.length <= 8192, true);
    assert.equal(toolResult.content.length < 10100, true);
    assert.equal(toolResult.is_error, true);
    assert.equal(toolResult.duration_ms, 42);
    assert.equal(JSON.stringify(toolResult).includes("aGVsbG8="), false);

    const assistantUsage = events[5].payload;
    assert.equal(assistantUsage.runtime, "pi");
    assert.equal(assistantUsage.kind, "assistant");
    assert.equal(assistantUsage.provider, "anthropic");
    assert.equal(assistantUsage.model, "claude-test");
    assert.equal(assistantUsage.stop_reason, "stop");
    assert.equal(assistantUsage.input_tokens, 100);
    assert.equal(assistantUsage.output_tokens, 50);
    assert.equal(assistantUsage.cache_read_tokens, 20);
    assert.equal(assistantUsage.cache_write_tokens, 30);
    assert.equal(assistantUsage.reasoning_tokens, 7);
    assert.equal(assistantUsage.total_tokens, 200);
    assert.equal(assistantUsage.cost_total, 0.033);
    assert.equal(assistantUsage.context_tokens, 1500);
    assert.equal(assistantUsage.context_window, 200000);
    assert.equal(assistantUsage.context_percent, 0.75);
    assert.equal("response_model" in assistantUsage, false);
    assert.equal("thinking_level" in assistantUsage, false);

    const toolUsage = events[6].payload;
    assert.equal(toolUsage.runtime, "pi");
    assert.equal(toolUsage.kind, "tool_result");
    assert.equal(toolUsage.tool, "read");
    assert.equal(toolUsage.input_tokens, 3);
    assert.equal(toolUsage.output_tokens, 4);
    assert.equal(toolUsage.total_tokens, 7);
    assert.equal(toolUsage.cost_total, 0.004);
    assert.equal(toolUsage.context_tokens, 1500);

    const compactPayload = events[7].payload;
    assert.equal(compactPayload.runtime, "pi");
    assert.equal(compactPayload.reason, "threshold");
    assert.equal(compactPayload.will_retry, true);
    assert.equal(compactPayload.from_extension, false);
    assert.equal(compactPayload.tokens_before, 1200);

    const compactUsage = events[8].payload;
    assert.equal(compactUsage.kind, "compaction");
    assert.equal(compactUsage.provider, "anthropic");
    assert.equal(compactUsage.model, "claude-test");
    assert.equal(compactUsage.input_tokens, 5);
    assert.equal(compactUsage.output_tokens, 6);
    assert.equal(compactUsage.total_tokens, 11);
    assert.equal(compactUsage.cost_total, 0.01);

    const settled = events[9].payload;
    assert.equal(settled.aborted, true);

    const shutdown = events[10].payload;
    assert.equal(shutdown.runtime, "pi");
    assert.equal(shutdown.reason, "new");
    assert.equal("target_session_file" in shutdown, false);

    const sessions = await fetchSessions(hub);
    const session = sessions.find(
      (item) =>
        item.machine_id === "machine-a" &&
        item.session_id === "task-session-42"
    );
    assert.ok(session);
    assert.equal(session.runtime, "pi");
    assert.equal(session.label, "renamed session");
    assert.equal(session.working_dir, "");
    assert.equal(session.acked_seq, expectedTypes.length);
  } finally {
    await stopProcess(workerProcess);
  }
}

async function runInboxScenario(hub, ingestPort, spoolPath) {
  setEnv({
    AGENT_HUB_INGEST_URL: `http://127.0.0.1:${ingestPort}`,
    AGENT_HUB_INGEST_TOKEN: "test-ingest-token",
    AGENT_HUB_SESSION_ID: "inbox-session",
  });
  let workerProcess = null;
  try {
    workerProcess = await startWorker(hub.wsUrl, ingestPort, spoolPath);
    const fake = createFakePi();
    factory(fake.api);
    const { ctx } = createFakeContext({ localSessionId: "pi-local-inbox" });
    await fake.emit(
      "session_start",
      { type: "session_start", reason: "startup" },
      ctx
    );
    await waitForEvents(hub, "inbox-session", 1);

    const sendResponse = await fetch(
      `http://127.0.0.1:${ingestPort}/messages`,
      {
        method: "POST",
        headers: {
          Authorization: "Bearer test-ingest-token",
          "Content-Type": "application/json",
        },
        body: JSON.stringify({
          session_id: "sender-session",
          target_machine_id: "machine-a",
          target_session_id: "inbox-session",
          body: "hello from hub",
        }),
      }
    );
    assert.equal(sendResponse.status, 200);
    const sent = await sendResponse.json();
    const messageId = sent.message.id;
    assert.equal(typeof messageId, "number");

    await waitFor(
      () => fake.sentMessages.length >= 1,
      10000,
      "agent message injection"
    );
    assert.equal(fake.sentMessages.length, 1);
    const injection = fake.sentMessages[0];
    assert.equal(injection.message.customType, "agent-hub-message");
    assert.equal(injection.message.display, true);
    assert.equal(injection.options.deliverAs, "steer");
    assert.equal(injection.options.triggerTurn, true);
    assert.match(
      injection.message.content,
      new RegExp(`#${messageId}\\b`)
    );
    assert.match(injection.message.content, /hello from hub/);
    assert.equal(injection.message.details.message_id, messageId);
    assert.equal(injection.message.details.from_machine_id, "machine-a");
    assert.equal(injection.message.details.from_session_id, "sender-session");
    assert.equal(typeof injection.message.details.created_at_ms, "number");

    await waitFor(
      async () => {
        const response = await fetch(`${hub.url}/api/messages`, {
          headers: { Cookie: hub.cookie },
        });
        assert.equal(response.status, 200);
        const messages = await response.json();
        const match = messages.find((item) => item.id === messageId);
        return match && match.state === "consumed" ? match : null;
      },
      10000,
      "agent message consumption"
    );
    const events = await waitForEvents(hub, "inbox-session", 2);
    assert.deepEqual(
      events.map((event) => event.event_type),
      ["session_start", "agent_message"]
    );
    assert.equal(events[1].payload.message_id, messageId);
    assert.equal(events[1].payload.from_machine_id, "machine-a");
    assert.equal(events[1].payload.from_session_id, "sender-session");
    assert.equal(events[1].payload.body, "hello from hub");

    await sleep(700);
    assert.equal(fake.sentMessages.length, 1);

    await fake.emit(
      "session_shutdown",
      { type: "session_shutdown", reason: "quit" },
      ctx
    );
    await waitForEvents(hub, "inbox-session", 3);
  } finally {
    await stopProcess(workerProcess);
  }
}

async function runPanelScenario(hub, ingestPort, spoolPath) {
  setEnv({
    AGENT_HUB_INGEST_URL: `http://127.0.0.1:${ingestPort}`,
    AGENT_HUB_INGEST_TOKEN: "test-ingest-token",
    AGENT_HUB_SESSION_ID: "panel-session",
  });
  let workerProcess = null;
  try {
    workerProcess = await startWorker(hub.wsUrl, ingestPort, spoolPath);
    const fake = createFakePi();
    factory(fake.api);
    const command = fake.commands.get("agent-hub");
    assert.ok(command);
    assert.equal(typeof command.handler, "function");
    const { ctx, customControls } = createFakeContext({
      hasUI: true,
      localSessionId: "pi-local-panel",
    });
    await fake.emit(
      "session_start",
      { type: "session_start", reason: "startup" },
      ctx
    );
    await waitForEvents(hub, "panel-session", 1);

    const commandPromise = command.handler("", ctx);
    const claim = await waitFor(
      () =>
        fake.emittedEvents.find(
          (item) => item.name === "pi-web/v1/claim-ui"
        ),
      2000,
      "pi-web ui claim"
    );
    assert.equal(claim.payload.entry, "./web/agent-hub-card.ts");
    assert.equal(claim.payload.placement, "panel");
    assert.equal(typeof claim.payload.props, "function");
    assert.equal(typeof claim.payload.onMessage, "function");
    let state = claim.payload.props();
    assert.equal(state.enabled, true);
    assert.equal(state.ingest_url, `http://127.0.0.1:${ingestPort}`);
    assert.equal(state.session_id, "panel-session");
    assert.deepEqual(state.messages, []);
    assert.equal(state.status.kind, "idle");
    assert.equal(customControls.calls, 1);
    assert.ok(customControls.lastComponent);

    const sendResponse = await fetch(
      `http://127.0.0.1:${ingestPort}/messages`,
      {
        method: "POST",
        headers: {
          Authorization: "Bearer test-ingest-token",
          "Content-Type": "application/json",
        },
        body: JSON.stringify({
          session_id: "sender-session",
          target_machine_id: "machine-a",
          target_session_id: "panel-session",
          body: "hello panel card",
        }),
      }
    );
    assert.equal(sendResponse.status, 200);
    const inbound = await sendResponse.json();
    await waitFor(
      () => fake.sentMessages.length >= 1,
      10000,
      "panel message injection"
    );
    state = await waitFor(
      () => {
        const current = claim.payload.props();
        return current.messages.length === 1 ? current : null;
      },
      5000,
      "panel recent message"
    );
    assert.equal(state.messages[0].id, inbound.message.id);
    assert.equal(state.messages[0].from_machine_id, "machine-a");
    assert.equal(state.messages[0].from_session_id, "sender-session");
    assert.equal(state.messages[0].body, "hello panel card");
    const rendered = customControls.lastComponent.render(100).join("\n");
    assert.match(rendered, /hello panel card/);
    assert.match(rendered, /panel-session/);

    await claim.payload.onMessage({
      type: "send",
      target_machine_id: "",
      target_session_id: "panel-session",
      body: "missing target",
    });
    state = await waitFor(
      () => {
        const current = claim.payload.props();
        return current.status.kind === "error" ? current : null;
      },
      2000,
      "panel validation error"
    );
    assert.match(state.status.text, /required/i);

    await claim.payload.onMessage({
      type: "send",
      target_machine_id: "machine-a",
      target_session_id: "echo-session",
      body: "hello from panel",
    });
    state = await waitFor(
      () => {
        const current = claim.payload.props();
        return current.status.kind === "ok" ? current : null;
      },
      5000,
      "panel message send"
    );
    assert.match(state.status.text, /queued/i);
    const messagesResponse = await fetch(`${hub.url}/api/messages`, {
      headers: { Cookie: hub.cookie },
    });
    assert.equal(messagesResponse.status, 200);
    const messages = await messagesResponse.json();
    const outbound = messages.find(
      (item) =>
        item.to_machine_id === "machine-a" &&
        item.to_session_id === "echo-session"
    );
    assert.ok(outbound);
    assert.equal(outbound.body, "hello from panel");
    assert.equal(outbound.from_machine_id, "machine-a");
    assert.equal(outbound.from_session_id, "panel-session");
    assert.notEqual(outbound.state, "consumed");

    customControls.closeLast();
    await commandPromise;

    await fake.emit(
      "session_shutdown",
      { type: "session_shutdown", reason: "quit" },
      ctx
    );
    await waitForEvents(hub, "panel-session", 3);
  } finally {
    await stopProcess(workerProcess);
  }
}

async function runLocalSessionScenario(hub, ingestPort, spoolPath) {
  setEnv({
    AGENT_HUB_INGEST_URL: `http://127.0.0.1:${ingestPort}`,
    AGENT_HUB_INGEST_TOKEN: "test-ingest-token",
  });
  let workerProcess = null;
  try {
    workerProcess = await startWorker(hub.wsUrl, ingestPort, spoolPath);
    const { api, emit } = createFakePi();
    factory(api);
    const { ctx } = createFakeContext({
      localSessionId: "pi-local-session-9",
      sessionName: "",
      throwOnContextUsage: true,
    });
    await emit(
      "session_start",
      { type: "session_start", reason: "startup" },
      ctx
    );
    await emit(
      "message_end",
      {
        type: "message_end",
        message: {
          role: "assistant",
          provider: "anthropic",
          model: "claude-test",
          usage: {
            input: 10,
            output: 20,
            cacheRead: 0,
            cacheWrite: 0,
            totalTokens: 30,
            cost: { total: 0.5 },
          },
        },
      },
      ctx
    );
    await emit(
      "session_shutdown",
      { type: "session_shutdown", reason: "quit" },
      ctx
    );
    const events = await waitForEvents(hub, "pi-local-session-9", 3);
    assert.deepEqual(
      events.map((event) => event.event_type),
      ["session_start", "usage", "session_shutdown"]
    );
    assert.equal(events[0].payload.local_session_id, "pi-local-session-9");
    assert.equal(events[1].payload.kind, "assistant");
    assert.equal(events[1].payload.input_tokens, 10);
    assert.equal(events[1].payload.total_tokens, 30);
    assert.equal("context_tokens" in events[1].payload, false);
    const sessions = await fetchSessions(hub);
    const session = sessions.find(
      (item) =>
        item.machine_id === "machine-a" &&
        item.session_id === "pi-local-session-9"
    );
    assert.ok(session);
    assert.equal(session.runtime, "pi");
    assert.equal(session.label, "");
  } finally {
    await stopProcess(workerProcess);
  }
}

async function runInboxAckRetryScenario() {
  const message = {
    id: 7,
    from_machine_id: "machine-b",
    from_session_id: "sender-session",
    to_machine_id: "machine-a",
    to_session_id: "retry-session",
    body: "retry me",
    state: "delivered",
    created_at_ms: 1234,
    delivered_at_ms: 1235,
    consumed_at_ms: null,
  };
  let consumed = false;
  let ackCalls = 0;
  let eventCalls = 0;
  let inboxRequests = 0;
  const server = http.createServer((request, response) => {
    const chunks = [];
    request.on("data", (chunk) => chunks.push(chunk));
    request.on("end", () => {
      const url = new URL(request.url, "http://127.0.0.1");
      const authorized =
        request.headers.authorization === "Bearer test-ingest-token";
      if (url.pathname === "/events" && request.method === "POST") {
        eventCalls += 1;
        response.writeHead(authorized ? 200 : 401, {
          "Content-Type": "application/json",
        });
        response.end(
          authorized
            ? JSON.stringify({ ok: true, session_id: "retry-session", seq: 1 })
            : JSON.stringify({ error: "unauthorized" })
        );
        return;
      }
      if (url.pathname === "/inbox" && request.method === "GET") {
        inboxRequests += 1;
        if (
          !authorized ||
          url.searchParams.get("session_id") !== "retry-session"
        ) {
          response.writeHead(401, { "Content-Type": "application/json" });
          response.end(JSON.stringify({ error: "unauthorized" }));
          return;
        }
        response.writeHead(200, { "Content-Type": "application/json" });
        response.end(
          JSON.stringify({
            ok: true,
            session_id: "retry-session",
            messages: consumed ? [] : [message],
          })
        );
        return;
      }
      if (url.pathname === "/inbox/ack" && request.method === "POST") {
        ackCalls += 1;
        if (!authorized) {
          response.writeHead(401, { "Content-Type": "application/json" });
          response.end(JSON.stringify({ error: "unauthorized" }));
          return;
        }
        if (ackCalls === 1) {
          response.writeHead(500, { "Content-Type": "application/json" });
          response.end(JSON.stringify({ error: "temporary" }));
          return;
        }
        consumed = true;
        response.writeHead(200, { "Content-Type": "application/json" });
        response.end(
          JSON.stringify({
            ok: true,
            message: { ...message, state: "consumed", consumed_at_ms: 2000 },
          })
        );
        return;
      }
      response.writeHead(404, { "Content-Type": "application/json" });
      response.end(JSON.stringify({ error: "not_found" }));
    });
  });
  await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
  const { port } = server.address();
  try {
    setEnv({
      AGENT_HUB_INGEST_URL: `http://127.0.0.1:${port}`,
      AGENT_HUB_INGEST_TOKEN: "test-ingest-token",
      AGENT_HUB_SESSION_ID: "retry-session",
    });
    const fake = createFakePi();
    factory(fake.api);
    const { ctx } = createFakeContext({ localSessionId: "pi-local-retry" });
    await fake.emit(
      "session_start",
      { type: "session_start", reason: "startup" },
      ctx
    );
    await waitFor(
      () => consumed && fake.sentMessages.length >= 1,
      10000,
      "inbox acknowledgement retry"
    );
    await sleep(700);
    assert.equal(fake.sentMessages.length, 1);
    assert.equal(fake.sentMessages[0].message.details.message_id, 7);
    assert.equal(ackCalls, 2);
    assert.ok(inboxRequests >= 2);
    await fake.emit(
      "session_shutdown",
      { type: "session_shutdown", reason: "quit" },
      ctx
    );
    await waitFor(() => eventCalls >= 2, 5000, "extension event delivery");
  } finally {
    await new Promise((resolve) => server.close(resolve));
  }
}

class FakeElement {
  constructor(tag) {
    this.tagName = tag.toUpperCase();
    this.className = "";
    this.textContent = "";
    this.children = [];
    this.parentNode = null;
    this.hidden = false;
    this.disabled = false;
    this.value = "";
    this.type = "";
    this.placeholder = "";
    this.autocomplete = "";
    this.spellcheck = false;
    this.rows = 0;
    this.listeners = new Map();
    this.attributes = new Map();
  }
  appendChild(child) {
    if (child.parentNode) child.parentNode.removeChild(child);
    child.parentNode = this;
    this.children.push(child);
    return child;
  }
  append(...nodes) {
    for (const node of nodes) this.appendChild(node);
  }
  removeChild(child) {
    const index = this.children.indexOf(child);
    if (index >= 0) this.children.splice(index, 1);
    child.parentNode = null;
    return child;
  }
  remove() {
    if (this.parentNode) this.parentNode.removeChild(this);
  }
  get firstChild() {
    return this.children.length > 0 ? this.children[0] : null;
  }
  addEventListener(type, listener) {
    const list = this.listeners.get(type) ?? [];
    list.push(listener);
    this.listeners.set(type, list);
  }
  dispatch(type, event) {
    for (const listener of this.listeners.get(type) ?? []) {
      listener(event);
    }
  }
  setAttribute(name, value) {
    this.attributes.set(name, String(value));
  }
  allText() {
    let text = this.textContent;
    for (const child of this.children) text += "\n" + child.allText();
    return text;
  }
  findAll(tag) {
    const matches = [];
    const wanted = tag.toUpperCase();
    for (const child of this.children) {
      if (child.tagName === wanted) matches.push(child);
      matches.push(...child.findAll(tag));
    }
    return matches;
  }
}

async function runWebCardScenario() {
  const previousDocument = globalThis.document;
  const head = new FakeElement("head");
  globalThis.document = {
    head,
    createElement(tag) {
      return new FakeElement(tag);
    },
  };
  try {
    const sent = [];
    let cancelled = false;
    const container = new FakeElement("div");
    const initial = {
      el: container,
      props: {
        enabled: false,
        ingest_url: "http://127.0.0.1:8788",
        session_id: "s1",
        reason: "ingest token missing",
        messages: [],
        status: { kind: "idle", text: "" },
      },
      send(message) {
        sent.push(message);
        return true;
      },
      cancel() {
        cancelled = true;
        return true;
      },
    };
    const instance = cardFactory(initial);
    assert.equal(container.children.length, 1);
    const root = container.children[0];
    let text = root.allText();
    assert.match(text, /ingest token missing/);
    assert.match(text, /Disabled/);
    assert.match(text, /No messages received/);
    const sendButton = root
      .findAll("button")
      .find((button) => button.textContent === "Send message");
    assert.ok(sendButton);
    assert.equal(sendButton.disabled, true);

    instance.update({
      ...initial,
      props: {
        enabled: true,
        ingest_url: "http://127.0.0.1:8788",
        session_id: "s1",
        reason: "",
        messages: [
          {
            id: 9,
            from_machine_id: "machine-b",
            from_session_id: "sender-session",
            body: "hello web card",
            created_at_ms: 1234,
          },
        ],
        status: { kind: "ok", text: "Message queued (#9)." },
      },
    });
    text = root.allText();
    assert.match(text, /Enabled/);
    assert.match(text, /hello web card/);
    assert.match(text, /Message queued/);
    const inputs = root.findAll("input");
    const bodyInput = root.findAll("textarea")[0];
    assert.equal(inputs.length, 2);
    assert.ok(bodyInput);
    assert.equal(inputs[0].disabled, false);
    assert.equal(sendButton.disabled, false);
    inputs[0].value = "machine-b";
    inputs[1].value = "target-session";
    bodyInput.value = "outbound body";
    root.findAll("form")[0].dispatch("submit", { preventDefault() {} });
    assert.deepEqual(sent, [
      {
        type: "send",
        target_machine_id: "machine-b",
        target_session_id: "target-session",
        body: "outbound body",
      },
    ]);
    const closeButton = root
      .findAll("button")
      .find((button) => button.textContent === "Close");
    assert.ok(closeButton);
    closeButton.dispatch("click", {});
    assert.equal(cancelled, true);
    assert.equal(head.children.length, 1);
    instance.dispose();
    assert.equal(head.children.length, 0);
  } finally {
    if (previousDocument === undefined) {
      delete globalThis.document;
    } else {
      globalThis.document = previousDocument;
    }
  }
}

async function runDisabledScenarios() {
  setEnv({
    AGENT_HUB_INGEST_URL: "http://127.0.0.1:8788",
    AGENT_HUB_INGEST_TOKEN: "",
  });
  const missingToken = createFakePi();
  factory(missingToken.api);
  const missingCtx = createFakeContext({ hasUI: true });
  await missingToken.emit(
    "session_start",
    { type: "session_start", reason: "startup" },
    missingCtx.ctx
  );
  assert.equal(missingCtx.notifications.length, 1);
  assert.equal(missingCtx.notifications[0].type, "warning");
  const missingCommand = missingToken.commands.get("agent-hub");
  assert.ok(missingCommand);
  const missingPanelPromise = missingCommand.handler("", missingCtx.ctx);
  const missingClaim = await waitFor(
    () =>
      missingToken.emittedEvents.find(
        (item) => item.name === "pi-web/v1/claim-ui"
      ),
    2000,
    "disabled pi-web ui claim"
  );
  const missingPanel = missingClaim.payload.props();
  assert.equal(missingPanel.enabled, false);
  assert.match(missingPanel.reason, /AGENT_HUB_INGEST_TOKEN/);
  missingCtx.customControls.closeLast();
  await missingPanelPromise;

  const originalError = console.error;
  const logged = [];
  console.error = (...args) => {
    logged.push(args.join(" "));
  };
  try {
    const headless = createFakePi();
    factory(headless.api);
    const headlessCtx = createFakeContext({ hasUI: false });
    await headless.emit(
      "session_start",
      { type: "session_start", reason: "startup" },
      headlessCtx.ctx
    );
    assert.equal(logged.length, 1);
    assert.equal(logged[0].includes("test-ingest-token"), false);
  } finally {
    console.error = originalError;
  }

  setEnv({
    AGENT_HUB_INGEST_URL: "http://example.com:8788",
    AGENT_HUB_INGEST_TOKEN: "test-ingest-token",
  });
  const remoteUrl = createFakePi();
  factory(remoteUrl.api);
  const remoteCtx = createFakeContext({ hasUI: true });
  await remoteUrl.emit(
    "session_start",
    { type: "session_start", reason: "startup" },
    remoteCtx.ctx
  );
  assert.equal(remoteCtx.notifications.length, 1);
  assert.equal(remoteCtx.notifications[0].type, "warning");

  setEnv({
    AGENT_HUB_INGEST_URL: "https://127.0.0.1:8788",
    AGENT_HUB_INGEST_TOKEN: "test-ingest-token",
  });
  const httpsUrl = createFakePi();
  factory(httpsUrl.api);
  const httpsCtx = createFakeContext({ hasUI: true });
  await httpsUrl.emit(
    "session_start",
    { type: "session_start", reason: "startup" },
    httpsCtx.ctx
  );
  assert.equal(httpsCtx.notifications.length, 1);
  assert.equal(httpsCtx.notifications[0].type, "warning");
}

const tempDir = fs.mkdtempSync(path.join(os.tmpdir(), "agent-hub-pi-"));
let hub = null;
try {
  await runWebCardScenario();
  await runDisabledScenarios();
  await runInboxAckRetryScenario();
  hub = await startHub(tempDir);
  const ingestPort = await pickFreePort();
  const spoolPath = path.join(tempDir, "worker.spool");
  await runMainScenario(hub, ingestPort, spoolPath);
  await runLocalSessionScenario(hub, ingestPort, spoolPath);
  const inboxIngestPort = await pickFreePort();
  const inboxSpoolPath = path.join(tempDir, "worker-inbox.spool");
  await runInboxScenario(hub, inboxIngestPort, inboxSpoolPath);
  const panelIngestPort = await pickFreePort();
  const panelSpoolPath = path.join(tempDir, "worker-panel.spool");
  await runPanelScenario(hub, panelIngestPort, panelSpoolPath);
  console.log("pi extension tests passed");
} finally {
  for (const key of envKeys) {
    if (savedEnv[key] === undefined) {
      delete process.env[key];
    } else {
      process.env[key] = savedEnv[key];
    }
  }
  if (hub !== null) {
    await stopProcess(hub.processInfo);
  }
  fs.rmSync(tempDir, { recursive: true, force: true, maxRetries: 5 });
}
