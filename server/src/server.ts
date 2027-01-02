import crypto from "crypto";
import fs from "fs";
import http from "http";
import https from "https";
import { WebSocketServer, WebSocket } from "ws";
import { dropBlobs, handleBlob, initBlobs } from "./blobs";
import { CAP_NOTES_MERGE, ClientMsg, NotesMode, PING_INTERVAL_MS, UserInfo } from "./protocol";
import {
  FAIL_MAX, FailTracker, RateState,
  clientIp, createRateState, curRateOk, isLoopbackAddr, rateOk, rawByteLength,
} from "./rate_limit";
import { Client, Session, hashPasswordAsync, send } from "./session";
import { cleanColor, cleanName, envNum } from "./util";

const PORT = envNum("PORT", 8080, 1);
const HOST = process.env.FLIM_HOST || "0.0.0.0";
const TRUST_PROXY = (process.env.FLIM_TRUST_PROXY || "").trim().toLowerCase(); // "" | "cloudflare"
const TLS_CERT_PATH = (process.env.FLIM_TLS_CERT || "").trim();
const TLS_KEY_PATH = (process.env.FLIM_TLS_KEY || "").trim();
const DEBUG = process.env.FLIM_DEBUG === "1";
const MAX_PAYLOAD = 64 * 1024 * 1024;
const PRE_SESSION_MAX_BYTES = 32 * 1024;

// Self-hosted single-session server (slot "01"): no time limit, no cooldown, no idle close.
const SESSION_SLOT = "01";
const OWNER_KEY = process.env.FLIM_OWNER_KEY || process.env.FLIM_PASSWORD || "";
if (!OWNER_KEY) console.warn("FLIM_PASSWORD is not set: anyone who knows the address can host.");

const LEADER_GRACE_MS = envNum("FLIM_LEADER_GRACE_MS", 45_000, 0);
const PERSIST_DIR = (process.env.FLIM_PERSIST_DIR || "").trim();
const STRICT_VERSION = process.env.FLIM_STRICT_VERSION === "1";
const JOIN_TIMEOUT_MS = 20_000;
const MAX_MEMBERS = 8;
const MAX_CONNS_PER_IP = envNum("FLIM_MAX_CONNS_PER_IP", 12, 1);
const PW_MAX = 128;

const OWNER_HMAC_KEY = crypto.randomBytes(32);
const hmacOwner = (v: string) => crypto.createHmac("sha256", OWNER_HMAC_KEY).update(v, "utf8").digest();
const OWNER_DIGEST = OWNER_KEY ? hmacOwner(OWNER_KEY) : null;
function ownerKeyOk(given: unknown): boolean {
  if (!OWNER_DIGEST || typeof given !== "string" || !given) return false;
  return crypto.timingSafeEqual(hmacOwner(given), OWNER_DIGEST);
}

initBlobs();

const sessions = new Map<string, Session>();
const blobKeys = new Map<string, Session>();
const fails = new FailTracker();

function openSession(slot: string, pwSalt: Buffer, pwHash: Buffer, leader: Client, notes: NotesMode, hostVer = ""): Session {
  const session: Session = new Session(slot, pwSalt, pwHash, leader, () => {
    session.savePersistedSync();
    if (sessions.get(slot) === session) sessions.delete(slot);
    blobKeys.delete(session.blobKey);
    dropBlobs(session.blobKey);
    console.log(`[${slot}] session ended`);
  }, notes, LEADER_GRACE_MS, hostVer, PERSIST_DIR);
  sessions.set(slot, session);
  blobKeys.set(session.blobKey, session);
  return session;
}

function slotId(v: unknown): string | null {
  const s = String(v ?? "").trim();
  if (!/^\d{1,2}$/.test(s)) return null;
  const id = s.padStart(2, "0");
  return id === SESSION_SLOT ? id : null;
}

const LINK_PAGE = `<!doctype html><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>flcoop session</title>
<body style="font:16px/1.5 system-ui,sans-serif;max-width:32rem;margin:3rem auto;padding:0 16px">
<h1 style="font-size:1.4rem">This is a flcoop session link</h1>
<p>Open FL Studio through flcoop, click <b>Connect</b> in the HUD, paste this link and enter the
session password the host gave you.</p></body>`;

