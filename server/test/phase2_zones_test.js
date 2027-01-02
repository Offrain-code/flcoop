// Phase 2 regression tests: Unified Locked Zones (CoopZone)
// 1) Create pl_range, pl_rect, pat zones + broadcast via coop_delta & coop_state
// 2) Overlap validation: reject conflicting peer zones (zone_conflict), allow parallel tracks at same bars
// 3) Per-user limit (max 4 simultaneous zones -> zone_limit)
// 4) Real enforcement on relayOp: block notes/clips ops in peer's zone (zone_locked), allow outside
// 5) zone.request_access notifies owner via coop_fx (kind: "zone_request")
// 6) zone.release (owner/host only), zone.release_all, auto-release on disconnect, idle timeout
const fs = require("fs");
const os = require("os");
const path = require("path");
const WebSocket = require("ws");
const { spawn } = require("child_process");

const PORT = 8096;
const BASE = `ws://localhost:${PORT}`;
const BLOB_DIR = path.join(os.tmpdir(), `flcoop-phase2-test-${process.pid}`);

const srv = spawn(process.execPath, [path.join(__dirname, "..", "dist", "server.js")], {
  env: {
    ...process.env,
    PORT: String(PORT),
    FLIM_OWNER_KEY: "",
    FLIM_PASSWORD: "",
    FLIM_MAX_CONNS_PER_IP: "100",
    FLIM_ZONE_IDLE_MS: "250",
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

function client(name, idOverride) {
  const ws = new WebSocket(BASE);
  const c = { ws, name, msgs: [], closed: false, user: { id: idOverride || ("id-" + name), name } };
  ws.on("message", (m) => c.msgs.push(JSON.parse(m.toString())));
  ws.on("close", () => { c.closed = true; });
  c.open = new Promise((r) => ws.on("open", r));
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
  return c;
}

function makeClipB64(pos, len, track1Based) {
  const buf = Buffer.alloc(0x50, 0);
  buf.writeInt32LE(pos, 0);
  buf.writeInt32LE(len, 8);
  buf.writeUInt16LE(500 - track1Based, 12);
  return buf.toString("base64");
}

(async () => {
  for (let i = 0; i < 40; i++) {
    try {
      const probe = new WebSocket(BASE);
      await new Promise((res, rej) => { probe.once("open", res); probe.once("error", rej); });
      probe.close();
      break;
    } catch { await sleep(100); }
  }

  const host = client("Host", "u-host");
  const bob = client("Bob", "u-bob");
  await host.open;
  host.send({ t: "host", user: host.user, password: "pw", caps: ["notes.merge", "coop.delta"] });
  const hw = await host.wait((m) => m.t === "welcome");
  ok(Boolean(hw && hw.session), "Host opens session");

  await bob.open;
  bob.send({ t: "join", session: hw.session, password: "pw", user: bob.user, caps: ["notes.merge", "coop.delta"] });
  const bw = await bob.wait((m) => m.t === "welcome");
  const bState = await bob.wait((m) => m.t === "coop_state");
  ok(Boolean(bw && bState && Array.isArray(bState.zones)), "Bob joins and receives coop_state.zones");

  // 1) Create pl_rect (Host: Tracks 1-4, bars 0..1536) & verify zone.update delta
  host.clear(); bob.clear();
  host.send({ t: "coop", action: "zone.create", data: { scope: "pl_rect", arr: 0, barStart: 0, barEnd: 1536, trackStart: 1, trackEnd: 4 } });
  const z1Delta = await bob.wait((m) => m.t === "coop_delta" && m.op === "zone.update");
  const z1 = z1Delta && z1Delta.data.find((z) => z.scope === "pl_rect");
  ok(Boolean(z1 && z1.ownerId === "u-host" && z1.trackStart === 1 && z1.trackEnd === 4), "Host creates pl_rect and Bob receives zone.update");

  // 2) Parallel tracks at SAME bars allowed (Bob: Tracks 5-8, bars 0..1536)
  bob.clear(); host.clear();
  bob.send({ t: "coop", action: "zone.create", data: { scope: "pl_rect", arr: 0, barStart: 0, barEnd: 1536, trackStart: 5, trackEnd: 8 } });
  const z2Delta = await host.wait((m) => m.t === "coop_delta" && m.op === "zone.update" && m.data.length === 2);
  ok(Boolean(z2Delta), "Bob can lock Tracks 5-8 at the same bars as Host's Tracks 1-4");

  // 3) Overlapping zone rejected with zone_conflict
  bob.clear();
  bob.send({ t: "coop", action: "zone.create", data: { scope: "pl_range", arr: 0, barStart: 384, barEnd: 1152 } });
  const conflict = await bob.wait((m) => m.t === "error" && m.code === "zone_conflict");
  ok(Boolean(conflict && conflict.zoneId === z1.id && conflict.ownerName === "Host"), "Overlapping pl_range rejected with zone_conflict + ownerName");

  // 4) Enforcement: Bob editing Track 2 inside Host's pl_rect -> zone_locked & NOT relayed
  bob.clear(); host.clear();
  bob.send({ t: "op", op: { kind: "clips.part", arr: 0, grp: 500 - 2, t0: 384, t1: 768, data: makeClipB64(384, 384, 2) } });
  const lockedErr = await bob.wait((m) => m.t === "error" && m.code === "zone_locked");
  await sleep(120);
  const leakedToHost = host.msgs.find((m) => m.t === "op" && m.op.kind === "clips.part");
  ok(Boolean(lockedErr && lockedErr.zoneId === z1.id && !leakedToHost), "clips.part inside peer's pl_rect is rejected (zone_locked) and not relayed");

  // 5) Enforcement: Bob editing Track 2 OUTSIDE bars (bar 1536..1920) -> ALLOWED
  bob.clear(); host.clear();
  bob.send({ t: "op", op: { kind: "clips.part", arr: 0, grp: 500 - 2, t0: 1536, t1: 1920, data: makeClipB64(1536, 384, 2) } });
  const okClip = await host.wait((m) => m.t === "op" && m.op.kind === "clips.part");
  ok(Boolean(okClip), "clips.part on same track outside zone bars is allowed and relayed");

  // 6) Pattern lock (zone.toggle_pat) + notes.merge enforcement
  host.clear(); bob.clear();
  host.send({ t: "coop", action: "zone.toggle_pat", data: { pat: 3 } });
  const zPatDelta = await bob.wait((m) => m.t === "coop_delta" && m.op === "zone.update" && m.data.some((z) => z.scope === "pat" && z.pat === 3));
  const zPat = zPatDelta && zPatDelta.data.find((z) => z.scope === "pat" && z.pat === 3);
  ok(Boolean(zPat), "Host locks Pattern 3 via zone.toggle_pat");

  bob.clear(); host.clear();
  bob.send({ t: "op", op: { kind: "notes.merge", pat: 3, data: "AAAA" } });
  const patErr = await bob.wait((m) => m.t === "error" && m.code === "zone_locked");
  ok(Boolean(patErr && patErr.zoneId === zPat.id), "notes.merge on locked Pattern 3 rejected with zone_locked");

  // 7) zone.request_access notifies owner via coop_fx
  host.clear();
  bob.send({ t: "coop", action: "zone.request_access", data: { id: zPat.id } });
  const reqFx = await host.wait((m) => m.t === "coop_fx" && m.kind === "zone_request" && m.zoneId === zPat.id);
  ok(Boolean(reqFx && reqFx.by === "Bob"), "zone.request_access notifies owner via coop_fx");

  // 8) Limit of 4 zones per user -> 5th rejected with zone_limit
  host.clear();
  host.send({ t: "coop", action: "zone.toggle_pat", data: { pat: 4 } });
  host.send({ t: "coop", action: "zone.toggle_pat", data: { pat: 5 } });
  await host.wait((m) => m.t === "coop_delta" && m.op === "zone.update" && m.data.filter((z) => z.ownerId === "u-host").length === 4);
  host.send({ t: "coop", action: "zone.toggle_pat", data: { pat: 6 } });
  const limErr = await host.wait((m) => m.t === "error" && m.code === "zone_limit");
  ok(Boolean(limErr), "5th simultaneous zone by same user rejected with zone_limit");

  // 9) Idle timeout marks zone idle=true, and owner activity clears idle=false
  host.clear();
  const idleUpd = await host.wait((m) => m.t === "coop_delta" && m.op === "zone.update" && m.data.some((z) => z.id === zPat.id && z.idle === true), 6500);
  ok(Boolean(idleUpd), "Inactive zone transitions to idle=true after FLIM_ZONE_IDLE_MS");

  host.clear();
  host.send({ t: "op", op: { kind: "notes.merge", pat: 3, data: "BBBB" } });
  const activeUpd = await host.wait((m) => m.t === "coop_delta" && m.op === "zone.update" && m.data.some((z) => z.id === zPat.id && z.idle === false));
  ok(Boolean(activeUpd), "Owner edit in idle zone clears idle back to false");

  // 10) Auto-release on disconnect
  host.clear();
  bob.ws.close();
  const afterBobLeft = await host.wait((m) => m.t === "coop_delta" && m.op === "zone.update" && !m.data.some((z) => z.ownerId === "u-bob"));
  ok(Boolean(afterBobLeft), "Disconnecting peer's zones are automatically released");

  // 11) zone.release_all
  host.clear();
  host.send({ t: "coop", action: "zone.release_all", data: {} });
  const cleared = await host.wait((m) => m.t === "coop_delta" && m.op === "zone.update" && m.data.length === 0);
  ok(Boolean(cleared), "zone.release_all releases all zones owned by caller");

  host.ws.close();
  try { srv.kill(); } catch {}
  process.exit(failed ? 1 : 0);
})();
