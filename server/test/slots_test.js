// Self-hosted session & security tests:
// - Single-session self-hosted server (slot 01) with & without FLIM_PASSWORD
// - Password/slot validation, duplicate user ID protection, member cap (8), brute-force cap (8)
// - Per-IP connection cap (12), pre-session 32 KB payload cap (DoS protection)
// - Blob auth isolation & file size limit (413)
// - Note editing mode (lock default vs merge capability gate)
const crypto = require("crypto");
const fs = require("fs");
const http = require("http");
const os = require("os");
const path = require("path");
const WebSocket = require("ws");
const { spawn } = require("child_process");

const tmpDirs = [];
const servers = [
  { PORT: "8099", FLIM_MAX_CONNS_PER_IP: "500", FLIM_LEADER_GRACE_MS: "0" },
  { PORT: "8098" }, // default MAX_CONNS_PER_IP=12
  { PORT: "8096", FLIM_PASSWORD: "hk", FLIM_MAX_CONNS_PER_IP: "500", FLIM_LEADER_GRACE_MS: "0" },
  { PORT: "8094", FLIM_BLOB_FILE_MAX: "1000", FLIM_MAX_CONNS_PER_IP: "500", FLIM_LEADER_GRACE_MS: "0" },
  { PORT: "8093", FLIM_MAX_CONNS_PER_IP: "500", FLIM_LEADER_GRACE_MS: "0" },
].map((env, i) => {
  const dir = path.join(os.tmpdir(), `flcoop-slots-test-${process.pid}-${i}`);
  tmpDirs.push(dir);
  return spawn(process.execPath, [path.join(__dirname, "..", "dist", "server.js")], {
    env: { ...process.env, FLIM_OWNER_KEY: "", FLIM_PASSWORD: "", ...env, FLIM_BLOB_DIR: dir },
    stdio: "ignore",
  });
});

process.on("exit", () => {
  servers.forEach((s) => { try { s.kill(); } catch {} });
  tmpDirs.forEach((d) => { try { fs.rmSync(d, { recursive: true, force: true }); } catch {} });
});

const BASE = "ws://localhost:8099";
let failed = 0;
const ok = (c, what) => { console.log(`${c ? "PASS" : "FAIL"}  ${what}`); if (!c) failed++; };
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

function client(name, base = BASE) {
  const ws = new WebSocket(base);
  const c = { ws, name, msgs: [], closed: null };
  ws.on("message", (m) => c.msgs.push(JSON.parse(m.toString())));
  ws.on("close", (code) => (c.closed = code));
  ws.on("error", () => {});
  c.open = new Promise((r) => ws.on("open", r));
  c.send = (o) => ws.send(JSON.stringify(o));
  c.user = { id: "id-" + name, name };
  c.wait = async (pred, ms = 3000) => {
    const t = Date.now();
    while (Date.now() - t < ms) { const m = c.msgs.find(pred); if (m) return m; await sleep(20); }
    return null;
  };
  return c;
}
async function host(name, pw, owner, base) {
  const c = client(name, base); await c.open;
  c.send({ t: "host", user: c.user, password: pw, ...(owner !== undefined ? { owner } : {}) });
  c.welcome = await c.wait((m) => m.t === "welcome" || m.t === "error");
  return c;
}
async function join(name, session, pw, id, base) {
  const c = client(name, base); await c.open;
  if (id) c.user.id = id;
  c.send({ t: "join", user: c.user, session, password: pw });
  c.welcome = await c.wait((m) => m.t === "welcome" || m.t === "error");
  return c;
}
function req(method, urlPath, key, body, port = 8099) {
  return new Promise((res) => {
    const r = http.request(
      { host: "127.0.0.1", port, method, path: urlPath, headers: { "x-flim-key": key, ...(body ? { "content-length": body.length } : {}) } },
      (resp) => { let d = ""; resp.on("data", (x) => (d += x)); resp.on("end", () => res({ status: resp.statusCode, body: d })); },
    );
    if (body) r.write(body);
    r.end();
  });
}

