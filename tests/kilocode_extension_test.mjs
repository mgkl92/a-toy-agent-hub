import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import fs from "node:fs";
import http from "node:http";
import { createRequire } from "node:module";
import net from "node:net";
import os from "node:os";
import path from "node:path";

const integrationDir = process.argv[2];
const hubBin = process.argv[3];
const workerBin = process.argv[4];
if (!integrationDir || !hubBin || !workerBin) {
  console.error(
    "usage: node kilocode_extension_test.mjs <integrations/kilocode> <agent_hubd> <agent_worker>"
  );
  process.exit(2);
}

const require = createRequire(import.meta.url);
const Module = require("node:module");
const client = require(path.join(path.resolve(integrationDir), "client.js"));

assert.equal(
  client.normalizeLoopbackOrigin("http://127.0.0.1:8788/"),
  "http://127.0.0.1:8788"
);
assert.equal(
  client.normalizeLoopbackOrigin("http://localhost:8788"),
  "http://localhost:8788"
);
assert.equal(client.normalizeLoopbackOrigin("http://127.0.0.1:8788/attach"), null);
assert.equal(client.normalizeLoopbackOrigin("https://127.0.0.1:8788"), null);
assert.equal(client.normalizeLoopbackOrigin("http://example.com:8788"), null);
assert.equal(client.normalizeLoopbackOrigin("http://user:pw@127.0.0.1:8788"), null);
assert.equal(client.normalizeLoopbackOrigin(""), null);

{
  const body = "x".repeat(300 * 1024);
  const server = http.createServer((request, response) => {
    assert.equal(request.url, "/inbox?session_id=big%20session");
    response.setHeader("Content-Type", "application/json");
    response.end(
      JSON.stringify({
        ok: true,
        session_id: "big session",
        messages: [{ id: 1, body }],
      })
    );
  });
  await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
  try {
    const port = server.address().port;
    const inbox = await client.fetchInbox({
      baseUrl: `http://127.0.0.1:${port}`,
      token: "test-token",
      sessionId: "big session",
    });
    assert.equal(inbox.messages.length, 1);
    assert.equal(inbox.messages[0].body.length, body.length);
  } finally {
    await new Promise((resolve) => server.close(resolve));
  }
}

