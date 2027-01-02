// Phase 1A regression tests:
// 1) Ring buffer fast-resume (lastSeq replay without snapshot reload)
// 2) .flp compressed over /blob/<sha256> (both direct hash and legacy inline -> gzipped blob)
// 3) 2-tier rate-limit (excess `cur` silently dropped without 4008 disconnect)
// 4) Host drop survival (auto-promotion of longest-connected peer after grace period)
// 5) Incremental coop_delta broadcasts (with full coop_state on join and sync)
const crypto = require("crypto");
const fs = require("fs");
const http = require("http");
const os = require("os");
const path = require("path");
const zlib = require("zlib");
const WebSocket = require("ws");
const { spawn } = require("child_process");

const PORT = 8095;
const BASE = `ws://localhost:${PORT}`;
const BLOB_DIR = path.join(os.tmpdir(), `flcoop-phase1a-test-${process.pid}`);

const srv = spawn(process.execPath, [path.join(__dirname, "..", "dist", "server.js")], {
  env: {
    ...process.env,
    PORT: String(PORT),
    FLIM_OWNER_KEY: "",
    FLIM_PASSWORD: "",
    FLIM_MAX_CONNS_PER_IP: "100",
    FLIM_LEADER_GRACE_MS: "700",
    FLIM_BLOB_DIR: BLOB_DIR,
  },
  stdio: "ignore",
});
process.on("exit", () => {
  try { srv.kill(); } catch {}
  try { fs.rmSync(BLOB_DIR, { recursive: true, force: true }); } catch {}
});

let failed = 0;
const ok = (c, what) => { console.log(`${c ? "PASS" : "FAIL"}  ${what}`); if (!c) failed++; };
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

function httpReq(method, urlPath, headers = {}, body = null) {
  return new Promise((resolve, reject) => {
    const req = http.request({ hostname: "127.0.0.1", port: PORT, method, path: urlPath, headers }, (res) => {
      const chunks = [];
      res.on("data", (c) => chunks.push(c));
      res.on("end", () => resolve({ status: res.statusCode, body: Buffer.concat(chunks) }));
      res.on("error", reject);
    });
    req.on("error", reject);
    if (body) req.write(body);
    req.end();
  });
}

function client(name, idOverride) {
  const ws = new WebSocket(BASE);
  const c = { ws, name, msgs: [], closed: false, closeCode: 0, user: { id: idOverride || ("id-" + name), name } };
  ws.on("message", (m) => c.msgs.push(JSON.parse(m.toString())));
  ws.on("close", (code) => { c.closed = true; c.closeCode = code; });
  c.open = new Promise((r) => ws.on("open", r));
  c.send = (o) => ws.send(JSON.stringify(o));
  c.wait = async (pred, ms = 3500) => {
    const t = Date.now();
    while (Date.now() - t < ms) {
      const hit = c.msgs.find(pred);
      if (hit) return hit;
      await sleep(20);
    }
    return null;
  };
  c.waitLast = async (pred, ms = 3500) => {
    const t = Date.now();
    while (Date.now() - t < ms) {
      for (let i = c.msgs.length - 1; i >= 0; i--) if (pred(c.msgs[i])) return c.msgs[i];
      await sleep(20);
    }
    return null;
  };
  return c;
}