(async () => {
  await sleep(1000);

  // 1. Self-hosted single slot (01) + joining + validation
  const h1 = await host("H1", "pw1");
  ok(h1.welcome.t === "welcome" && h1.welcome.session === "01" && h1.welcome.ends_in === 0 && /^[0-9a-f]{64}$/.test(h1.welcome.blob),
     "first host gets slot 01 with 64-hex blob key and no time limit");
  const second = await host("H2", "pw2");
  ok(second.welcome.code === "full", "second host refused when slot 01 is active");

  const wrong = await join("W", "01", "pw2");
  ok(wrong.welcome.t === "error" && wrong.welcome.code === "bad_password", "wrong session password refused");
  const nos = await join("N", "02", "pw1");
  ok(nos.welcome.code === "no_session", "unknown slot 02: no_session");
  const j1 = await join("J1", "1", "pw1");
  ok(j1.welcome.session === "01", "join '1' normalizes to 01");
  const dup = await join("D", "01", "pw1", "id-H1");
  ok(dup.welcome.code === "id_in_use", "duplicate user id refused (cannot impersonate leader)");

  // 2. Ops, locks, snapshots & late joiner
  h1.msgs.length = 0; j1.msgs.length = 0;
  h1.send({ t: "op", op: { kind: "param.set", id: 1, v: 111 } });
  h1.send({ t: "lock_acquire", key: "chan:1" });
  h1.send({ t: "snapshot", flp: "SESSION1" });
  h1.send({ t: "project_swap", flp: "SWAP1" });
  await sleep(300);
  ok(j1.msgs.some((m) => m.t === "op" && m.op.v === 111), "op reaches session member");
  const j1b = await join("J1b", "01", "pw1");
  const snap = j1b.msgs.find((m) => m.t === "snapshot");
  ok(snap && snap.flp === "SWAP1", "late joiner receives latest snapshot");

  // 3. Blobs auth & cleanup on session end
  const data = Buffer.from("sample data of session 01");
  const hex = crypto.createHash("sha256").update(data).digest("hex");
  ok((await req("PUT", "/blob/" + hex, h1.welcome.blob, data)).status === 201, "01 uploads a blob");
  ok((await req("GET", "/blob/" + hex, j1.welcome.blob)).body === data.toString(), "01 member fetches it");
  ok((await req("GET", "/blob/" + hex, "0".repeat(64))).status === 401, "unknown key: 401");
  ok((await req("GET", "/blob/" + hex, "")).status === 401, "no key: 401");

  h1.ws.close();
  await sleep(300);
  ok(j1.closed === 4000, "member closed when leader left (grace=0)");
  ok((await req("GET", "/blob/" + hex, j1.welcome.blob)).status === 401, "old blob key invalidated after session ended");
  const new1 = await host("NEW1", "q");
  ok(new1.welcome.session === "01", "slot 01 reused cleanly");
  ok((await req("HEAD", "/blob/" + hex, new1.welcome.blob)).status === 404, "new session cannot see previous session's blobs");

  // 4. Member cap (8) + brute force cap
  const mem = [];
  for (let i = 0; i < 7; i++) mem.push(await join("M" + i, "01", "q"));
  ok(mem.every((c) => c.welcome.t === "welcome"), "7 members join 01 (8 people total)");
  const ninth = await join("M9", "01", "q");
  ok(ninth.welcome.code === "session_full", "9th person refused with session_full");

  let last;
  for (let i = 0; i < 9; i++) last = await join("BF" + i, "01", "guess" + i);
  ok(last.welcome.code === "too_many_attempts", "9th wrong password from one IP: too_many_attempts");

  // 5. Pre-session payload cap (32 KB DoS protection)
  {
    const dos = client("DOS", "ws://localhost:8093");
    await dos.open;
    dos.ws.send(JSON.stringify({ t: "host", user: dos.user, password: "p", pad: "A".repeat(40 * 1024) }));
    const err = await dos.wait((m) => m.t === "error");
    ok(Boolean(err && err.code === "bad_request"), "pre-session frame > 32 KB refused before JSON.parse");
    dos.ws.close();
  }

  // 6. Per-IP connection cap (:8098 default 12)
  {
    const cs = [];
    for (let i = 0; i < 13; i++) {
      const w = new WebSocket("ws://localhost:8098");
      const c = { ws: w, msgs: [], closed: null };
      w.on("message", (m) => c.msgs.push(JSON.parse(m.toString())));
      w.on("close", (code) => (c.closed = code));
      w.on("error", () => {});
      await new Promise((r) => w.on("open", r));
      cs.push(c);
    }
    await sleep(300);
    ok(cs.slice(0, 12).every((c) => c.closed === null), "12 connections from one IP stay open");
    ok(cs[12].closed === 4001 && cs[12].msgs.some((m) => m.code === "too_many_connections"), "13th: too_many_connections");
    cs.forEach((c) => { try { c.ws.close(); } catch {} });
  }

  // 7. Self-hosted with FLIM_PASSWORD (:8096)
  {
    const P = "ws://localhost:8096";
    const nok = await host("S0", "sp", undefined, P);
    ok(nok.welcome.code === "owner_required", "FLIM_PASSWORD set: hosting without it refused");
    const bad = await host("S1", "sp", "nope", P);
    ok(bad.welcome.code === "bad_owner", "FLIM_PASSWORD set: wrong server password refused");
    const sh = await host("S2", "sp", "hk", P);
    ok(sh.welcome.session === "01" && sh.welcome.ends_in === 0, "FLIM_PASSWORD set: valid key hosts 01");
    const sj = await join("SJ", "01", "sp", undefined, P);
    ok(sj.welcome.t === "welcome", "member joins password-protected server with session password");
    sh.ws.close(); sj.ws.close();
  }

  // 8. Upload file size limit (:8094 FLIM_BLOB_FILE_MAX=1000)
  {
    const D = "ws://localhost:8094";
    const dh = await host("DH", "dp", undefined, D);
    const big = Buffer.alloc(2000, 1), small = Buffer.alloc(900, 2);
    const hb = crypto.createHash("sha256").update(big).digest("hex"), hs = crypto.createHash("sha256").update(small).digest("hex");
    ok((await req("PUT", "/blob/" + hb, dh.welcome.blob, big, 8094)).status === 413, "file over upload limit refused (413)");
    ok((await req("PUT", "/blob/" + hs, dh.welcome.blob, small, 8094)).status === 201, "file under upload limit stored (201)");
    dh.ws.close();
  }

  // 9. Note editing mode (:8093 lock vs merge)
  {
    const N = "ws://localhost:8093";
    const lh = await host("NL", "np", undefined, N);
    ok(lh.welcome.t === "welcome" && lh.welcome.notes === "lock", "notes: lock by default");
    const l2 = await join("NL2", lh.welcome.session, "np", undefined, N);
    ok(l2.welcome.notes === "lock", "notes: plain member joins lock session");
    lh.ws.close(); l2.ws.close();
    await sleep(250);

    const mc = client("NM", N); await mc.open;
    mc.send({ t: "host", user: mc.user, password: "mp", notes: "merge" });
    mc.welcome = await mc.wait((m) => m.t === "welcome" || m.t === "error");
    ok(mc.welcome.notes === "merge", "notes: host picks merge");
    const old = await join("NO", mc.welcome.session, "mp", undefined, N);
    ok(old.welcome.code === "notes_merge", "notes: merge session refuses member without notes.merge cap");
    const nj = client("NJ", N); await nj.open;
    nj.send({ t: "join", user: nj.user, session: mc.welcome.session, password: "mp", caps: ["notes.merge"] });
    nj.welcome = await nj.wait((m) => m.t === "welcome" || m.t === "error");
    ok(nj.welcome.t === "welcome" && nj.welcome.notes === "merge", "notes: merge-capable member joins");
    mc.ws.close(); nj.ws.close();
    await sleep(250);

    const odd = client("NX", N); await odd.open;
    odd.send({ t: "host", user: odd.user, password: "xp", notes: "nonsense" });
    odd.welcome = await odd.wait((m) => m.t === "welcome" || m.t === "error");
    ok(odd.welcome.notes === "lock", "notes: unknown mode falls back to lock");
    odd.ws.close();
  }

  console.log(failed ? `\n${failed} FAILED` : "\nall passed");
  process.exit(failed ? 1 : 0);
})();