const handleHttpRequest = (req: http.IncomingMessage, res: http.ServerResponse) => {
  if (handleBlob(req, res, (key) => blobKeys.has(key))) return;
  const url = (req.url ?? "").split("?")[0];
  if (url === "/health" || url === "/") {
    res.writeHead(200, { "content-type": "text/plain" });
    res.end("flcoop-server ok\n");
  } else if (req.method === "GET" && ((slotId(url.slice(1)) && url.length === 3) || /^\/i\/[A-Za-z0-9-]{4,14}$/.test(url))) {
    res.writeHead(200, { "content-type": "text/html; charset=utf-8" });
    res.end(LINK_PAGE);
  } else {
    res.writeHead(404);
    res.end();
  }
};

if ((TLS_CERT_PATH && !TLS_KEY_PATH) || (!TLS_CERT_PATH && TLS_KEY_PATH)) {
  throw new Error("Both FLIM_TLS_CERT and FLIM_TLS_KEY must be set to enable TLS.");
}
const TLS_ENABLED = Boolean(TLS_CERT_PATH && TLS_KEY_PATH);
const httpServer: http.Server | https.Server = TLS_ENABLED
  ? https.createServer({ cert: fs.readFileSync(TLS_CERT_PATH), key: fs.readFileSync(TLS_KEY_PATH) }, handleHttpRequest)
  : http.createServer(handleHttpRequest);

const wss = new WebSocketServer({ server: httpServer, maxPayload: MAX_PAYLOAD, perMessageDeflate: false });

interface Conn extends RateState {
  ip: string;
  isAlive: boolean;
  client?: Client;
  session?: Session;
  refused?: boolean;
  joining?: boolean;
  refuseTimer?: NodeJS.Timeout;
  terminateTimer?: NodeJS.Timeout;
}
const conns = new WeakMap<WebSocket, Conn>();
const connsPerIp = new Map<string, number>();

function fail(ws: WebSocket, code: string, msg: string): void {
  send(ws, { t: "error", code, msg });
}

function refuse(ws: WebSocket, code: string, msg: string, delayMs = 0, retryIn?: number): void {
  const conn = conns.get(ws);
  if (conn) conn.refused = true;
  send(ws, { t: "error", code, msg, ...(retryIn ? { retry_in: retryIn } : {}) });
  const t = setTimeout(() => {
    try { ws.close(4001, code); } catch { /* ignore */ }
    const killer = setTimeout(() => {
      if (ws.readyState === WebSocket.OPEN || ws.readyState === WebSocket.CLOSING) {
        try { ws.terminate(); } catch { /* ignore */ }
      }
    }, 2000);
    if (conn) conn.terminateTimer = killer;
  }, delayMs);
  if (conn) conn.refuseTimer = t;
}