(async () => {
  await sleep(1000);

  // ---- 1 & 2: Host opens session, uploads gzipped .flp to /blob/<sha256> ----
  const host = client("Host"); await host.open;
  host.send({ t: "host", user: host.user, password: "pw", caps: ["coop.delta", "flp.blob"] });
  const hw = await host.wait((m) => m.t === "welcome");
  ok(Boolean(hw && hw.role === "leader" && hw.blob), "host opened session");

  const flpRaw = Buffer.from("FLhd" + "A".repeat(4096));
  const flpGz = zlib.gzipSync(flpRaw);
  const flpHash = crypto.createHash("sha256").update(flpGz).digest("hex");
  const putRes = await httpReq("PUT", `/blob/${flpHash}`, { "x-flim-key": hw.blob, "content-length": flpGz.length }, flpGz);
  ok(putRes.status === 201, "host uploaded gzipped .flp to /blob/:hash (201)");
  host.send({ t: "snapshot", flpHash, flpSize: flpGz.length, compressed: true });

  // Peer1 joins with flp.blob + coop.delta
  const p1 = client("Peer1"); await p1.open;
  p1.send({ t: "join", user: p1.user, session: "01", password: "pw", caps: ["coop.delta", "flp.blob"] });
  const p1w = await p1.wait((m) => m.t === "welcome");
  const p1snap = await p1.wait((m) => m.t === "snapshot");
  ok(Boolean(p1snap && p1snap.flp === null && p1snap.flpHash === flpHash && p1snap.compressed === true), "member with flp.blob received flpHash reference instead of inline base64");

  const dl = await httpReq("GET", `/blob/${p1snap.flpHash}`, { "x-flim-key": p1w.blob });
  const gunzipped = zlib.gunzipSync(dl.body);
  ok(dl.status === 200 && gunzipped.equals(flpRaw), "member fetched and gunzipped exact .flp bytes from /blob/:hash");

  // Peer2 joins later (for auto-promotion ordering test later)
  await sleep(60);
  const p2 = client("Peer2"); await p2.open;
  p2.send({ t: "join", user: p2.user, session: "01", password: "pw", caps: ["coop.delta", "flp.blob"] });
  await p2.wait((m) => m.t === "welcome");

  // ---- 1: Ring buffer fast-resume ----
  host.send({ t: "op", op: { kind: "param.set", id: 1, v: 10 } });
  const op1 = await p1.wait((m) => m.t === "op" && m.op.id === 1);
  ok(Boolean(op1 && op1.seq >= 1), "peer1 received op1");
  const p1LastSeq = op1.seq;
  const p1Resume = p1w.resume;

  // Disconnect peer1, send 3 musical ops + 2 cur ops while peer1 is offline
  p1.ws.close();
  await sleep(100);
  host.send({ t: "op", op: { kind: "cur", x: 1, y: 2 } });
  host.send({ t: "op", op: { kind: "note.add", id: 2 } });
  host.send({ t: "op", op: { kind: "cur", x: 3, y: 4 } });
  host.send({ t: "op", op: { kind: "note.add", id: 3 } });
  host.send({ t: "op", op: { kind: "param.set", id: 4 } });
  await sleep(100);

  // Reconnect peer1 with resume + lastSeq
  const p1Back = client("Peer1", p1.user.id); await p1Back.open;
  p1Back.send({
    t: "join", user: p1Back.user, session: "01", password: "",
    resume: p1Resume, lastSeq: p1LastSeq, epoch: p1w.epoch, caps: ["coop.delta", "flp.blob"],
  });
  const p1BackW = await p1Back.wait((m) => m.t === "welcome");
  await sleep(150);
  const replayedOps = p1Back.msgs.filter((m) => m.t === "op");
  const gotSnapOnResume = p1Back.msgs.some((m) => m.t === "snapshot");
  ok(Boolean(p1BackW && p1BackW.replayed === true && !gotSnapOnResume), "fast-resume skips snapshot reload when lastSeq is within ring buffer");
  ok(
    replayedOps.length === 3 && replayedOps.map((m) => m.op.id).join(",") === "2,3,4",
    "fast-resume replays exact missed non-cursor ops in order",
  );

  // ---- 3: 2-tier rate-limit (cur burst silently dropped, no 4008) ----
  const p2CurBefore = p2.msgs.filter((m) => m.t === "op" && m.op.kind === "cur").length;
  for (let i = 0; i < 300; i++) {
    p1Back.send({ t: "op", op: { kind: "cur", x: i, y: i } });
  }
  p1Back.send({ t: "op", op: { kind: "note.add", id: 99 } });
  const op99 = await p2.wait((m) => m.t === "op" && m.op.id === 99);
  await sleep(100);
  const p2CurAfter = p2.msgs.filter((m) => m.t === "op" && m.op.kind === "cur").length;
  const curDelivered = p2CurAfter - p2CurBefore;
  ok(!p1Back.closed && Boolean(op99), "excess cur burst does not disconnect client (4008) and musical ops still pass");
  ok(curDelivered > 0 && curDelivered < 300, `cur bucket dropped excess cursor events silently (delivered ${curDelivered}/300)`);

  // ---- 5: Incremental coop_delta broadcasts ----
  const statesBefore = p2.msgs.filter((m) => m.t === "coop_state").length;
  p1Back.send({ t: "coop", action: "chat.send", data: { text: "hello delta" } });
  const chatDelta = await p2.wait((m) => m.t === "coop_delta" && m.op === "chat.add");
  p1Back.send({ t: "coop", action: "note.add", data: { w: "pl", p: 1, x: 384, y: 1, text: "drop here" } });
  const noteAddDelta = await p2.wait((m) => m.t === "coop_delta" && m.op === "note.add");
  p1Back.send({ t: "coop", action: "note.del", data: { id: noteAddDelta && noteAddDelta.data.id } });
  const noteDelDelta = await p2.wait((m) => m.t === "coop_delta" && m.op === "note.del");
  const statesAfter = p2.msgs.filter((m) => m.t === "coop_state").length;
  ok(Boolean(chatDelta && chatDelta.data.text === "hello delta" && noteAddDelta && noteDelDelta), "coop.delta client receives incremental chat.add, note.add and note.del");
  ok(statesAfter === statesBefore, "coop.delta client receives zero redundant full coop_state broadcasts");

  p2.send({ t: "coop", action: "sync" });
  const syncState = await p2.waitLast((m) => m.t === "coop_state" && m.chat.some((c) => c.text === "hello delta"));
  ok(Boolean(syncState), "coop action=sync still delivers full coop_state on demand");

  // ---- 4: Host drop survival (auto-promotion after grace period) ----
  // p2 joined earlier than p1Back (p1 reconnected later), so p2 has the smallest joinedAt
  host.ws.terminate();
  const promoted = await p2.wait((m) => m.t === "role_change" && m.role === "leader", 2500);
  ok(Boolean(promoted && promoted.resume), "longest-connected peer auto-promoted to leader after host grace timeout");
  const leaderLeft = p2.msgs.some((m) => m.t === "leader_left");
  ok(!leaderLeft && !p2.closed && !p1Back.closed, "session survives host drop without leader_left disconnect");

  // Verify new leader can execute project_swap with inline flp -> converted to gzipped blob for flp.blob peer
  const newFlpB64 = Buffer.from("FLhdNEWPROJECT1234567890").toString("base64");
  p2.send({ t: "project_swap", flp: newFlpB64 });
  const swapMsg = await p1Back.wait((m) => m.t === "project_swap");
  ok(Boolean(swapMsg && swapMsg.flpHash && swapMsg.compressed === true), "new leader project_swap delivers compressed flpHash to flp.blob peer");

  srv.kill();
  process.exit(failed ? 1 : 0);
})();
