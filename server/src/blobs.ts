// Sample file store: content-addressed by sha256, so a file is uploaded once per session no
// matter how many projects or channel states reference it. Plain HTTP next to the WebSocket:
//   POST /blobs/missing   body: sha256 hex per line  -> the ones not stored, one per line
//   HEAD /blob/<sha256>   200 + content-length | 404
//   GET  /blob/<sha256>   the file
//   PUT  /blob/<sha256>   store (streamed to disk; rejected if the content doesn't hash to <sha256>)
// Auth: header x-flim-key = the session's blob key (sent in `welcome`). Every session has its own
// folder under FLIM_BLOB_DIR (default: <tmp>/flim-blobs), deleted when the session ends: a
// session can neither see, fetch nor evict another session's files. Per session the oldest files
// are evicted above FLIM_BLOB_SESSION_MAX bytes; uploads are refused (507) while all sessions
// together hold FLIM_BLOB_STORE_MAX. On Fly that disk resets when the machine stops: fine,
// clients re-upload what is missing.
import crypto from "crypto";
import fs from "fs";
import http from "http";
import os from "os";
import path from "path";
import { addEgress, egressRefusal } from "./egress";

const ROOT = process.env.FLIM_BLOB_DIR ?? path.join(os.tmpdir(), "flim-blobs");
const FILE_MAX = Number(process.env.FLIM_BLOB_FILE_MAX ?? 2000 * 1024 * 1024);
const SESSION_MAX = Number(process.env.FLIM_BLOB_SESSION_MAX ?? 2500 * 1024 * 1024);
const STORE_MAX = Number(process.env.FLIM_BLOB_STORE_MAX ?? 5 * 1024 * 1024 * 1024);
const HEX = /^[0-9a-f]{64}$/;

// Nothing survives a restart: sessions don't either.
fs.rmSync(ROOT, { recursive: true, force: true });
fs.mkdirSync(ROOT, { recursive: true });

// In-memory byte accounting to avoid synchronous directory scans on the Event Loop.
let totalStoreBytes = 0;
let inFlightBytes = 0;
const dirBytes = new Map<string, number>();

function addDirBytes(dir: string, delta: number): void {
  const prev = dirBytes.get(dir) ?? 0;
  const next = Math.max(0, prev + delta);
  if (next === 0) dirBytes.delete(dir);
  else dirBytes.set(dir, next);
  totalStoreBytes = Math.max(0, totalStoreBytes + (next - prev));
}

// The session's folder. Named by a hash of its key, so it can't be guessed from anything sent.
export function blobDir(blobKey: string): string {
  return path.join(ROOT, crypto.createHash("sha256").update(blobKey).digest("hex").slice(0, 32));
}

// Store an in-memory buffer directly into a session's blob store (e.g. gzipped .flp snapshot).
export async function storeBlobBuffer(blobKey: string, data: Buffer): Promise<{ hash: string; size: number } | null> {
  const len = data.length;
  if (len <= 0 || len > FILE_MAX) return null;
  if (totalStoreBytes + inFlightBytes + len > STORE_MAX) return null;
  inFlightBytes += len;
  let reserved = len;
  const releaseInFlight = () => {
    if (reserved > 0) {
      inFlightBytes = Math.max(0, inFlightBytes - reserved);
      reserved = 0;
    }
  };
  const hash = crypto.createHash("sha256").update(data).digest("hex");
  const dir = blobDir(blobKey);
  const dest = path.join(dir, hash);
  try {
    try {
      await fs.promises.access(dest);
      return { hash, size: len };
    } catch { /* not stored yet */ }
    await fs.promises.mkdir(dir, { recursive: true });
    const tmp = path.join(dir, `.${hash}.${process.pid}.${Math.random().toString(36).slice(2)}`);
    await fs.promises.writeFile(tmp, data);
    await fs.promises.rename(tmp, dest);
    releaseInFlight();
    addDirBytes(dir, len);
    evict(dir).catch(() => {});
    return { hash, size: len };
  } catch {
    return null;
  } finally {
    releaseInFlight();
  }
}

