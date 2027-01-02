// Phase 1 regression tests: blobs.ts (P0-01 ReadStream error safety, P1-07 async eviction & .tmp cleanup)
const crypto = require("crypto");
const fs = require("fs");
const http = require("http");
const os = require("os");
const path = require("path");
const WebSocket = require("ws");
const { spawn } = require("child_process");

const PORT = 8093;
const BASE_WS = `ws://localhost:${PORT}`;
const BLOB_DIR = path.join(os.tmpdir(), `flcoop-blobs-test-${process.pid}`);

const srv = spawn(process.execPath, [path.join(__dirname, "..", "dist", "server.js")], {
  env: {
    ...process.env,
    PORT: String(PORT),
    FLIM_OWNER_KEY: "",
    FLIM_PASSWORD: "",
    FLIM_MAX_CONNS_PER_IP: "100",
    FLIM_BLOB_DIR: BLOB_DIR,
    FLIM_BLOB_SESSION_MAX: String(256 * 1024),
    FLIM_BLOB_STORE_MAX: String(256 * 1024),
  },
  stdio: "ignore",
});
let srvExited = false;
srv.on("exit", () => { srvExited = true; });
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

function hostSession(name) {
  return new Promise((resolve, reject) => {
    const ws = new WebSocket(BASE_WS);
    ws.on("error", reject);
    ws.on("open", () => {
      ws.send(JSON.stringify({ t: "host", user: { id: "id-" + name, name }, password: "p1" }));
    });
    ws.on("message", (raw) => {
      const m = JSON.parse(raw.toString());
      if (m.t === "welcome") resolve({ ws, blobKey: m.blob });
    });
  });
}