const envKeys = [
  "AGENT_HUB_INGEST_URL",
  "AGENT_HUB_INGEST_TOKEN",
  "AGENT_HUB_SESSION_ID",
  "AGENT_HUB_LABEL",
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

async function hubGet(hub, pathname) {
  const response = await fetch(`${hub.url}${pathname}`, {
    headers: { Cookie: hub.cookie },
  });
  assert.equal(response.status, 200);
  return response.json();
}

async function waitForMachineOnline(hub) {
  return waitFor(
    async () => {
      const machines = await hubGet(hub, "/api/machines");
      return machines.find(
        (item) => item.machine_id === "machine-a" && item.online === true
      );
    },
    10000,
    "online worker machine"
  );
}

async function createAttachTask(hub, title) {
  const response = await fetch(`${hub.url}/api/tasks`, {
    method: "POST",
    headers: {
      Cookie: hub.cookie,
      "Content-Type": "application/json",
    },
    body: JSON.stringify({
      title,
      goal: "attached kilocode session task",
      repo: "demo",
      base_ref: "main",
      execution_mode: "attach",
      required_capabilities: ["os:test"],
      path_scope: ["src/**"],
    }),
  });
  assert.equal(response.status, 200);
  const payload = await response.json();
  assert.ok(payload.task);
  assert.equal(payload.task.execution_mode, "attach");
  assert.equal(typeof payload.attach_code, "string");
  assert.ok(payload.attach_code.length > 0);
  return {
    id: payload.task.id,
    attachCode: payload.attach_code,
  };
}

async function fetchEvents(hub, sessionId) {
  const events = await hubGet(
    hub,
    `/api/events?limit=500&machine_id=machine-a&session_id=` +
      encodeURIComponent(sessionId)
  );
  return events.sort((first, second) => first.seq - second.seq);
}

async function postOperatorMessage(hub, targetSessionId, body) {
  const response = await fetch(`${hub.url}/api/messages`, {
    method: "POST",
    headers: {
      Cookie: hub.cookie,
      "Content-Type": "application/json",
    },
    body: JSON.stringify({
      target_machine_id: "machine-a",
      target_session_id: targetSessionId,
      body,
    }),
  });
  assert.equal(response.status, 200);
  const payload = await response.json();
  assert.ok(payload.message);
  return payload.message;
}

async function waitForMessageState(hub, messageId, expectedState) {
  return waitFor(
    async () => {
      const messages = await hubGet(hub, "/api/messages");
      const message = messages.find((item) => item.id === messageId);
      return message && message.state === expectedState ? message : null;
    },
    10000,
    `message #${messageId} state ${expectedState}`
  );
}

function createFakeVscode() {
  const state = {
    config: {
      ingestUrl: "",
      sessionId: "",
      runtime: "kilocode",
      label: "",
      inboxPollMs: 250,
    },
    inputs: [],
    inputPrompts: [],
    quickPickPrompts: [],
    quickPickHandler: null,
    clipboardText: "",
    infoMessages: [],
    errorMessages: [],
    commands: new Map(),
    secrets: new Map(),
    workspaceState: new Map(),
    workspaceFolders: [{ name: "kilocode-demo" }],
    statusBarItem: null,
  };
  const vscode = {
    StatusBarAlignment: { Left: 1, Right: 2 },
    env: {
      clipboard: {
        async writeText(text) {
          state.clipboardText = text;
        },
      },
    },
    workspace: {
      workspaceFolders: state.workspaceFolders,
      getConfiguration(section) {
        assert.equal(section, "agentHub");
        return {
          get(key) {
            return state.config[key];
          },
        };
      },
      onDidChangeConfiguration() {
        return { dispose() {} };
      },
    },
    window: {
      showInputBox(options) {
        state.inputPrompts.push(options);
        const value =
          state.inputs.length > 0 ? state.inputs.shift() : undefined;
        return Promise.resolve(value);
      },
      showQuickPick(items, options) {
        state.quickPickPrompts.push({ items, options });
        const value =
          typeof state.quickPickHandler === "function"
            ? state.quickPickHandler(items)
            : undefined;
        return Promise.resolve(value);
      },
      createStatusBarItem() {
        const item = {
          text: "",
          tooltip: "",
          command: "",
          visible: false,
          disposed: false,
          show() {
            this.visible = true;
          },
          hide() {
            this.visible = false;
          },
          dispose() {
            this.disposed = true;
            this.visible = false;
          },
        };
        state.statusBarItem = item;
        return item;
      },
      showInformationMessage(message) {
        state.infoMessages.push(message);
        return Promise.resolve();
      },
      showErrorMessage(message) {
        state.errorMessages.push(message);
        return Promise.resolve();
      },
    },
    commands: {
      registerCommand(name, handler) {
        state.commands.set(name, handler);
        return { dispose() {} };
      },
    },
  };
  return { vscode, state };
}

function createFakeContext(state) {
  return {
    subscriptions: [],
    secrets: {
      async get(key) {
        return state.secrets.get(key);
      },
      async store(key, value) {
        state.secrets.set(key, value);
      },
      async delete(key) {
        state.secrets.delete(key);
      },
    },
    workspaceState: {
      async get(key) {
        return state.workspaceState.get(key);
      },
      async update(key, value) {
        state.workspaceState.set(key, value);
      },
    },
  };
}

function loadExtension(vscode) {
  const originalLoad = Module._load;
  Module._load = function patchedLoad(request, parent, isMain) {
    if (request === "vscode") {
      return vscode;
    }
    return originalLoad.call(this, request, parent, isMain);
  };
  try {
    const extensionPath = path.join(
      path.resolve(integrationDir),
      "extension.js"
    );
    delete require.cache[require.resolve(extensionPath)];
    return require(extensionPath);
  } finally {
    Module._load = originalLoad;
  }
}

async function waitForTaskRunning(hub, taskId, sessionId) {
  return waitFor(
    async () => {
      const tasks = await hubGet(hub, "/api/tasks");
      const task = tasks.find((item) => item.id === taskId);
      return task &&
        task.state === "running" &&
        task.owner_machine === "machine-a" &&
        task.owner_session === sessionId
        ? task
        : null;
    },
    10000,
    `running task #${taskId}`
  );
}

async function waitForTaskSummary(hub, sessionId, summary, count) {
  return waitFor(
    async () => {
      const events = await fetchEvents(hub, sessionId);
      const summaries = events.filter(
        (event) =>
          event.event_type === "task_summary" &&
          event.payload &&
          event.payload.summary === summary
      );
      return summaries.length >= count ? summaries : null;
    },
    10000,
    `task_summary event ${summary}`
  );
}

const tempDir = fs.mkdtempSync(path.join(os.tmpdir(), "agent-hub-kilocode-"));
let hub = null;
let worker = null;
try {
  hub = await startHub(tempDir);
  const ingestPort = await pickFreePort();
  const spoolPath = path.join(tempDir, "worker.spool");
  worker = await startWorker(hub.wsUrl, ingestPort, spoolPath);
  await waitForMachineOnline(hub);

  const { vscode, state } = createFakeVscode();
  const extension = loadExtension(vscode);
  const context = createFakeContext(state);
  extension.activate(context);
  assert.deepEqual(
    [...state.commands.keys()].sort(),
    [
      "agentHub.attachSession",
      "agentHub.reportTaskSummary",
      "agentHub.sendMessage",
      "agentHub.setIngestToken",
      "agentHub.showInbox",
    ]
  );

  setEnv({
    AGENT_HUB_INGEST_URL: `http://127.0.0.1:${ingestPort}`,
    AGENT_HUB_INGEST_TOKEN: "test-ingest-token",
  });
  const badTask = await createAttachTask(hub, "Reject bad attach code");
  state.config.sessionId = "kilocode-session-2";
  state.inputs.push("not-a-valid-attach-code");
  const errorsBeforeBadAttach = state.errorMessages.length;
  const infoBeforeBadAttach = state.infoMessages.length;
  await state.commands.get("agentHub.attachSession")();
  assert.equal(state.errorMessages.length, errorsBeforeBadAttach + 1);
  assert.equal(state.infoMessages.length, infoBeforeBadAttach);
  assert.match(
    state.errorMessages.at(-1),
    /attach code is invalid or already used/
  );
  const tasksAfterBadAttach = await hubGet(hub, "/api/tasks");
  const pendingTask = tasksAfterBadAttach.find(
    (item) => item.id === badTask.id
  );
  assert.ok(pendingTask);
  assert.equal(pendingTask.state, "pending");
  state.config.sessionId = "";

  const attachTask = await createAttachTask(hub, "Attach Kilocode workspace");
  const promptsBeforeAttach = state.inputPrompts.length;
  const errorsBeforeValidAttach = state.errorMessages.length;
  state.inputs.push("kilocode-session-1", attachTask.attachCode);
  await state.commands.get("agentHub.attachSession")();
  assert.equal(state.inputPrompts.length, promptsBeforeAttach + 2);
  assert.equal(
    state.inputPrompts[promptsBeforeAttach].value,
    "kilocode-kilocode-demo"
  );
  assert.equal(state.inputPrompts[promptsBeforeAttach + 1].password, true);
  assert.equal(
    state.workspaceState.get("agentHub.sessionId"),
    "kilocode-session-1"
  );
  assert.equal(state.errorMessages.length, errorsBeforeValidAttach);
  assert.equal(state.infoMessages.length, 1);
  assert.match(
    state.infoMessages[0],
    new RegExp(`attached session kilocode-session-1 to task #${attachTask.id}`)
  );
  const task = await waitForTaskRunning(
    hub,
    attachTask.id,
    "kilocode-session-1"
  );
  assert.equal(task.execution_mode, "attach");
  assert.equal(task.owner_machine, "machine-a");
  assert.equal(task.branch, `agent/machine-a-${attachTask.id}`);
  const session = await waitFor(
    async () => {
      const current = await hubGet(hub, "/api/sessions");
      return current.find(
        (item) =>
          item.machine_id === "machine-a" &&
          item.session_id === "kilocode-session-1"
      );
    },
    5000,
    "attached kilocode session"
  );
  assert.equal(session.runtime, "kilocode");
  assert.equal(session.label, "kilocode-demo");
  await waitFor(
    async () => {
      const events = await fetchEvents(hub, "kilocode-session-1");
      return events.find(
        (event) =>
          event.event_type === "task_attached" &&
          event.payload.task_id === attachTask.id
      );
    },
    10000,
    "task_attached event for kilocode session"
  );

  const firstSummary = "implemented attach flow; next verify summary event";
  const promptsBeforeSummary = state.inputPrompts.length;
  state.inputs.push(firstSummary);
  await state.commands.get("agentHub.reportTaskSummary")();
  assert.equal(state.inputPrompts.length, promptsBeforeSummary + 1);
  assert.equal(state.errorMessages.length, errorsBeforeValidAttach);
  assert.equal(state.infoMessages.length, 2);
  assert.match(
    state.infoMessages[1],
    /reported task summary for session kilocode-session-1 \(seq \d+\)/
  );
  const summaries = await waitForTaskSummary(
    hub,
    "kilocode-session-1",
    firstSummary,
    1
  );
  assert.equal(summaries[0].payload.runtime, "kilocode");
  assert.equal(summaries[0].payload.label, "kilocode-demo");
  assert.equal(summaries[0].machine_id, "machine-a");
  assert.equal(summaries[0].session_id, "kilocode-session-1");

  delete process.env.AGENT_HUB_INGEST_TOKEN;
  const promptsBeforeMissingToken = state.inputPrompts.length;
  const errorsBeforeMissingToken = state.errorMessages.length;
  await state.commands.get("agentHub.reportTaskSummary")();
  assert.equal(state.inputPrompts.length, promptsBeforeMissingToken);
  assert.equal(state.errorMessages.length, errorsBeforeMissingToken + 1);
  assert.match(state.errorMessages.at(-1), /ingest token is not set/);

  state.inputs.push("test-ingest-token");
  await state.commands.get("agentHub.setIngestToken")();
  assert.equal(state.secrets.get("agentHub.ingestToken"), "test-ingest-token");
  assert.match(state.infoMessages.at(-1), /ingest token saved/);

  const secondSummary = "summary stored through SecretStorage token";
  state.inputs.push(secondSummary);
  await state.commands.get("agentHub.reportTaskSummary")();
  const secretSummaries = await waitForTaskSummary(
    hub,
    "kilocode-session-1",
    secondSummary,
    1
  );
  assert.equal(secretSummaries[0].payload.summary, secondSummary);
  assert.equal(state.errorMessages.length, errorsBeforeMissingToken + 1);

  state.inputs.push("   ");
  await state.commands.get("agentHub.setIngestToken")();
  assert.equal(state.secrets.has("agentHub.ingestToken"), false);
  assert.match(state.infoMessages.at(-1), /cleared ingest token/);

  process.env.AGENT_HUB_INGEST_TOKEN = "test-ingest-token";
  process.env.AGENT_HUB_INGEST_URL = "http://example.com:8788";
  const promptsBeforeRemote = state.inputPrompts.length;
  const errorsBeforeRemote = state.errorMessages.length;
  await state.commands.get("agentHub.reportTaskSummary")();
  assert.equal(state.inputPrompts.length, promptsBeforeRemote);
  assert.equal(state.errorMessages.length, errorsBeforeRemote + 1);
  assert.match(state.errorMessages.at(-1), /loopback origin/);
  process.env.AGENT_HUB_INGEST_URL = `http://127.0.0.1:${ingestPort}`;

  await waitFor(
    () =>
      state.statusBarItem &&
      state.statusBarItem.visible === true &&
      state.statusBarItem.text === "Agent Hub: inbox",
    3000,
    "status bar showing empty inbox"
  );
  const infoBeforeEmptyInbox = state.infoMessages.length;
  const errorsBeforeMessaging = state.errorMessages.length;
  state.quickPickHandler = (items) => items[0];
  await state.commands.get("agentHub.showInbox")();
  assert.equal(state.quickPickPrompts.length, 0);
  assert.equal(state.infoMessages.length, infoBeforeEmptyInbox + 1);
  assert.match(
    state.infoMessages.at(-1),
    /no delivered messages for session kilocode-session-1/
  );
  assert.equal(state.errorMessages.length, errorsBeforeMessaging);

  const inboundBody = "please rerun the tests and report back";
  const inbound = await postOperatorMessage(
    hub,
    "kilocode-session-1",
    inboundBody
  );
  await waitForMessageState(hub, inbound.id, "delivered");
  await waitFor(
    () =>
      state.statusBarItem &&
      state.statusBarItem.text === "Agent Hub: 1 message",
    3000,
    "status bar showing one delivered message"
  );
  const infoBeforeInbox = state.infoMessages.length;
  state.quickPickHandler = (items) =>
    items.find((item) => item.messageId === inbound.id);
  await state.commands.get("agentHub.showInbox")();
  assert.equal(state.quickPickPrompts.length, 1);
  const inboxPrompt = state.quickPickPrompts[0];
  assert.equal(inboxPrompt.items.length, 1);
  assert.match(
    inboxPrompt.items[0].label,
    new RegExp(`#${inbound.id} hub/operator`)
  );
  assert.equal(inboxPrompt.items[0].messageBody, inboundBody);
  assert.equal(state.clipboardText, inboundBody);
  assert.equal(state.infoMessages.length, infoBeforeInbox + 1);
  assert.match(
    state.infoMessages.at(-1),
    new RegExp(`copied message #${inbound.id} and marked it consumed`)
  );
  await waitForMessageState(hub, inbound.id, "consumed");
  await waitFor(
    () =>
      state.statusBarItem &&
      state.statusBarItem.text === "Agent Hub: inbox",
    3000,
    "status bar empty after ack"
  );
  assert.equal(state.errorMessages.length, errorsBeforeMessaging);

  const cancelled = await postOperatorMessage(
    hub,
    "kilocode-session-1",
    "leave this message unread"
  );
  await waitForMessageState(hub, cancelled.id, "delivered");
  await waitFor(
    () =>
      state.statusBarItem &&
      state.statusBarItem.text === "Agent Hub: 1 message",
    3000,
    "status bar showing unread message before cancel"
  );
  const infoBeforeCancel = state.infoMessages.length;
  state.quickPickHandler = () => undefined;
  await state.commands.get("agentHub.showInbox")();
  assert.equal(state.clipboardText, inboundBody);
  assert.equal(state.infoMessages.length, infoBeforeCancel);
  assert.equal(state.statusBarItem.text, "Agent Hub: 1 message");
  const stillDelivered = await waitForMessageState(
    hub,
    cancelled.id,
    "delivered"
  );
  assert.equal(stillDelivered.consumed_at_ms, null);

  const infoBeforeSend = state.infoMessages.length;
  const promptsBeforeSend = state.inputPrompts.length;
  state.quickPickHandler = (items) => items[0];
  state.inputs.push("machine-a", "echo-session-2", "hello from kilocode");
  await state.commands.get("agentHub.sendMessage")();
  assert.equal(state.inputPrompts.length, promptsBeforeSend + 3);
  assert.equal(state.errorMessages.length, errorsBeforeMessaging);
  assert.equal(state.infoMessages.length, infoBeforeSend + 1);
  assert.match(
    state.infoMessages.at(-1),
    /queued message #\d+ to machine-a\/echo-session-2/
  );
  const outbound = await waitFor(
    async () => {
      const messages = await hubGet(hub, "/api/messages");
      return messages.find(
        (item) =>
          item.to_machine_id === "machine-a" &&
          item.to_session_id === "echo-session-2" &&
          item.body === "hello from kilocode"
      );
    },
    5000,
    "outbound kilocode agent message"
  );
  assert.equal(outbound.from_machine_id, "machine-a");
  assert.equal(outbound.from_session_id, "kilocode-session-1");

  extension.deactivate();
  assert.equal(state.statusBarItem.disposed, true);

  console.log("kilocode extension tests passed");
} finally {
  for (const key of envKeys) {
    if (savedEnv[key] === undefined) {
      delete process.env[key];
    } else {
      process.env[key] = savedEnv[key];
    }
  }
  await stopProcess(worker);
  if (hub !== null) {
    await stopProcess(hub.processInfo);
  }
  fs.rmSync(tempDir, { recursive: true, force: true, maxRetries: 5 });
}