// Session ended: its files go with it.
export function dropBlobs(blobKey: string): void {
  const dir = blobDir(blobKey);
  const prev = dirBytes.get(dir) ?? 0;
  if (prev > 0) {
    dirBytes.delete(dir);
    totalStoreBytes = Math.max(0, totalStoreBytes - prev);
  }
  fs.rm(dir, { recursive: true, force: true }, () => {});
}

// Keep one session's folder under SESSION_MAX: drop its least recently used files.
async function evict(DIR: string): Promise<void> {
  if ((dirBytes.get(DIR) ?? 0) <= SESSION_MAX) return;
  let names: string[];
  try {
    names = await fs.promises.readdir(DIR);
  } catch {
    return;
  }
  const entries: { p: string; size: number; t: number }[] = [];
  for (const name of names) {
    if (!HEX.test(name)) continue;
    try {
      const p = path.join(DIR, name);
      const st = await fs.promises.stat(p);
      entries.push({ p, size: st.size, t: st.atimeMs });
    } catch {
      /* raced with a delete */
    }
  }
  let total = entries.reduce((a, e) => a + e.size, 0);
  // Reconcile tracked dir size with disk reality
  const tracked = dirBytes.get(DIR) ?? 0;
  if (total !== tracked) addDirBytes(DIR, total - tracked);
  if (total <= SESSION_MAX) return;
  entries.sort((a, b) => a.t - b.t);
  for (const e of entries) {
    if (total <= SESSION_MAX) break;
    try {
      await fs.promises.unlink(e.p);
      total -= e.size;
      addDirBytes(DIR, -e.size);
      console.log(`[blob] evicted ${path.basename(e.p).slice(0, 12)} (${e.size} B)`);
    } catch {
      /* ignore */
    }
  }
}

function readBody(req: http.IncomingMessage, max: number): Promise<string | null> {
  return new Promise((resolve) => {
    let n = 0;
    const parts: Buffer[] = [];
    req.on("data", (c: Buffer) => {
      n += c.length;
      if (n > max) {
        resolve(null);
        req.destroy();
      } else parts.push(c);
    });
    req.on("end", () => resolve(Buffer.concat(parts).toString("utf8")));
    req.on("error", () => resolve(null));
  });
}

