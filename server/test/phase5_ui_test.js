// Phase 5 server tests: session checklist (todo.add/toggle/del + persistence), zone.deny_access, vst.suggest_bounce.
"use strict";

const assert = require("assert");
const fs = require("fs");
const os = require("os");
const path = require("path");
const { spawn } = require("child_process");
const WebSocket = require("ws");

const PORT = 18795;
const BASE = `ws://127.0.0.1:${PORT}`;
const PERSIST_DIR = fs.mkdtempSync(path.join(os.tmpdir(), "flcoop-p5-"));
const BLOB_DIR = fs.mkdtempSync(path.join(os.tmpdir(), "flcoop-p5-blobs-"));

let srv = null;
function startServer() {
  return new Promise((resolve, reject) => {
    srv = spawn(process.execPath, [path.join(__dirname, "..", "dist", "server.js")], {
      env: { ...process.env, PORT: String(PORT), FLIM_PERSIST_DIR: PERSIST_DIR, FLIM_BLOB_DIR: BLOB_DIR },
      stdio: ["ignore", "pipe", "pipe"],
    });
    let out = "";
    const onData = (b) => {
      out += b.toString();
      if (out.includes("listening on")) {
        srv.stdout.off("data", onData);
        resolve();
      }
    };
    srv.stdout.on("data", onData);
    srv.on("error", reject);
    setTimeout(() => reject(new Error("server start timeout: " + out)), 8000);
  });
}

function stopServer() {
  return new Promise((resolve) => {
    if (!srv) return resolve();
    srv.once("exit", () => { srv = null; resolve(); });
    srv.kill();
  });
}

function connect() {
  return new Promise((resolve, reject) => {
    const ws = new WebSocket(BASE);
    const q = [];
    const waiters = [];
    ws.on("message", (raw) => {
      const m = JSON.parse(raw.toString());
      for (let i = 0; i < waiters.length; i++) {
        if (waiters[i].pred(m)) {
          const w = waiters.splice(i, 1)[0];
          clearTimeout(w.tm);
          w.resolve(m);
          return;
        }
      }
      q.push(m);
    });
    ws.next = (pred, ms = 3000) => new Promise((res, rej) => {
      for (let i = 0; i < q.length; i++) {
        if (pred(q[i])) return res(q.splice(i, 1)[0]);
      }
      const tm = setTimeout(() => rej(new Error("timeout waiting for msg")), ms);
      waiters.push({ pred, resolve: res, tm });
    });
    ws.sendJson = (o) => ws.send(JSON.stringify(o));
    ws.on("open", () => resolve(ws));
    ws.on("error", reject);
  });
}

function ok(name) { console.log("PASS ", name); }

(async () => {
  try {
    await startServer();

    const host = await connect();
    host.sendJson({ t: "host", user: { id: "h1", name: "Leo", color: "#3DC8FF" }, password: "pw", caps: ["coop.delta"] });
    const hw = await host.next((m) => m.t === "welcome");
    assert.strictEqual(hw.session, "01");
    ok("Host opens session 01");

    const bob = await connect();
    bob.sendJson({ t: "join", session: "01", user: { id: "m1", name: "Bob", color: "#F59E0B" }, password: "pw", caps: ["coop.delta"] });
    const bw = await bob.next((m) => m.t === "welcome");
    assert.strictEqual(bw.role, "member");
    const bState = await bob.next((m) => m.t === "coop_state");
    assert.deepStrictEqual(bState.todos, []);
    ok("Bob receives initial todos=[]");

    // Checklist add / toggle / del
    host.sendJson({ t: "coop", action: "todo.add", data: { text: "Mixar grave do drop" } });
    const d1 = await bob.next((m) => m.t === "coop_delta" && m.op === "todo.update");
    await host.next((m) => m.t === "coop_delta" && m.op === "todo.update");
    assert.strictEqual(d1.data.length, 1);
    assert.strictEqual(d1.data[0].text, "Mixar grave do drop");
    assert.strictEqual(d1.data[0].done, false);
    const todoId = d1.data[0].id;
    ok("todo.add creates item and broadcasts todo.update");

    bob.sendJson({ t: "coop", action: "todo.toggle", data: { id: todoId } });
    const d2 = await host.next((m) => m.t === "coop_delta" && m.op === "todo.update");
    assert.strictEqual(d2.data[0].done, true);
    assert.strictEqual(d2.data[0].doneBy, "Bob");
    ok("todo.toggle marks item done with doneBy");

    host.sendJson({ t: "coop", action: "todo.add", data: { text: "Exportar stems" } });
    const d3 = await bob.next((m) => m.t === "coop_delta" && m.op === "todo.update" && m.data.length === 2);
    const todoId2 = d3.data[1].id;
    // Member cannot delete host's todo item
    bob.sendJson({ t: "coop", action: "todo.del", data: { id: todoId2 } });
    await new Promise((r) => setTimeout(r, 100));
    host.sendJson({ t: "coop", action: "todo.del", data: { id: todoId2 } });
    const d4 = await bob.next((m) => m.t === "coop_delta" && m.op === "todo.update" && m.data.length === 1);
    assert.strictEqual(d4.data[0].id, todoId);
    ok("todo.del restricts deletion to author or leader and broadcasts todo.update");

    // zone.deny_access
    host.sendJson({ t: "coop", action: "zone.toggle_pat", data: { pat: 2 } });
    const zUpd = await bob.next((m) => m.t === "coop_delta" && m.op === "zone.update");
    const zId = zUpd.data[0].id;
    bob.sendJson({ t: "coop", action: "zone.request_access", data: { id: zId } });
    const zReq = await host.next((m) => m.t === "coop_fx" && m.kind === "zone_request");
    assert.strictEqual(zReq.zoneId, zId);
    host.sendJson({ t: "coop", action: "zone.deny_access", data: { id: zId, targetId: "m1" } });
    const zDen = await bob.next((m) => m.t === "coop_fx" && m.kind === "zone_denied");
    assert.strictEqual(zDen.zoneId, zId);
    ok("zone.deny_access notifies requester via coop_fx zone_denied");

    // vst.suggest_bounce
    host.sendJson({ t: "coop", action: "vst.suggest_bounce", data: { plugin: "Serum", forUser: "Bob" } });
    const bounceChat = await bob.next((m) => m.t === "coop_delta" && m.op === "chat.add");
    assert(bounceChat.data.text.includes("Serum") && bounceChat.data.text.includes("Bob"));
    ok("vst.suggest_bounce broadcasts bounce suggestion to chat");

    host.close();
    bob.close();
    await new Promise((r) => setTimeout(r, 250));
    await stopServer();
    fs.rmSync(PERSIST_DIR, { recursive: true, force: true });
    fs.rmSync(BLOB_DIR, { recursive: true, force: true });
    process.exit(0);
  } catch (e) {
    console.error("FAIL:", e);
    await stopServer();
    try { fs.rmSync(PERSIST_DIR, { recursive: true, force: true }); } catch {}
    try { fs.rmSync(BLOB_DIR, { recursive: true, force: true }); } catch {}
    process.exit(1);
  }
})();