(async () => {
  await sleep(1000);

  const { ws, blobKey } = await hostSession("HostA");
  ok(Boolean(blobKey && blobKey.length === 64), "host received 64-hex blobKey");

  // 1. Basic PUT + HEAD + GET + /blobs/missing
  const data1 = crypto.randomBytes(64 * 1024);
  const hex1 = crypto.createHash("sha256").update(data1).digest("hex");
  const put1 = await httpReq("PUT", `/blob/${hex1}`, { "x-flim-key": blobKey, "content-length": data1.length }, data1);
  ok(put1.status === 201, "PUT /blob/:hex stores blob (201)");

  const head1 = await httpReq("HEAD", `/blob/${hex1}`, { "x-flim-key": blobKey });
  ok(head1.status === 200, "HEAD /blob/:hex returns 200");

  const get1 = await httpReq("GET", `/blob/${hex1}`, { "x-flim-key": blobKey });
  ok(get1.status === 200 && get1.body.equals(data1), "GET /blob/:hex returns exact bytes");

  const miss = await httpReq("POST", "/blobs/missing", { "x-flim-key": blobKey }, `${hex1}\n${"a".repeat(64)}\n`);
  ok(miss.status === 200 && miss.body.toString().trim() === "a".repeat(64), "POST /blobs/missing reports only missing hashes");

  // 2. P1-07: Aborted PUT cleans up .tmp file
  const abortData = crypto.randomBytes(128 * 1024);
  const abortHex = crypto.createHash("sha256").update(abortData).digest("hex");
  await new Promise((resolve) => {
    const req = http.request({
      hostname: "127.0.0.1",
      port: PORT,
      method: "PUT",
      path: `/blob/${abortHex}`,
      headers: { "x-flim-key": blobKey, "content-length": abortData.length },
    });
    req.on("error", () => resolve());
    req.write(abortData.subarray(0, 16 * 1024));
    setTimeout(() => { req.destroy(); resolve(); }, 80);
  });
  await sleep(250);
  const sessionDir = path.join(BLOB_DIR, crypto.createHash("sha256").update(blobKey).digest("hex").slice(0, 32));
  const leftovers = fs.existsSync(sessionDir) ? fs.readdirSync(sessionDir).filter((f) => f.startsWith(".")) : [];
  ok(leftovers.length === 0, "aborted PUT leaves zero orphaned .tmp files");

  // 3. P0-01: Concurrent GET while blob file is deleted / session ends must not crash server
  const data2 = crypto.randomBytes(128 * 1024);
  const hex2 = crypto.createHash("sha256").update(data2).digest("hex");
  await httpReq("PUT", `/blob/${hex2}`, { "x-flim-key": blobKey, "content-length": data2.length }, data2);

  const gets = [];
  for (let i = 0; i < 8; i++) {
    gets.push(httpReq("GET", `/blob/${hex2}`, { "x-flim-key": blobKey }).catch(() => ({ status: 0 })));
  }
  // Delete the file and end session concurrently with active GETs
  try { fs.unlinkSync(path.join(sessionDir, hex2)); } catch {}
  ws.send(JSON.stringify({ t: "bye" }));
  await Promise.all(gets);
  await sleep(250);

  const health = await httpReq("GET", "/health");
  ok(!srvExited && health.status === 200, "server stays alive after concurrent GET + file delete/dropBlobs");

  // 4. Phase 0: inFlightBytes prevents concurrent PUTs from exceeding STORE_MAX (256 KB)
  const { ws: ws2, blobKey: blobKey2 } = await hostSession("HostB");
  const bigA = crypto.randomBytes(160 * 1024);
  const hexA = crypto.createHash("sha256").update(bigA).digest("hex");
  const bigB = crypto.randomBytes(160 * 1024);
  const hexB = crypto.createHash("sha256").update(bigB).digest("hex");

  let secondStatus = 0;
  await new Promise((resolve) => {
    const reqA = http.request({
      hostname: "127.0.0.1",
      port: PORT,
      method: "PUT",
      path: `/blob/${hexA}`,
      headers: { "x-flim-key": blobKey2, "content-length": bigA.length },
    });
    reqA.on("error", () => {});
    reqA.write(bigA.subarray(0, 16 * 1024));
    setTimeout(async () => {
      const resB = await httpReq("PUT", `/blob/${hexB}`, { "x-flim-key": blobKey2, "content-length": bigB.length }, bigB);
      secondStatus = resB.status;
      reqA.destroy();
      resolve();
    }, 80);
  });
  ok(secondStatus === 507, "concurrent PUT exceeding STORE_MAX with inFlightBytes refused with 507");

  await sleep(150);
  const afterRelease = await httpReq("PUT", `/blob/${hexB}`, { "x-flim-key": blobKey2, "content-length": bigB.length }, bigB);
  ok(afterRelease.status === 201, "inFlightBytes released after aborted PUT allows subsequent 160KB upload");
  ws2.send(JSON.stringify({ t: "bye" }));

  // 5. Phase 1A: storeBlobBuffer reserves inFlightBytes before any await (no TOCTOU window)
  const directDir = path.join(os.tmpdir(), `flcoop-blobs-direct-${process.pid}`);
  process.env.FLIM_BLOB_DIR = directDir;
  process.env.FLIM_BLOB_STORE_MAX = String(256 * 1024);
  process.env.FLIM_BLOB_SESSION_MAX = String(256 * 1024);
  const { storeBlobBuffer, dropBlobs } = require("../dist/blobs");
  const directKey = "b".repeat(64);
  const buf1 = crypto.randomBytes(160 * 1024);
  const buf2 = crypto.randomBytes(160 * 1024);
  const [r1, r2] = await Promise.all([storeBlobBuffer(directKey, buf1), storeBlobBuffer(directKey, buf2)]);
  const succeeded = [r1, r2].filter(Boolean);
  ok(succeeded.length === 1, "concurrent storeBlobBuffer calls exceeding STORE_MAX admit only one (no TOCTOU)");

  // Cache hit must also release inFlightBytes cleanly in finally
  dropBlobs(directKey);
  await sleep(50);
  const smallBuf = crypto.randomBytes(96 * 1024);
  const s1 = await storeBlobBuffer(directKey, smallBuf);
  const hit = await storeBlobBuffer(directKey, smallBuf);
  ok(Boolean(s1 && hit && hit.hash === s1.hash), "storeBlobBuffer cache hit returns metadata");
  const extraBuf = crypto.randomBytes(128 * 1024);
  const extraRes = await storeBlobBuffer(directKey, extraBuf);
  ok(Boolean(extraRes && extraRes.size === extraBuf.length), "inFlightBytes released on cache hit allows subsequent 128KB store");
  dropBlobs(directKey);
  await sleep(50);
  try { fs.rmSync(directDir, { recursive: true, force: true }); } catch {}

  srv.kill();
  process.exit(failed ? 1 : 0);
})();