// Returns true if the request was a blob request (handled). `sessionKeyOk` says whether the
// x-flim-key belongs to a running session.
export function handleBlob(
  req: http.IncomingMessage,
  res: http.ServerResponse,
  sessionKeyOk: (key: string) => boolean,
  ip: string,
): boolean {
  const url = (req.url ?? "").split("?")[0];
  const m = /^\/blob\/([0-9a-f]{64})$/.exec(url);
  const isMissing = url === "/blobs/missing";
  if (!m && !isMissing) return false;
  const key = String(req.headers["x-flim-key"] ?? "");
  if (!HEX.test(key) || !sessionKeyOk(key)) {
    res.writeHead(401);
    res.end();
    req.resume();
    return true;
  }
  const DIR = blobDir(key);
  const file = (hex: string) => path.join(DIR, hex);
  const existsAsync = async (hex: string): Promise<fs.Stats | null> => {
    try {
      return await fs.promises.stat(file(hex));
    } catch {
      return null;
    }
  };

  if (isMissing) {
    if (req.method !== "POST") {
      res.writeHead(405);
      res.end();
      return true;
    }
    readBody(req, 1024 * 1024).then(async (body) => {
      if (body === null) {
        res.writeHead(413);
        res.end();
        return;
      }
      const candidates = body.split(/\s+/).filter((h) => HEX.test(h));
      const missing: string[] = [];
      for (const h of candidates) {
        if (!(await existsAsync(h))) missing.push(h);
      }
      if (!res.headersSent) {
        res.writeHead(200, { "content-type": "text/plain" });
        res.end(missing.join("\n"));
      }
    });
    return true;
  }

  const hex = m![1];
  if (req.method === "HEAD" || req.method === "GET") {
    existsAsync(hex).then((st) => {
      if (res.writableEnded || res.destroyed) return;
      if (!st) {
        res.writeHead(404);
        res.end();
        return;
      }
      if (req.method === "HEAD") {
        res.writeHead(200, { "content-type": "application/octet-stream", "content-length": st.size });
        res.end();
        return;
      }
      const why = egressRefusal(ip); // data budget (egress.ts)
      if (why) {
        console.log(`[blob] download refused (${ip}): ${why}`);
        res.writeHead(429, { "content-type": "text/plain" });
        res.end(why);
        return;
      }
      const rs = fs.createReadStream(file(hex));
      rs.on("error", (err: NodeJS.ErrnoException) => {
        if (!res.headersSent) {
          res.writeHead(err.code === "ENOENT" ? 404 : 500);
          res.end();
        } else {
          res.destroy();
        }
      });
      res.on("close", () => {
        if (!rs.destroyed) rs.destroy();
      });
      res.on("error", () => {
        if (!rs.destroyed) rs.destroy();
      });
      rs.once("open", () => {
        if (res.writableEnded || res.destroyed) {
          rs.destroy();
          return;
        }
        addEgress(ip, st.size);
        res.writeHead(200, { "content-type": "application/octet-stream", "content-length": st.size });
        const now = new Date();
        fs.utimes(file(hex), now, st.mtime, () => {}); // LRU: recently fetched files stay
        rs.pipe(res);
      });
    });
    return true;
  }

  if (req.method === "PUT") {
    const len = Number(req.headers["content-length"] ?? -1);
    if (!(len >= 0) || len > FILE_MAX) {
      res.writeHead(413);
      res.end();
      req.resume();
      return true;
    }
    if (totalStoreBytes + inFlightBytes + len > STORE_MAX) {
      console.log(`[blob] store full: refused ${hex.slice(0, 12)} (${len} B)`);
      res.writeHead(507);
      res.end();
      req.resume();
      return true;
    }
    inFlightBytes += len;
    let reserved = len;
    const releaseInFlight = () => {
      if (reserved > 0) {
        inFlightBytes = Math.max(0, inFlightBytes - reserved);
        reserved = 0;
      }
    };
    // Pause request stream until async dir/exists checks finish so no data chunks are lost.
    req.pause();
    (async () => {
      if (await existsAsync(hex)) {
        releaseInFlight();
        if (!res.headersSent) {
          res.writeHead(200);
          res.end();
        }
        req.resume();
        return;
      }
      try {
        await fs.promises.mkdir(DIR, { recursive: true });
      } catch {
        releaseInFlight();
        if (!res.headersSent) {
          res.writeHead(500);
          res.end();
        }
        req.resume();
        return;
      }
      if (req.destroyed || res.destroyed) {
        releaseInFlight();
        return;
      }
      const tmp = path.join(DIR, `.${hex}.${process.pid}.${Math.random().toString(36).slice(2)}`);
      const out = fs.createWriteStream(tmp);
      const hash = crypto.createHash("sha256");
      let got = 0;
      let failed = false;
      let completed = false;
      const fail = (code: number) => {
        if (failed || completed) return;
        failed = true;
        releaseInFlight();
        out.destroy();
        fs.unlink(tmp, () => {});
        if (!res.headersSent && !res.destroyed) {
          res.writeHead(code);
          res.end();
        }
      };
      req.on("aborted", () => fail(499));
      res.on("close", () => {
        if (!completed && !res.writableEnded) fail(499);
      });
      req.on("data", (c: Buffer) => {
        got += c.length;
        if (got > len) return fail(400);
        hash.update(c);
      });
      req.on("error", () => fail(400));
      out.on("error", () => fail(500));
      out.on("finish", () => {
        if (failed) return;
        if (got !== len || hash.digest("hex") !== hex) {
          console.log(`[blob] rejected ${hex.slice(0, 12)}: content does not match`);
          return fail(400);
        }
        if (!sessionKeyOk(key)) return fail(410); // the session ended during the upload
        fs.rename(tmp, file(hex), (err) => {
          if (err) return fail(500);
          completed = true;
          releaseInFlight();
          addDirBytes(DIR, got);
          console.log(`[blob] stored ${hex.slice(0, 12)} (${got} B)`);
          if (!res.headersSent && !res.destroyed) {
            res.writeHead(201);
            res.end();
          }
          evict(DIR).catch(() => {});
        });
      });
      req.pipe(out);
      req.resume();
    })();
    return true;
  }

  res.writeHead(405);
  res.end();
  return true;
}
