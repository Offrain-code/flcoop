// Phase 4 regression tests: Checkpoints, Sync Play & Optional Session Persistence (FLIM_PERSIST_DIR)
const fs = require("fs");
const os = require("os");
const path = require("path");
const WebSocket = require("ws");
const { spawn } = require("child_process");

const PORT = 8097;
const BASE = `ws://localhost:${PORT}`;
const PERSIST_DIR = path.join(os.tmpdir(), `flcoop-phase4-persist-${process.pid}`);
const BLOB_DIR = path.join(os.tmpdir(), `flcoop-phase4-blobs-${process.pid}`);

const srv = spawn(process.execPath, [path.join(__dirname, "..", "dist", "server.js")], {
  env: {
    ...process.env,
    PORT: String(PORT),
    FLIM_PUBLIC: "0",
    FLIM_OWNER_KEY: "",
    FLIM_PASSWORD: "",
    FLIM_LEADER_GRACE_MS: "0",
    FLIM_MAX_CONNS_PER_IP: "100",
    FLIM_BLOB_DIR: BLOB_DIR,
    FLIM_PERSIST_DIR: PERSIST_DIR,
  },
  stdio: "ignore",
});
process.on("exit", () => {
  try { srv.kill(); } catch {}
  try { fs.rmSync(PERSIST_DIR, { recursive: true, force: true }); } catch {}
  try { fs.rmSync(BLOB_DIR, { recursive: true, force: true }); } catch {}
});

let failed = 0;
const ok = (c, what) => { console.log(`${c ? "PASS" : "FAIL"}  ${what}`); if (!c) failed++; };
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

function client(name, idOverride) {
  const ws = new WebSocket(BASE);
  const c = { ws, name, msgs: [], closed: false, user: { id: idOverride || ("id-" + name), name } };
  ws.on("message", (m) => c.msgs.push(JSON.parse(m.toString())));
  ws.on("close", () => { c.closed = true; });
  c.open = new Promise((res, rej) => {
    ws.once("open", res);
    ws.once("error", rej);
  });
  ws.on("error", () => {});
  c.send = (o) => ws.send(JSON.stringify(o));
  c.wait = async (pred, ms = 4000) => {
    const t = Date.now();
    while (Date.now() - t < ms) {
      const hit = c.msgs.find(pred);
      if (hit) return hit;
      await sleep(20);
    }
    return null;
  };
  c.clear = () => { c.msgs.length = 0; };
  c.close = () => { try { ws.close(); } catch {} };
  return c;
}

async function waitServer() {
  for (let i = 0; i < 60; i++) {
    try {
      const c = client("probe");
      await c.open;
      c.close();
      return;
    } catch { await sleep(80); }
  }
  throw new Error("server failed to start");
}