function sanitizeUser(u: UserInfo | undefined): UserInfo {
  const cleanId = String(u?.id ?? "").replace(/[\u0000-\u001f\u007f"\\<>]/g, "").trim().slice(0, 64);
  const id = cleanId || `anon-${Math.random().toString(36).slice(2, 8)}`;
  const name = cleanName(u?.name) || "Anonymous";
  const color = cleanColor(u?.color);
  return color ? { id, name, color } : { id, name };
}

async function handlePreSession(ws: WebSocket, conn: Conn, msg: ClientMsg): Promise<void> {
  if (conn.joining) return;
  if (msg.t !== "host" && msg.t !== "join") return fail(ws, "not_joined", "Host or join a session first.");
  if (fails.count(conn.ip) >= FAIL_MAX) {
    return refuse(ws, "too_many_attempts", "Too many wrong passwords. Try again in a few minutes.");
  }
  const user = sanitizeUser(msg.user);
  const password = typeof msg.password === "string" ? msg.password : "";
  const inviteCode = msg.t === "join" && typeof msg.invite === "string" ? msg.invite.trim() : "";
  const resumeToken = msg.t === "join" && typeof msg.resume === "string" ? msg.resume.trim() : "";
  if (!inviteCode && !resumeToken && (!password || password.length > PW_MAX)) {
    return refuse(ws, "bad_request", `The session password must be 1 to ${PW_MAX} characters.`);
  }

  conn.joining = true;
  try {
    if (msg.t === "host") {
      if (OWNER_KEY && !ownerKeyOk(msg.owner)) {
        if (!msg.owner) {
          return refuse(ws, "owner_required", "This server needs its password to host: Ctrl+click Host and enter it.");
        }
        fails.add(conn.ip);
        console.log(`[auth] wrong server password from ${user.name} (${conn.ip})`);
        return refuse(ws, "bad_owner", "Wrong server password.", 1000);
      }
      const slot = SESSION_SLOT;
      if (sessions.has(slot)) return refuse(ws, "full", "A session is already running on this server.");
      const pwSalt = crypto.randomBytes(16);
      const pwHash = await hashPasswordAsync(password, pwSalt);
      if (ws.readyState !== WebSocket.OPEN || conn.refused) return;
      if (sessions.has(slot)) return refuse(ws, "full", "A session is already running on this server.");
      const caps = new Set(Array.isArray(msg.caps) ? msg.caps.filter((c): c is string => typeof c === "string") : []);
      const client: Client = { ws, user, role: "leader", ip: conn.ip, joinedAt: Date.now(), caps };
      conn.client = client;
      const notes: NotesMode = msg.notes === "merge" ? "merge" : "lock";
      const hostVer = typeof msg.ver === "string" ? msg.ver.slice(0, 32) : "";
      conn.session = openSession(slot, pwSalt, pwHash, client, notes, hostVer);
      console.log(`[${slot}] hosted by ${user.name} (notes: ${notes})`);
      return;
    }

    let slot: string | null = null;
    let session: Session | undefined;
    let viaInvite = false;
    if (inviteCode) {
      for (const [sCode, sObj] of sessions) {
        if (sObj.hasValidInvite(inviteCode)) {
          slot = sCode;
          session = sObj;
          viaInvite = true;
          break;
        }
      }
      if (!slot || !session) {
        fails.add(conn.ip);
        return refuse(ws, "bad_invite", "Convite invalido ou expirado.", 500);
      }
    } else {
      slot = slotId(msg.session);
      session = slot ? sessions.get(slot) : undefined;
      if (!slot || !session) return refuse(ws, "no_session", "That session isn't running (check the link).");
    }
    const viaMemberResume = !viaInvite && Boolean(resumeToken) && session.memberResumeOk(user.id, resumeToken);
    const viaLeaderResume = !viaInvite && Boolean(resumeToken) && session.isLeaderInGrace(user.id) && session.leaderResumeOk(resumeToken);
    if (!viaInvite && !viaMemberResume && !viaLeaderResume) {
      if (!password || password.length > PW_MAX) {
        return refuse(ws, "bad_request", `The session password must be 1 to ${PW_MAX} characters.`);
      }
      const ok = await session.passwordOk(password);
      if (ws.readyState !== WebSocket.OPEN || conn.refused) return;
      if (session.isEnded || sessions.get(slot) !== session) {
        return refuse(ws, "no_session", "That session isn't running (check the link).");
      }
      if (!ok) {
        fails.add(conn.ip);
        console.log(`[${slot}] wrong password from ${user.name} (${conn.ip})`);
        return refuse(ws, "bad_password", "Wrong session password.", 1000);
      }
    }
    if (session.hasUser(user.id)) return refuse(ws, "id_in_use", "You are already in this session.");
    if (session.isLeaderInGrace(user.id) && !session.leaderResumeOk(msg.resume)) {
      return refuse(ws, "bad_resume", "Invalid or missing host resume token.");
    }
    if (session.size >= MAX_MEMBERS) return refuse(ws, "session_full", `That session already has ${MAX_MEMBERS} people.`);
    if (session.notesMode === "merge" && !(Array.isArray(msg.caps) && msg.caps.includes(CAP_NOTES_MERGE))) {
      return refuse(ws, "notes_merge", "This session merges simultaneous note edits, which your flcoop can't do yet. Update flcoop to join.");
    }
    const clientVer = typeof msg.ver === "string" ? msg.ver.slice(0, 32) : "";
    if (STRICT_VERSION && session.hostVersion && clientVer && session.hostVersion !== clientVer) {
      return refuse(ws, "version_mismatch", `Host runs flcoop v${session.hostVersion}, you have v${clientVer}. Update flcoop to join.`);
    }
    if (viaInvite && !session.consumeInvite(inviteCode)) {
      fails.add(conn.ip);
      return refuse(ws, "bad_invite", "Convite invalido ou expirado.", 500);
    }
    const caps = new Set(Array.isArray(msg.caps) ? msg.caps.filter((c): c is string => typeof c === "string") : []);
    const client: Client = { ws, user, role: "member", ip: conn.ip, joinedAt: Date.now(), caps };
    conn.client = client;
    conn.session = session;
    session.touch();
    const lastSeq = typeof msg.lastSeq === "number" ? msg.lastSeq : undefined;
    const clientEpoch = typeof msg.epoch === "number" ? msg.epoch : undefined;
    session.add(client, typeof msg.resume === "string" ? msg.resume : undefined, clientVer, viaInvite, lastSeq, clientEpoch);
    console.log(`[${slot}] ${user.name} joined${viaInvite ? " (invite)" : ""}; peers=${session.size}`);
  } finally {
    conn.joining = false;
  }
}

const NON_LOCK_TOUCH_OPS = new Set([
  "state.digest", "state.req", "state.full", "state.repair",
  "focus", "jam.note", "notes.mergereq", "notes.full", "plug.full",
]);

function handleInSession(ws: WebSocket, client: Client, session: Session, msg: ClientMsg): void {
  if (session.isEnded || !session.hasClient(client)) return;
  const isOp = msg.t === "op" && msg.op && typeof msg.op === "object";
  const opKind = isOp && typeof msg.op!.kind === "string" ? msg.op!.kind : "";
  const isHeartbeat = msg.t === "ping" || opKind === "state.digest" || opKind === "focus" || opKind === "state.req";
  if (msg.t !== "bye" && !isHeartbeat) session.touch();
  switch (msg.t) {
    case "snapshot":
      session.setSnapshot(client, msg);
      break;
    case "project_swap":
      session.projectSwap(client, msg);
      break;
    case "op":
      if (!isOp || !opKind || opKind.length > 48) return fail(ws, "bad_request", "Malformed op.");
      if (opKind === "cur") { session.relayOp(client, msg.op!); break; }
      session.relayOp(client, msg.op!);
      if (!NON_LOCK_TOUCH_OPS.has(opKind)) session.touchLocksOf(client.user.id);
      if (DEBUG) console.log(`[${session.code} op] ${client.user.name}: ${opKind}${msg.op!.key ? ` (${msg.op!.key})` : ""}`);
      break;
    case "lock_acquire":
      if (typeof msg.key !== "string" || msg.key.length === 0 || msg.key.length > 128) {
        return fail(ws, "bad_request", "Malformed lock key.");
      }
      session.acquire(client, msg.key);
      break;
    case "lock_release":
      if (typeof msg.key !== "string" || msg.key.length === 0 || msg.key.length > 128) return;
      session.release(client, msg.key);
      break;
    case "coop":
      if (typeof msg.action !== "string") return fail(ws, "bad_request", "Malformed coop action.");
      session.handleCoop(client, msg.action, msg.data);
      break;
    case "ping":
      send(ws, { t: "pong", ts: typeof msg.ts === "number" ? msg.ts : 0 });
      break;
    case "bye":
      session.remove(ws, true);
      ws.close(1000, "bye");
      break;
    default:
      fail(ws, "unknown", "Unknown message type.");
  }
}

wss.on("connection", (ws, req) => {
  req.socket.setNoDelay(true);
  const conn: Conn = { ip: clientIp(req, TRUST_PROXY), isAlive: true, ...createRateState() };
  conns.set(ws, conn);
  const n = (connsPerIp.get(conn.ip) ?? 0) + 1;
  connsPerIp.set(conn.ip, n);
  if (n > MAX_CONNS_PER_IP) {
    console.log(`[conn] too many connections from ${conn.ip}`);
    refuse(ws, "too_many_connections", "Too many connections from your network.");
  }
  ws.on("pong", () => { conn.isAlive = true; });
  const joinTimer = setTimeout(() => {
    if (!conn.session) ws.close(4003, "join_timeout");
  }, JOIN_TIMEOUT_MS);

  ws.on("message", (raw) => {
    if (conn.refused) return;
    const len = rawByteLength(raw);
    if (!conn.session && len > PRE_SESSION_MAX_BYTES) {
      return refuse(ws, "bad_request", "Pre-session message too large.");
    }
    const preCheckedRate = !conn.session || len > 1024;
    if (preCheckedRate && !rateOk(conn)) {
      console.log(`[rate] ${conn.client?.user.name ?? conn.ip} sent too fast: closed`);
      ws.close(4008, "rate");
      return;
    }

    let msg: ClientMsg;
    try {
      msg = JSON.parse(raw.toString());
    } catch {
      if (!preCheckedRate && !rateOk(conn)) { ws.close(4008, "rate"); return; }
      return fail(ws, "bad_json", "Malformed message.");
    }
    if (!msg || typeof msg !== "object") {
      if (!preCheckedRate && !rateOk(conn)) { ws.close(4008, "rate"); return; }
      return fail(ws, "bad_json", "Malformed message.");
    }
    const isCur = msg.t === "op" && msg.op && typeof msg.op === "object" && msg.op.kind === "cur";
    if (isCur) {
      if (!curRateOk(conn)) return;
    } else if (!preCheckedRate && !rateOk(conn)) {
      console.log(`[rate] ${conn.client?.user.name ?? conn.ip} sent too fast: closed`);
      ws.close(4008, "rate");
      return;
    }
    try {
      if (!conn.session || !conn.client) {
        handlePreSession(ws, conn, msg).catch((e) => {
          console.error(`[error] ${conn.session?.code ?? "--"}: ${(e as Error)?.stack ?? e}`);
        });
      } else {
        handleInSession(ws, conn.client, conn.session, msg);
      }
    } catch (e) {
      console.error(`[error] ${conn.session?.code ?? "--"}: ${(e as Error)?.stack ?? e}`);
    }
  });

  ws.on("close", () => {
    clearTimeout(joinTimer);
    if (conn.refuseTimer) clearTimeout(conn.refuseTimer);
    if (conn.terminateTimer) clearTimeout(conn.terminateTimer);
    const left = (connsPerIp.get(conn.ip) ?? 1) - 1;
    if (left > 0) connsPerIp.set(conn.ip, left);
    else connsPerIp.delete(conn.ip);
    if (conn.client) console.log(`[${conn.session?.code ?? "--"}] ${conn.client.user.name} disconnected`);
    conn.session?.remove(ws);
    conns.delete(ws);
  });

  ws.on("error", () => { /* close handler does cleanup */ });
});

const ping = setInterval(() => {
  for (const ws of wss.clients) {
    const conn = conns.get(ws);
    if (conn && !conn.isAlive) {
      ws.terminate();
      continue;
    }
    if (conn) conn.isAlive = false;
    try { ws.ping(); } catch { /* ignore */ }
  }
}, PING_INTERVAL_MS);

const sweep = setInterval(() => {
  for (const s of [...sessions.values()]) s.sweepLocks();
  fails.sweep();
}, 1_000);

wss.on("close", () => {
  clearInterval(ping);
  clearInterval(sweep);
});

httpServer.listen(PORT, HOST, () => {
  const proto = TLS_ENABLED ? "https/wss" : "http/ws";
  console.log(`flcoop-server listening on ${HOST}:${PORT} (${proto}, self-hosted: slot ${SESSION_SLOT})`);
  if (!TLS_ENABLED && !isLoopbackAddr(HOST) && !TRUST_PROXY) {
    console.warn("WARNING: listening on non-loopback host without TLS. Set FLIM_TLS_CERT + FLIM_TLS_KEY or run behind a TLS proxy with FLIM_TRUST_PROXY.");
  }
});