(async () => {
  await waitServer();

  // 1) Host opens session + Bob joins
  const host = client("Host");
  await host.open;
  host.send({ t: "host", user: host.user, password: "pw", caps: ["coop.delta", "flp.blob"] });
  const hw = await host.wait((m) => m.t === "welcome");
  ok(hw && hw.session === "01", "Host opens session 01");

  const bob = client("Bob");
  await bob.open;
  bob.send({ t: "join", user: bob.user, session: "01", password: "pw", caps: ["coop.delta", "flp.blob"] });
  const bw = await bob.wait((m) => m.t === "welcome");
  const bState = await bob.wait((m) => m.t === "coop_state");
  ok(bw && bState && Array.isArray(bState.checkpoints) && bState.syncPlay === false, "Bob receives initial checkpoints=[] and syncPlay=false");

  // 2) Add chat + note, then save checkpoint v01
  host.send({ t: "coop", action: "chat.send", data: { text: "antes do drop" } });
  await bob.wait((m) => m.t === "coop_delta" && m.op === "chat.add");
  host.clear(); bob.clear();

  const fakeFlp = Buffer.from("FLhd\x06\x00\x00\x00fake-flp-checkpoint-v1").toString("base64");
  host.send({ t: "coop", action: "checkpoint.save", data: { label: "Antes do drop", flp: fakeFlp } });
  const cpDelta = await bob.wait((m) => m.t === "coop_delta" && m.op === "checkpoint.update" && Array.isArray(m.data) && m.data.length === 1);
  ok(cpDelta && cpDelta.data[0].version === "v01" && cpDelta.data[0].label === "Antes do drop", "checkpoint.save creates v01 and broadcasts checkpoint.update");

  // Wait briefly for async gzip blob storage
  await sleep(120);
  const cpId = cpDelta.data[0].id;

  // 3) Member cannot restore checkpoint
  bob.clear();
  bob.send({ t: "coop", action: "checkpoint.restore", data: { id: cpId } });
  const notLeader = await bob.wait((m) => m.t === "error" && m.code === "not_leader");
  ok(!!notLeader, "Non-host checkpoint.restore rejected with not_leader");

  // 4) Host restores checkpoint -> BOTH Host and Bob receive project_swap
  host.clear(); bob.clear();
  host.send({ t: "coop", action: "checkpoint.restore", data: { id: cpId } });
  const swapBob = await bob.wait((m) => m.t === "project_swap");
  const swapHost = await host.wait((m) => m.t === "project_swap");
  ok(!!swapBob && (!!swapBob.flpHash || !!swapBob.flp) && !!swapHost && (!!swapHost.flpHash || !!swapHost.flp),
     "Host checkpoint.restore broadcasts project_swap to both host and members");

  // 5) Sync Play: ignored when off, propagated when on, debounced against ping-pong
  bob.clear();
  host.send({ t: "coop", action: "transport.sync", data: { playing: true, bar: 17 } });
  await sleep(120);
  ok(!bob.msgs.some((m) => m.t === "coop_fx" && m.kind === "transport"), "transport.sync ignored when Sync Play is off");

  host.clear(); bob.clear();
  host.send({ t: "coop", action: "syncplay.toggle", data: { enabled: true } });
  const spOn = await bob.wait((m) => m.t === "coop_delta" && m.op === "syncplay.update" && m.data && m.data.enabled === true);
  ok(!!spOn, "syncplay.toggle enables Sync Play and broadcasts syncplay.update");

  bob.clear(); host.clear();
  host.send({ t: "coop", action: "transport.sync", data: { playing: true, bar: 17 } });
  const tr = await bob.wait((m) => m.t === "coop_fx" && m.kind === "transport" && m.playing === true && m.bar === 17);
  ok(!!tr, "transport.sync relays coop_fx transport when Sync Play is on");

  // Immediate opposing transport from Bob within 250ms debounce is suppressed
  host.clear();
  bob.send({ t: "coop", action: "transport.sync", data: { playing: false, bar: 17 } });
  await sleep(100);
  ok(!host.msgs.some((m) => m.t === "coop_fx" && m.kind === "transport"), "transport.sync debounces opposing peer within 250ms");

  // After 300ms, Bob's transport goes through
  await sleep(220);
  bob.send({ t: "coop", action: "transport.sync", data: { playing: false, bar: 18 } });
  const tr2 = await host.wait((m) => m.t === "coop_fx" && m.kind === "transport" && m.playing === false && m.bar === 18);
  ok(!!tr2, "transport.sync relays after debounce window");

  // 6) End session -> verify persistence files written -> reopen slot 01 -> verify restored state
  host.send({ t: "bye" });
  host.close();
  bob.close();
  await sleep(250);

  const metaPath = path.join(PERSIST_DIR, "slot-01.json");
  const flpPath = path.join(PERSIST_DIR, "slot-01.flp.gz");
  ok(fs.existsSync(metaPath) && fs.existsSync(flpPath), "FLIM_PERSIST_DIR saved slot-01.json and slot-01.flp.gz on session end");

  const host2 = client("Host2");
  await host2.open;
  host2.send({ t: "host", user: host2.user, password: "pw2", caps: ["coop.delta", "flp.blob"] });
  await host2.wait((m) => m.t === "welcome");
  const st2 = await host2.wait((m) => m.t === "coop_state");
  ok(
    st2 && st2.chat.some((c) => c.text === "antes do drop") &&
    st2.checkpoints.some((cp) => cp.label === "Antes do drop") &&
    st2.syncPlay === true,
    "Reopened session restores persisted chat, checkpoints and syncPlay state"
  );
  host2.close();

  srv.kill();
  process.exit(failed ? 1 : 0);
})().catch((e) => {
  console.error(e);
  srv.kill();
  process.exit(1);
});
