import crypto from "crypto";
import zlib from "zlib";
import { WebSocket } from "ws";
import { readBlobBuffer, storeBlobBuffer } from "./blobs";
import { loadPersistedSession, writePersistedAsync, writePersistedSync } from "./persistence";
import {
  CAP_COOP_DELTA, CAP_FLP_BLOB,
  CoopChatMessage, CoopCheckpoint, CoopDeltaOp, CoopHistoryItem, CoopInviteView, CoopMissingVstReport, CoopPollView, CoopStickyNote,
  CoopTodoItem, CoopZone, CoopZoneScope,
  LOCK_TTL_MS, NotesMode, Op, PeerInfo, Role, ServerMsg, UnitKey, UserInfo,
} from "./protocol";
import { HEX64, cleanColor, cleanName, cleanText, envNum, fmtHHMM, genInviteCode, normalizeInviteCode } from "./util";
import { MAX_ZONES_PER_USER, ZONE_IDLE_MS, checkZonesForOp, zoneLabel, zonesOverlap } from "./zones";

interface InternalInvite {
  code: string; // normalized 6-char uppercase (e.g. "A7K9M2")
  oneTime: boolean;
  expiresAt: number;
}

interface InternalPoll {
  id: number;
  question: string;
  options: string[];
  blind: boolean;
  by: string;
  byId: string;
  createdAt: number;
  closesAt: number; // 0 = manual close
  closed: boolean;
  votes: Map<string, number>; // userId -> optionIdx
}

interface InternalHistory extends CoopHistoryItem {
  userId?: string;
  opGroup?: string;
  opCount?: number;
}

interface LeaveMark {
  ops: number;
  chat: number;
  history: number;
  at: number;
}

export interface Client {
  ws: WebSocket;
  user: UserInfo;
  role: Role;
  ip: string;
  joinedAt: number;
  caps?: Set<string>;
}

interface Lock {
  owner: string; // user id
  at: number;
}

interface FlpBlobRef {
  hash: string;
  size: number;
  compressed: boolean;
}

interface RingOp {
  seq: number;
  from: string;
  op: Op;
  bytes: number;
}

const OP_RING_SIZE = 1000;
const OP_RING_MAX_BYTES = 16 * 1024 * 1024;
const OP_RING_SINGLE_MAX_BYTES = 4 * 1024 * 1024;
const CUR_BACKPRESSURE_BYTES = envNum("FLIM_CUR_BACKPRESSURE", 256 * 1024, 1024);

function sendRaw(ws: WebSocket, data: string): void {
  if (ws.readyState !== WebSocket.OPEN) return;
  ws.send(data);
}

export function send(ws: WebSocket, msg: ServerMsg): void {
  if (ws.readyState !== WebSocket.OPEN) return;
  sendRaw(ws, JSON.stringify(msg));
}

export function hashPasswordAsync(pw: string, salt: Buffer): Promise<Buffer> {
  return new Promise((resolve, reject) => {
    crypto.scrypt(pw, salt, 32, (err, derivedKey) => {
      if (err) reject(err);
      else resolve(derivedKey);
    });
  });
}

const MAX_LEAVE_MARKS = 64;
const MAX_MEMBER_RESUME_TOKENS = 64;

interface InternalCheckpoint extends CoopCheckpoint {
  flpInline?: string;
}

const MAX_CHECKPOINTS = 25;
const SYNC_PLAY_DEBOUNCE_MS = 250;

// One session = one slot. Everything a session holds (clients, locks, snapshot, ops, sample
// files via blobKey) stays inside it: no message from one session ever reaches another.
export class Session {
  readonly code: string;
  readonly blobKey = crypto.randomBytes(32).toString("hex"); // sample store access (blobs.ts)
  leaderResumeToken = crypto.randomBytes(32).toString("hex"); // secret token to reclaim leadership in grace period
  leaderId: string;
  lastActive = Date.now(); // any message from any member; idle sessions are closed
  readonly notesMode: NotesMode;   // the host's choice, fixed for the session
  readonly hostVersion: string;    // flcoop client version reported by the host (S12)
  private readonly pwSalt: Buffer;
  private readonly pwHash: Buffer;
  private ended = false;
  private clients = new Set<Client>();
  private locks = new Map<UnitKey, Lock>();
  private seq = 0;
  private opRing: RingOp[] = [];
  private opRingBytes = 0;
  private ringFloorSeq = 0;
  private flp: string | null = null;
  private flpBlob: FlpBlobRef | null = null;
  private flpPersistDirty = false;
  private persistChain: Promise<void> = Promise.resolve();
  private epoch = 0;
  private onEmpty: () => void;
  private leaderGraceTimer: NodeJS.Timeout | null = null;
  private leaderGraceMs: number;
  // Collaborative overlay state (per-session isolated)
  private readonly startedAt = Date.now();
  private nextCoopId = 1;
  private polls: InternalPoll[] = [];
  private chat: CoopChatMessage[] = [];
  private history: InternalHistory[] = [];
  private notes: CoopStickyNote[] = [];
  private invites = new Map<string, InternalInvite>();
  private zones = new Map<number, CoopZone>();
  private nextZoneId = 1;
  private checkpoints: InternalCheckpoint[] = [];
  private nextCheckpointId = 1;
  private lastCheckpointHistIdx = 0;
  private todos: CoopTodoItem[] = [];
  private nextTodoId = 1;
  private syncPlayEnabled = false;
  private lastTransportAt = 0;
  private lastTransportBy = "";
  private persistDir = "";
  private missingVsts = new Map<string, CoopMissingVstReport>();
  private leaveMarks = new Map<string, LeaveMark>();
  private memberResumeTokens = new Map<string, string>();
  private totalEditOps = 0;
  private chatSeq = 0;
  private historySeq = 0;
  private lastOpHistoryBroadcast = 0;
  private coopRev = 0;
  private lastBroadcastCoopRev = 0;

  constructor(code: string, pwSalt: Buffer, pwHash: Buffer, leader: Client, onEmpty: () => void,
              notesMode: NotesMode = "lock", leaderGraceMs = 0, hostVersion = "", persistDir = "") {
    this.code = code;
    this.notesMode = notesMode;
    this.hostVersion = hostVersion;
    this.leaderGraceMs = leaderGraceMs;
    this.pwSalt = pwSalt;
    this.pwHash = pwHash;
    this.leaderId = leader.user.id;
    this.onEmpty = onEmpty;
    if (persistDir) this.enablePersistence(persistDir);
    this.add(leader);
  }

  get isEnded(): boolean {
    return this.ended;
  }

  async passwordOk(given: unknown): Promise<boolean> {
    const raw = typeof given === "string" ? given : "";
    const derived = await hashPasswordAsync(raw, this.pwSalt);
    return crypto.timingSafeEqual(derived, this.pwHash);
  }

  hasValidInvite(rawCode: unknown): boolean {
    const code = normalizeInviteCode(rawCode);
    if (!code) return false;
    const inv = this.invites.get(code);
    if (!inv) return false;
    if (Date.now() >= inv.expiresAt) {
      this.invites.delete(code);
      return false;
    }
    return true;
  }

  isLeaderInGrace(userId: string): boolean {
    return userId === this.leaderId && this.leaderGraceTimer !== null;
  }

  leaderResumeOk(resumeToken: unknown): boolean {
    if (typeof resumeToken !== "string" || resumeToken.length !== this.leaderResumeToken.length) return false;
    return crypto.timingSafeEqual(Buffer.from(resumeToken, "utf8"), Buffer.from(this.leaderResumeToken, "utf8"));
  }

  memberResumeOk(userId: string, resumeToken: unknown): boolean {
    const expected = this.memberResumeTokens.get(userId);
    if (!expected || typeof resumeToken !== "string" || resumeToken.length !== expected.length) return false;
    return crypto.timingSafeEqual(Buffer.from(resumeToken, "utf8"), Buffer.from(expected, "utf8"));
  }

  consumeInvite(rawCode: unknown): boolean {
    const code = normalizeInviteCode(rawCode);
    if (!code) return false;
    const inv = this.invites.get(code);
    if (!inv) return false;
    if (Date.now() >= inv.expiresAt) {
      this.invites.delete(code);
      return false;
    }
    if (inv.oneTime) this.invites.delete(code);
    return true;
  }

  hasUser(id: string): boolean {
    for (const c of this.clients) if (c.user.id === id) return true;
    return false;
  }

  hasClient(c: Client): boolean {
    return this.clients.has(c);
  }

  touch(): void {
    this.lastActive = Date.now();
  }

  ips(): string[] {
    return [...new Set([...this.clients].map((c) => c.ip))];
  }

  private clearOpRing(): void {
    this.opRing.length = 0;
    this.opRingBytes = 0;
  }

  private finish(): void {
    if (this.leaderGraceTimer) { clearTimeout(this.leaderGraceTimer); this.leaderGraceTimer = null; }
    if (this.ended) return;
    this.ended = true;
    this.onEmpty();
  }

  get size(): number {
    return this.clients.size;
  }

  private peers(): PeerInfo[] {
    return [...this.clients].map((c) => ({
      id: c.user.id,
      name: c.user.name,
      role: c.role,
      ...(c.user.color ? { color: c.user.color } : {}),
    }));
  }

  private broadcast(msg: ServerMsg, except?: Client, dropIfBackpressured = false): void {
    if (this.clients.size === 0 || (except && this.clients.size === 1)) return;
    const data = JSON.stringify(msg);
    for (const c of this.clients) {
      if (c === except) continue;
      if (dropIfBackpressured && c.ws.bufferedAmount > CUR_BACKPRESSURE_BYTES) continue;
      sendRaw(c.ws, data);
    }
  }

  private clientOf(ws: WebSocket): Client | undefined {
    for (const c of this.clients) if (c.ws === ws) return c;
    return undefined;
  }

  private markCoopDirty(): void {
    this.coopRev += 1;
  }

  private pushHistory(by: string, color: string, text: string, emitDelta = false): CoopHistoryItem {
    const now = Date.now();
    this.historySeq += 1;
    const item: InternalHistory = { id: this.nextCoopId++, by, color, text, time: fmtHHMM(now), at: now };
    this.history.push(item);
    if (this.history.length > 80) this.history.shift();
    this.markCoopDirty();
    const view: CoopHistoryItem = { id: item.id, by: item.by, color: item.color, text: item.text, time: item.time, at: item.at };
    if (emitDelta) this.emitCoopDelta("history.add", view);
    return view;
  }

  private recordEditHistory(user: UserInfo, kind: string): void {
    this.totalEditOps += 1;
    let grp = "alteracoes";
    let verb = "fez alteracoes no projeto";
    if (kind.startsWith("note")) { grp = "notes"; verb = "editou notas no Piano Roll"; }
    else if (kind.startsWith("param")) { grp = "params"; verb = "ajustou parametros / mixer"; }
    else if (kind.startsWith("clip")) { grp = "clips"; verb = "editou clips na Playlist"; }
    else if (kind.startsWith("chan") || kind.startsWith("plug")) { grp = "chan"; verb = "alterou canais / plugins"; }
    else if (kind.startsWith("pat")) { grp = "pat"; verb = "alterou patterns"; }

    const now = Date.now();
    const last = this.history[this.history.length - 1];
    let item: InternalHistory;
    if (last && last.userId === user.id && last.opGroup === grp && now - last.at < 20_000) {
      last.opCount = (last.opCount ?? 1) + 1;
      last.by = user.name;
      last.color = user.color ?? "";
      last.text = `${verb} (x${last.opCount})`;
      last.at = now;
      last.time = fmtHHMM(now);
      item = last;
    } else {
      this.historySeq += 1;
      item = {
        id: this.nextCoopId++,
        by: user.name,
        color: user.color ?? "",
        text: verb,
        time: fmtHHMM(now),
        at: now,
        userId: user.id,
        opGroup: grp,
        opCount: 1,
      };
      this.history.push(item);
      if (this.history.length > 80) this.history.shift();
    }
    this.markCoopDirty();
    if (now - this.lastOpHistoryBroadcast >= 2500) {
      this.lastOpHistoryBroadcast = now;
      this.lastBroadcastCoopRev = this.coopRev;
      const view: CoopHistoryItem = { id: item.id, by: item.by, color: item.color, text: item.text, time: item.time, at: item.at };
      this.emitCoopDelta("history.add", view);
    }
  }

  private sendSnapshotTo(client: Client, isSwap: boolean): void {
    const wantsBlob = Boolean(client.caps?.has(CAP_FLP_BLOB));
    if (isSwap) {
      if (wantsBlob && this.flpBlob) {
        send(client.ws, {
          t: "project_swap",
          epoch: this.epoch,
          flpHash: this.flpBlob.hash,
          flpSize: this.flpBlob.size,
          compressed: this.flpBlob.compressed,
        });
      } else {
        send(client.ws, {
          t: "project_swap",
          ...(this.flp !== null ? { flp: this.flp } : {}),
          ...(this.flpBlob ? { flpHash: this.flpBlob.hash, flpSize: this.flpBlob.size, compressed: this.flpBlob.compressed } : {}),
          epoch: this.epoch,
        });
      }
      return;
    }
    if (wantsBlob && this.flpBlob) {
      send(client.ws, {
        t: "snapshot",
        flp: null,
        epoch: this.epoch,
        flpHash: this.flpBlob.hash,
        flpSize: this.flpBlob.size,
        compressed: this.flpBlob.compressed,
      });
    } else {
      send(client.ws, {
        t: "snapshot",
        flp: this.flp,
        ...(this.flpBlob ? { flpHash: this.flpBlob.hash, flpSize: this.flpBlob.size, compressed: this.flpBlob.compressed } : {}),
        epoch: this.epoch,
      });
    }
  }

  private cacheInlineFlpAsBlob(flp: string, epochAtStart: number, onReady?: () => void): void {
    if (!flp) { onReady?.(); return; }
    const raw = Buffer.from(flp, "base64");
    const payload = raw.length > 0 ? raw : Buffer.from(flp, "utf8");
    zlib.gzip(payload, (err, gz) => {
      if (err || this.ended || this.epoch !== epochAtStart) { onReady?.(); return; }
      storeBlobBuffer(this.blobKey, gz).then((stored) => {
        if (stored && !this.ended && this.epoch === epochAtStart) {
          this.flpBlob = { hash: stored.hash, size: stored.size, compressed: true };
        }
        onReady?.();
      }).catch(() => { onReady?.(); });
    });
  }

  add(client: Client, resumeToken?: string, clientVer = "", viaInvite = false, lastSeq?: number, clientEpoch?: number): void {
    // Leader returning within grace period must present the secret resume token.
    let viaResume = false;
    if (this.isLeaderInGrace(client.user.id) && this.leaderResumeOk(resumeToken)) {
      clearTimeout(this.leaderGraceTimer!);
      this.leaderGraceTimer = null;
      client.role = "leader";
      viaResume = true;
    } else if (resumeToken && this.memberResumeOk(client.user.id, resumeToken)) {
      viaResume = true;
    }
    this.clients.add(client);
    const catchup = this.buildCatchup(client.user.id);
    const joinText = client.role === "leader" ? "abriu a sessao" : (viaInvite ? "entrou por convite curto" : "entrou na sessao");
    const histItem = this.pushHistory(client.user.name, client.user.color ?? "", joinText);
    const mismatch = Boolean(this.hostVersion && clientVer && this.hostVersion !== clientVer);
    let resumeForClient = this.leaderResumeToken;
    if (client.role !== "leader") {
      let tok = this.memberResumeTokens.get(client.user.id);
      if (!tok) {
        tok = crypto.randomBytes(32).toString("hex");
        this.memberResumeTokens.set(client.user.id, tok);
        if (this.memberResumeTokens.size > MAX_MEMBER_RESUME_TOKENS) {
          const oldest = this.memberResumeTokens.keys().next().value;
          if (oldest && oldest !== client.user.id) this.memberResumeTokens.delete(oldest);
        }
      }
      resumeForClient = tok;
    }
    const canReplay = viaResume &&
      typeof lastSeq === "number" && Number.isInteger(lastSeq) &&
      lastSeq >= this.ringFloorSeq && lastSeq <= this.seq &&
      (clientEpoch === undefined || clientEpoch === this.epoch);

    send(client.ws, {
      t: "welcome", session: this.code, role: client.role, you: client.user, peers: this.peers(), blob: this.blobKey,
      ends_in: 0, notes: this.notesMode,
      resume: resumeForClient,
      seq: this.seq,
      epoch: this.epoch,
      ...(canReplay ? { replayed: true } : {}),
      ...(this.hostVersion ? { host_ver: this.hostVersion } : {}),
      ...(mismatch ? { ver_mismatch: true } : {}),
    });
    if (!canReplay) {
      this.sendSnapshotTo(client, false);
    }
    send(client.ws, { t: "lock_state", locks: [...this.locks].map(([key, l]) => ({ key, owner: l.owner })) });
    if (canReplay) {
      for (const entry of this.opRing) {
        if (entry.seq > lastSeq! && entry.from !== client.user.id) {
          send(client.ws, { t: "op", seq: entry.seq, from: entry.from, op: entry.op });
        }
      }
    }
    this.sendCoopState(client, catchup);
    this.broadcast({ t: "presence", peers: this.peers() }, client);
    for (const c of this.clients) {
      if (c === client) continue;
      if (c.caps?.has(CAP_COOP_DELTA)) {
        send(c.ws, { t: "coop_delta", op: "history.add", data: histItem, totalOps: this.totalEditOps });
      } else {
        this.sendCoopState(c);
      }
    }
    this.lastBroadcastCoopRev = this.coopRev;
  }

  // Leader seeds the initial project blob (host upload: inline base64 or /blob/<sha256> ref).
  setSnapshot(from: Client, payload: { flp?: string; flpHash?: string; flpSize?: number; compressed?: boolean }): void {
    if (from.user.id !== this.leaderId) {
      send(from.ws, { t: "error", code: "not_leader", msg: "Only the party leader can set the project." });
      return;
    }
    if (typeof payload.flpHash === "string" && HEX64.test(payload.flpHash) && typeof payload.flpSize === "number" && payload.flpSize > 0) {
      this.flp = typeof payload.flp === "string" ? payload.flp : null;
      if (this.flp) this.flpPersistDirty = true;
      this.flpBlob = { hash: payload.flpHash, size: Math.round(payload.flpSize), compressed: Boolean(payload.compressed) };
      for (const c of this.clients) if (c !== from) this.sendSnapshotTo(c, false);
      return;
    }
    if (typeof payload.flp !== "string") {
      send(from.ws, { t: "error", code: "bad_request", msg: "Snapshot requires flp or valid flpHash." });
      return;
    }
    this.flp = payload.flp;
    this.flpPersistDirty = true;
    this.flpBlob = null;
    const epochAtStart = this.epoch;
    const blobPeers: Client[] = [];
    for (const c of this.clients) {
      if (c === from) continue;
      if (c.caps?.has(CAP_FLP_BLOB)) blobPeers.push(c);
      else this.sendSnapshotTo(c, false);
    }
    this.cacheInlineFlpAsBlob(payload.flp, epochAtStart, () => {
      for (const c of blobPeers) {
        if (this.clients.has(c)) this.sendSnapshotTo(c, false);
      }
    });
  }

  // Leader swaps the whole project; members (and optionally sender on checkpoint.restore) must resync.
  projectSwap(from: Client, payload: { flp?: string; flpHash?: string; flpSize?: number; compressed?: boolean }, includeSender = false): void {
    if (from.user.id !== this.leaderId) {
      send(from.ws, { t: "error", code: "not_leader", msg: "Can't change FLP as non party leader" });
      return;
    }
    const hasHash = typeof payload.flpHash === "string" && HEX64.test(payload.flpHash) && typeof payload.flpSize === "number" && payload.flpSize > 0;
    if (!hasHash && typeof payload.flp !== "string") {
      send(from.ws, { t: "error", code: "bad_request", msg: "project_swap requires flp or valid flpHash." });
      return;
    }
    this.epoch += 1;
    this.locks.clear();
    this.clearOpRing();
    this.ringFloorSeq = this.seq;
    this.notes.length = 0;
    this.zones.clear();
    this.missingVsts.clear();
    this.pushHistory(from.user.name, from.user.color ?? "", "trocou o projeto (.flp)");

    if (hasHash) {
      this.flp = typeof payload.flp === "string" ? payload.flp : null;
      if (this.flp) this.flpPersistDirty = true;
      this.flpBlob = { hash: payload.flpHash!, size: Math.round(payload.flpSize!), compressed: Boolean(payload.compressed) };
      for (const c of this.clients) if (includeSender || c !== from) this.sendSnapshotTo(c, true);
    } else {
      this.flp = payload.flp!;
      this.flpPersistDirty = true;
      this.flpBlob = null;
      const epochAtStart = this.epoch;
      const blobPeers: Client[] = [];
      for (const c of this.clients) {
        if (!includeSender && c === from) continue;
        if (c.caps?.has(CAP_FLP_BLOB)) blobPeers.push(c);
        else this.sendSnapshotTo(c, true);
      }
      this.cacheInlineFlpAsBlob(payload.flp!, epochAtStart, () => {
        for (const c of blobPeers) {
          if (this.clients.has(c)) this.sendSnapshotTo(c, true);
        }
      });
    }
    this.broadcastCoopState();
  }

  private checkZonesForOp(from: Client, op: Op): CoopZone | null {
    const { blocker, idleCleared } = checkZonesForOp(this.zones, from.user.id, op, Date.now());
    if (idleCleared) this.emitCoopDelta("zone.update", [...this.zones.values()]);
    return blocker;
  }

  relayOp(from: Client, op: Op): void {
    // Backstop: if the op targets a unit locked by someone else, reject it.
    if (op.key) {
      const l = this.locks.get(op.key);
      if (l && l.owner !== from.user.id) {
        send(from.ws, { t: "error", code: "locked", msg: `Unit ${op.key} is locked by ${l.owner}` });
        return;
      }
    }
    const zoneBlocker = this.checkZonesForOp(from, op);
    if (zoneBlocker) {
      send(from.ws, {
        t: "error",
        code: "zone_locked",
        zoneId: zoneBlocker.id,
        ownerName: zoneBlocker.ownerName,
        msg: `Zona travada por ${zoneBlocker.ownerName} (${zoneLabel(zoneBlocker)})`,
      });
      return;
    }
    this.seq += 1;
    const ephemeral =
      op.kind === "cur" ||
      op.kind === "focus" ||
      op.kind === "jam.note" ||
      op.kind === "state.digest" ||
      op.kind === "state.repair" ||
      op.kind === "notes.mergereq" ||
      op.kind === "state.req" ||
      op.kind === "state.full" ||
      op.kind === "notes.full" ||
      op.kind === "plug.full";
    if (op.kind === "project.load") {
      // Epoch boundary: never keep multi-MB project.load payloads in opRing
      this.clearOpRing();
      this.ringFloorSeq = this.seq;
      this.recordEditHistory(from.user, op.kind);
    } else if (!ephemeral) {
      const approxBytes = Buffer.byteLength(JSON.stringify(op));
      if (approxBytes > OP_RING_SINGLE_MAX_BYTES) {
        // Too large to cache safely in RAM: advance floor so fast-resume falls back to snapshot
        this.clearOpRing();
        this.ringFloorSeq = this.seq;
      } else {
        this.opRing.push({ seq: this.seq, from: from.user.id, op, bytes: approxBytes });
        this.opRingBytes += approxBytes;
        while (this.opRing.length > OP_RING_SIZE || this.opRingBytes > OP_RING_MAX_BYTES) {
          const evicted = this.opRing.shift()!;
          this.opRingBytes = Math.max(0, this.opRingBytes - evicted.bytes);
          this.ringFloorSeq = evicted.seq;
        }
      }
      this.recordEditHistory(from.user, op.kind);
    }
    this.broadcast({ t: "op", seq: this.seq, from: from.user.id, op }, from, op.kind === "cur");
  }

  acquire(from: Client, key: UnitKey): void {
    const now = Date.now();
    const existing = this.locks.get(key);
    if (existing && existing.owner !== from.user.id && now - existing.at < LOCK_TTL_MS) {
      send(from.ws, { t: "lock", key, granted: false, owner: existing.owner });
      return;
    }
    this.locks.set(key, { owner: from.user.id, at: now });
    send(from.ws, { t: "lock", key, granted: true, owner: from.user.id });
    this.broadcast({ t: "lock", key, granted: true, owner: from.user.id }, from);
  }

  release(from: Client, key: UnitKey): void {
    const l = this.locks.get(key);
    if (l && l.owner === from.user.id) {
      this.locks.delete(key);
      this.broadcast({ t: "lock_released", key });
    }
  }

  // Safety sweep: drop locks whose owner went silent past the TTL + expire timed polls (S15).
  sweepLocks(): void {
    const now = Date.now();
    for (const [key, l] of this.locks) {
      if (now - l.at >= LOCK_TTL_MS) {
        this.locks.delete(key);
        this.broadcast({ t: "lock_released", key });
      }
    }
    let pollsChanged = false;
    let invitesChanged = false;
    let zonesChanged = false;
    for (const p of this.polls) {
      if (!p.closed && p.closesAt > 0 && now >= p.closesAt) {
        this.finalizePoll(p);
        pollsChanged = true;
      }
    }
    for (const [code, inv] of this.invites) {
      if (now >= inv.expiresAt) {
        this.invites.delete(code);
        invitesChanged = true;
      }
    }
    for (const z of this.zones.values()) {
      if (!z.idle && now - z.lastActiveAt >= ZONE_IDLE_MS) {
        z.idle = true;
        zonesChanged = true;
      }
    }
    if (zonesChanged) {
      this.emitCoopDelta("zone.update", [...this.zones.values()]);
    }
    if (pollsChanged) {
      this.emitCoopPollsUpdate();
      if (this.history.length > 0) {
        const last = this.history[this.history.length - 1];
        this.emitCoopDelta("history.add", { id: last.id, by: last.by, color: last.color, text: last.text, time: last.time, at: last.at }, true);
      }
    }
    if (invitesChanged) {
      for (const c of this.clients) {
        if (c.user.id === this.leaderId) this.emitCoopInvitesUpdate(c);
      }
    }
    if (!pollsChanged && !invitesChanged && this.coopRev !== this.lastBroadcastCoopRev && now - this.lastOpHistoryBroadcast >= 2500) {
      this.lastOpHistoryBroadcast = now;
      this.lastBroadcastCoopRev = this.coopRev;
      if (this.history.length > 0) {
        const last = this.history[this.history.length - 1];
        this.emitCoopDelta("history.add", { id: last.id, by: last.by, color: last.color, text: last.text, time: last.time, at: last.at });
      }
    }
  }

  // Refresh a lock's timestamp while its owner keeps editing (op heartbeat).
  touchLocksOf(userId: string): void {
    const now = Date.now();
    for (const l of this.locks.values()) if (l.owner === userId) l.at = now;
  }

  remove(ws: WebSocket, graceful = false): void {
    const client = this.clientOf(ws);
    if (!client) return;
    this.leaveMarks.set(client.user.id, {
      ops: this.totalEditOps,
      chat: this.chatSeq,
      history: this.historySeq,
      at: Date.now(),
    });
    if (this.leaveMarks.size > MAX_LEAVE_MARKS) {
      const oldest = this.leaveMarks.keys().next().value;
      if (oldest && oldest !== client.user.id) this.leaveMarks.delete(oldest);
    }
    this.clients.delete(client);

    // release this user's locks
    for (const [key, l] of this.locks) {
      if (l.owner === client.user.id) {
        this.locks.delete(key);
        this.broadcast({ t: "lock_released", key });
      }
    }
    // release zones owned by this user & clear VST report
    this.missingVsts.delete(client.user.id);
    this.releaseZonesOf(client.user.id);

    // leader leaving: immediate close if graceful (bye) or no grace period; otherwise hold room for leaderGraceMs
    // and auto-promote the longest-connected peer if the host does not return.
    if (client.user.id === this.leaderId) {
      if (!graceful && this.leaderGraceMs > 0 && this.clients.size > 0) {
        this.pushHistory(client.user.name, client.user.color ?? "", "perdeu conexao (aguardando reconexao)", true);
        this.broadcast({ t: "presence", peers: this.peers() });
        if (this.leaderGraceTimer) clearTimeout(this.leaderGraceTimer);
        this.leaderGraceTimer = setTimeout(() => {
          this.leaderGraceTimer = null;
          if (this.clients.size > 0) {
            let nextLeader: Client | undefined;
            for (const c of this.clients) {
              if (!nextLeader || c.joinedAt < nextLeader.joinedAt) nextLeader = c;
            }
            if (nextLeader) {
              nextLeader.role = "leader";
              this.leaderId = nextLeader.user.id;
              this.leaderResumeToken = crypto.randomBytes(32).toString("hex");
              send(nextLeader.ws, { t: "role_change", role: "leader", resume: this.leaderResumeToken, by: "system" });
              this.pushHistory("Sistema", "", `${nextLeader.user.name} assumiu o host automaticamente`, true);
              this.broadcast({ t: "presence", peers: this.peers() });
              return;
            }
          }
          this.clients.clear();
          this.locks.clear();
          this.flp = null;
          this.flpBlob = null;
          this.clearOpRing();
          this.finish();
        }, this.leaderGraceMs);
        return;
      }
      for (const c of this.clients) {
        send(c.ws, { t: "leader_left" });
        c.ws.close(4000, "leader_left");
      }
      this.clients.clear();
    } else {
      this.pushHistory(client.user.name, client.user.color ?? "", "saiu da sessao", true);
      this.broadcast({ t: "presence", peers: this.peers() });
    }

    if (this.clients.size === 0) {
      this.locks.clear();
      this.flp = null;
      this.flpBlob = null;
      this.clearOpRing();
      this.finish();
    }
  }

  // ---- Collaborative Overlay State (Status, Chat, Votacao, Historico, Personalizar) ----

  private buildCatchup(userId: string): string {
    const mark = this.leaveMarks.get(userId);
    if (!mark) return "";
    this.leaveMarks.delete(userId);
    const dOps = Math.max(0, this.totalEditOps - mark.ops);
    const dChat = Math.max(0, this.chatSeq - mark.chat);
    const dHist = Math.max(0, this.historySeq - mark.history);
    if (dOps === 0 && dChat === 0 && dHist === 0) return "";
    return `Enquanto fora: +${dOps} edicoes, +${dChat} msgs no chat, +${dHist} eventos`;
  }

  private pollViewsFor(userId: string): CoopPollView[] {
    const now = Date.now();
    return this.polls.map((p) => {
      const counts = new Array<number>(p.options.length).fill(0);
      for (const idx of p.votes.values()) if (idx >= 0 && idx < counts.length) counts[idx] += 1;
      const hideCounts = p.blind && !p.closed;
      return {
        id: p.id,
        question: p.question,
        options: p.options,
        blind: p.blind,
        by: p.by,
        byId: p.byId,
        closesInSec: p.closed || !p.closesAt ? 0 : Math.max(0, Math.ceil((p.closesAt - now) / 1000)),
        closed: p.closed,
        votedCount: p.votes.size,
        counts: hideCounts ? [] : counts,
        myVote: p.votes.has(userId) ? (p.votes.get(userId) ?? -1) : -1,
      };
    });
  }

  private finalizePoll(p: InternalPoll): void {
    if (p.closed) return;
    p.closed = true;
    const counts = new Array<number>(p.options.length).fill(0);
    for (const idx of p.votes.values()) if (idx >= 0 && idx < counts.length) counts[idx] += 1;
    let bestIdx = 0;
    for (let i = 1; i < counts.length; i++) if (counts[i] > counts[bestIdx]) bestIdx = i;
    const winner = p.votes.size > 0 ? `${p.options[bestIdx]} (${counts[bestIdx]}/${p.votes.size})` : "sem votos";
    this.pushHistory(p.by, "", `votacao "${p.question}" -> ${winner}`);
  }

  private inviteViews(): CoopInviteView[] {
    const now = Date.now();
    const out: CoopInviteView[] = [];
    for (const [code, inv] of this.invites) {
      if (now >= inv.expiresAt) {
        this.invites.delete(code);
        continue;
      }
      out.push({
        code,
        oneTime: inv.oneTime,
        leftSec: Math.max(1, Math.ceil((inv.expiresAt - now) / 1000)),
      });
    }
    return out;
  }

  private historyViews(): CoopHistoryItem[] {
    return this.history.map(({ id, by, color, text, time, at }) => ({ id, by, color, text, time, at }));
  }

  private releaseZonesOf(userId: string): boolean {
    let changed = false;
    for (const [id, z] of this.zones) {
      if (z.ownerId === userId) {
        this.zones.delete(id);
        changed = true;
      }
    }
    if (changed) this.emitCoopDelta("zone.update", [...this.zones.values()]);
    return changed;
  }

  private countZonesOf(userId: string): number {
    let n = 0;
    for (const z of this.zones.values()) if (z.ownerId === userId) n++;
    return n;
  }

  private checkpointViews(): CoopCheckpoint[] {
    return this.checkpoints.map(({ id, version, label, by, time, at, summary, flpHash, flpSize, compressed }) => ({
      id, version, label, by, time, at, summary,
      ...(flpHash ? { flpHash, flpSize, compressed } : {}),
    }));
  }

  enablePersistence(dir: string): void {
    const clean = (dir || "").trim();
    if (!clean) return;
    this.persistDir = clean;
    this.loadPersisted();
  }

  private buildPersistMeta(): string {
    return JSON.stringify({
      savedAt: Date.now(),
      code: this.code,
      chat: this.chat.slice(-50),
      history: this.historyViews().slice(-80),
      notes: this.notes.slice(-50),
      checkpoints: this.checkpointViews(),
      todos: this.todos.slice(-50),
      syncPlay: this.syncPlayEnabled,
      totalOps: this.totalEditOps,
    }, null, 2);
  }

  savePersisted(): void {
    if (!this.persistDir) return;
    const metaJson = this.buildPersistMeta();
    const flpToSave = this.flpPersistDirty && this.flp ? this.flp : null;
    if (flpToSave) this.flpPersistDirty = false;
    this.persistChain = this.persistChain
      .then(() => writePersistedAsync(this.persistDir, this.code, metaJson, flpToSave))
      .catch(() => { /* best-effort persistence */ });
  }

  savePersistedSync(): void {
    if (!this.persistDir) return;
    if (writePersistedSync(this.persistDir, this.code, this.buildPersistMeta(), this.flp, this.flpPersistDirty)) {
      this.flpPersistDirty = false;
    }
  }

  private loadPersisted(): void {
    const loaded = loadPersistedSession(this.persistDir, this.code);
    const raw = loaded.meta;
    if (raw) {
      if (Array.isArray(raw.chat)) this.chat = raw.chat.slice(-50);
      if (Array.isArray(raw.history)) this.history = raw.history.slice(-80);
      if (Array.isArray(raw.notes)) this.notes = raw.notes.slice(-50);
      if (Array.isArray(raw.checkpoints)) {
        this.checkpoints = raw.checkpoints.slice(-MAX_CHECKPOINTS).map((c) => ({ ...c }));
        this.nextCheckpointId = this.checkpoints.reduce((m, c) => Math.max(m, c.id), 0) + 1;
      }
      if (Array.isArray(raw.todos)) {
        this.todos = raw.todos.slice(-50).map((t) => ({ ...t }));
        this.nextTodoId = this.todos.reduce((m, t) => Math.max(m, t.id), 0) + 1;
      }
      if (typeof raw.syncPlay === "boolean") this.syncPlayEnabled = raw.syncPlay;
      if (typeof raw.totalOps === "number" && raw.totalOps > 0) this.totalEditOps = raw.totalOps;
      this.nextCoopId = Math.max(
        this.nextCoopId,
        ...this.chat.map((c) => c.id + 1),
        ...this.history.map((h) => h.id + 1),
        ...this.notes.map((n) => n.id + 1),
      );
    }
    if (loaded.flpB64 && loaded.flpGz) {
      this.flp = loaded.flpB64;
      void storeBlobBuffer(this.blobKey, loaded.flpGz).then((ref) => {
        if (ref && !this.ended) this.flpBlob = { hash: ref.hash, size: ref.size, compressed: true };
      });
    }
  }

  private sendCoopState(client: Client, catchup = ""): void {
    send(client.ws, {
      t: "coop_state",
      polls: this.pollViewsFor(client.user.id),
      chat: this.chat,
      history: this.historyViews(),
      zones: [...this.zones.values()],
      missingVsts: [...this.missingVsts.values()],
      notes: this.notes,
      invites: client.user.id === this.leaderId ? this.inviteViews() : [],
      checkpoints: this.checkpointViews(),
      todos: this.todos,
      syncPlay: this.syncPlayEnabled,
      catchup,
      totalOps: this.totalEditOps,
      startedAt: this.startedAt,
    });
  }

  private broadcastCoopState(force = true): void {
    if (force) this.markCoopDirty();
    if (this.coopRev === this.lastBroadcastCoopRev) return;
    this.lastBroadcastCoopRev = this.coopRev;
    if (this.clients.size === 0) return;
    for (const c of this.clients) this.sendCoopState(c);
  }

  private emitCoopDelta(
    op: CoopDeltaOp,
    data: unknown,
    deltaOnly = false,
    histItem?: CoopHistoryItem,
  ): void {
    this.markCoopDirty();
    this.lastBroadcastCoopRev = this.coopRev;
    for (const c of this.clients) {
      if (c.caps?.has(CAP_COOP_DELTA)) {
        send(c.ws, { t: "coop_delta", op, data, totalOps: this.totalEditOps });
        if (histItem) {
          send(c.ws, { t: "coop_delta", op: "history.add", data: histItem, totalOps: this.totalEditOps });
        }
      } else if (!deltaOnly) {
        this.sendCoopState(c);
      }
    }
  }

  private emitCoopPollsUpdate(): void {
    this.markCoopDirty();
    this.lastBroadcastCoopRev = this.coopRev;
    for (const c of this.clients) {
      if (c.caps?.has(CAP_COOP_DELTA)) {
        send(c.ws, { t: "coop_delta", op: "poll.update", data: this.pollViewsFor(c.user.id), totalOps: this.totalEditOps });
      } else {
        this.sendCoopState(c);
      }
    }
  }

  private emitCoopInvitesUpdate(leader: Client): void {
    if (leader.caps?.has(CAP_COOP_DELTA)) {
      send(leader.ws, { t: "coop_delta", op: "invites.update", data: this.inviteViews(), totalOps: this.totalEditOps });
    } else {
      this.sendCoopState(leader);
    }
  }

  private buildMdExport(): string {
    const durMin = Math.max(1, Math.round((Date.now() - this.startedAt) / 60_000));
    const lines: string[] = [
      `# flcoop Session History (Slot ${this.code})`,
      `- Duration: ~${durMin} min | Total edits: ${this.totalEditOps}`,
      `- Online now: ${this.peers().map((p) => p.name).join(", ") || "none"}`,
      "",
      "## Historico da Sessao",
      ...(this.history.length ? this.history.map((h) => `- [${h.time}] **${h.by}** ${h.text}`) : ["- (vazio)"]),
      "",
      "## Chat",
      ...(this.chat.length ? this.chat.map((m) => `- [${m.time}] **${m.by}:** ${m.text}`) : ["- (vazio)"]),
      "",
      ...(this.notes.length
        ? ["## Notas na Grade", ...this.notes.map((n) => {
            const loc = n.w === "pl" ? `Playlist c.${Math.max(1, Math.floor(n.x / 384) + 1)}` : `Pattern ${n.p}`;
            return `- [${n.time}] (${loc}) **${n.by}:** ${n.text}`;
          }), ""]
        : []),
    ];
    return lines.join("\n");
  }

  handleCoop(from: Client, action: string, rawData?: Record<string, unknown>): void {
    const data = rawData && typeof rawData === "object" ? rawData : {};
    switch (action) {
      case "sync":
        this.sendCoopState(from);
        return;

      case "profile.update": {
        const newName = cleanName(data.name);
        const newColor = cleanColor(data.color);
        let changed = false;
        if (newName && newName !== from.user.name) {
          const oldName = from.user.name;
          from.user.name = newName;
          this.pushHistory(newName, newColor || (from.user.color ?? ""), `mudou o nome (antes: ${oldName})`);
          changed = true;
        }
        if (newColor && newColor !== (from.user.color ?? "")) {
          from.user.color = newColor;
          changed = true;
        }
        if (changed) {
          // Keep existing chat messages, notes, claims & VST reports updated with their chosen color & name
          for (const msg of this.chat) {
            if (msg.fromId === from.user.id) {
              msg.by = from.user.name;
              msg.color = from.user.color ?? "";
            }
          }
          for (const nt of this.notes) {
            if (nt.fromId === from.user.id) {
              nt.by = from.user.name;
              nt.color = from.user.color ?? "";
            }
          }
          for (const z of this.zones.values()) {
            if (z.ownerId === from.user.id) {
              z.ownerName = from.user.name;
              z.ownerColor = from.user.color ?? "";
            }
          }
          const mv = this.missingVsts.get(from.user.id);
          if (mv) mv.by = from.user.name;
          this.broadcast({ t: "presence", peers: this.peers() });
          this.broadcastCoopState();
        }
        return;
      }

      case "chat.send": {
        const text = cleanText(data.text, 240);
        if (!text) return;
        const now = Date.now();
        this.chatSeq += 1;
        const msg: CoopChatMessage = {
          id: this.nextCoopId++,
          fromId: from.user.id,
          by: from.user.name,
          color: from.user.color ?? "",
          text,
          time: fmtHHMM(now),
          at: now,
        };
        this.chat.push(msg);
        if (this.chat.length > 100) this.chat.shift();
        this.emitCoopDelta("chat.add", msg);
        return;
      }

      case "poll.create": {
        const question = cleanText(data.question, 96);
        if (!question) return;
        const rawOpts = Array.isArray(data.options) ? data.options : ["Sim", "Nao"];
        const options = rawOpts.map((o) => cleanText(o, 28)).filter(Boolean).slice(0, 4);
        if (options.length < 2) { options.length = 0; options.push("Sim", "Nao"); }
        const blind = Boolean(data.blind);
        const rawDur = typeof data.durationSec === "number" ? Math.round(data.durationSec) : 45;
        const durationSec = Math.max(0, Math.min(300, rawDur));
        const now = Date.now();
        this.polls.push({
          id: this.nextCoopId++,
          question,
          options,
          blind,
          by: from.user.name,
          byId: from.user.id,
          createdAt: now,
          closesAt: durationSec > 0 ? now + durationSec * 1000 : 0,
          closed: false,
          votes: new Map(),
        });
        if (this.polls.length > 8) this.polls.shift();
        const hist = this.pushHistory(from.user.name, from.user.color ?? "", `criou votacao "${question}"`);
        this.emitCoopPollsUpdate();
        this.emitCoopDelta("history.add", hist, true);
        return;
      }

      case "poll.vote": {
        const pollId = Number(data.pollId);
        const optIdx = Number(data.optionIdx);
        const poll = this.polls.find((p) => p.id === pollId);
        if (!poll || poll.closed || !Number.isInteger(optIdx) || optIdx < 0 || optIdx >= poll.options.length) return;
        poll.votes.set(from.user.id, optIdx);
        this.emitCoopPollsUpdate();
        return;
      }

      case "poll.close": {
        const pollId = Number(data.pollId);
        const poll = this.polls.find((p) => p.id === pollId);
        if (!poll || poll.closed) return;
        if (from.user.id !== this.leaderId && from.user.id !== poll.byId) return;
        this.finalizePoll(poll);
        this.emitCoopPollsUpdate();
        if (this.history.length > 0) {
          const last = this.history[this.history.length - 1];
          this.emitCoopDelta("history.add", { id: last.id, by: last.by, color: last.color, text: last.text, time: last.time, at: last.at }, true);
        }
        return;
      }

      case "fx.ping": {
        const w = data.w === "pl" ? "pl" : (data.w === "pr" ? "pr" : "");
        const p = Number(data.p);
        const x = Number(data.x);
        const y = Number(data.y);
        if (!w || !Number.isFinite(p) || !Number.isFinite(x) || !Number.isFinite(y)) return;
        this.broadcast({
          t: "coop_fx",
          kind: "ping",
          fromId: from.user.id,
          by: from.user.name,
          color: from.user.color ?? "",
          w,
          p: Math.round(p),
          x: Math.round(x),
          y: Math.round(y),
        }, from);
        return;
      }

      case "fx.cursor_chat": {
        const text = cleanText(data.text, 80);
        if (!text) return;
        this.broadcast({
          t: "coop_fx",
          kind: "cursor_chat",
          fromId: from.user.id,
          by: from.user.name,
          color: from.user.color ?? "",
          text,
        }, from);
        return;
      }

      case "note.add": {
        const w = data.w === "pl" ? "pl" : (data.w === "pr" ? "pr" : "");
        const p = Number(data.p);
        const x = Number(data.x);
        const y = Number(data.y);
        const text = cleanText(data.text, 120);
        if (!w || !text || !Number.isFinite(p) || !Number.isFinite(x) || !Number.isFinite(y)) return;
        const now = Date.now();
        const rx = Math.round(x);
        const rp = Math.round(p);
        const note: CoopStickyNote = {
          id: this.nextCoopId++,
          fromId: from.user.id,
          by: from.user.name,
          color: from.user.color ?? "",
          w,
          p: rp,
          x: rx,
          y: Math.round(y),
          text,
          time: fmtHHMM(now),
        };
        this.notes.push(note);
        if (this.notes.length > 32) this.notes.shift();
        const loc = w === "pl" ? `Playlist c.${Math.max(1, Math.floor(rx / 384) + 1)}` : `Pattern ${rp}`;
        const hist = this.pushHistory(from.user.name, from.user.color ?? "", `fixou nota em ${loc}: "${text}"`);
        this.emitCoopDelta("note.add", note);
        this.emitCoopDelta("history.add", hist, true);
        return;
      }

      case "note.del": {
        const noteId = Number(data.id);
        const idx = this.notes.findIndex((n) => n.id === noteId);
        if (idx < 0) return;
        const n = this.notes[idx];
        if (from.user.id !== n.fromId && from.user.id !== this.leaderId) return;
        this.notes.splice(idx, 1);
        this.emitCoopDelta("note.del", { id: noteId });
        return;
      }

      case "host.transfer": {
        if (from.user.id !== this.leaderId) {
          send(from.ws, { t: "error", code: "not_leader", msg: "Only the host can transfer leadership." });
          return;
        }
        const targetId = cleanText(data.targetId, 64);
        if (!targetId || targetId === from.user.id) return;
        let target: Client | undefined;
        for (const c of this.clients) if (c.user.id === targetId) { target = c; break; }
        if (!target) return;
        from.role = "member";
        target.role = "leader";
        this.leaderId = target.user.id;
        this.leaderResumeToken = crypto.randomBytes(32).toString("hex");
        let exHostTok = this.memberResumeTokens.get(from.user.id);
        if (!exHostTok) {
          exHostTok = crypto.randomBytes(32).toString("hex");
          this.memberResumeTokens.set(from.user.id, exHostTok);
        }
        send(target.ws, { t: "role_change", role: "leader", resume: this.leaderResumeToken, by: from.user.name });
        send(from.ws, { t: "role_change", role: "member", resume: exHostTok, by: from.user.name });
        this.pushHistory(from.user.name, from.user.color ?? "", `transferiu o host para ${target.user.name}`);
        this.broadcast({ t: "presence", peers: this.peers() });
        this.broadcastCoopState();
        return;
      }

      case "peer.kick": {
        if (from.user.id !== this.leaderId) {
          send(from.ws, { t: "error", code: "not_leader", msg: "Only the host can remove participants." });
          return;
        }
        const targetId = cleanText(data.targetId, 64);
        if (!targetId || targetId === from.user.id) return;
        let target: Client | undefined;
        for (const c of this.clients) if (c.user.id === targetId) { target = c; break; }
        if (!target) return;
        this.clients.delete(target);
        for (const [key, l] of this.locks) {
          if (l.owner === target.user.id) {
            this.locks.delete(key);
            this.broadcast({ t: "lock_released", key });
          }
        }
        this.missingVsts.delete(target.user.id);
        this.memberResumeTokens.delete(target.user.id);
        this.releaseZonesOf(target.user.id);
        send(target.ws, { t: "error", code: "kicked", msg: `Voce foi removido da sessao por ${from.user.name}.` });
        target.ws.close(4004, "kicked");
        this.pushHistory(from.user.name, from.user.color ?? "", `removeu ${target.user.name} da sessao`);
        this.broadcast({ t: "presence", peers: this.peers() });
        this.broadcastCoopState();
        return;
      }

      case "invite.create": {
        if (from.user.id !== this.leaderId) {
          send(from.ws, { t: "error", code: "not_leader", msg: "Only the host can create invites." });
          return;
        }
        const now = Date.now();
        for (const [c, inv] of this.invites) if (now >= inv.expiresAt) this.invites.delete(c);
        if (this.invites.size >= 6) {
          const oldest = this.invites.keys().next().value;
          if (oldest) this.invites.delete(oldest);
        }
        const oneTime = data.oneTime === undefined ? true : Boolean(data.oneTime);
        const rawTtl = typeof data.ttlSec === "number" ? Math.round(data.ttlSec) : 300;
        const ttlSec = Math.max(60, Math.min(3600, rawTtl));
        let code = genInviteCode();
        while (this.invites.has(code)) code = genInviteCode();
        this.invites.set(code, { code, oneTime, expiresAt: now + ttlSec * 1000 });
        this.emitCoopInvitesUpdate(from);
        return;
      }

      case "invite.revoke": {
        if (from.user.id !== this.leaderId) return;
        const code = normalizeInviteCode(data.code);
        if (code && this.invites.delete(code)) this.emitCoopInvitesUpdate(from);
        return;
      }

      case "zone.create":
      case "zone.toggle_pat": {
        const rawScope = action === "zone.toggle_pat" ? "pat" : String(data.scope ?? "");
        const scope: CoopZoneScope | null =
          rawScope === "pl_range" || rawScope === "pl_rect" || rawScope === "pat" ? rawScope : null;
        if (!scope) return;
        const arr = Math.max(0, Math.min(64, Math.floor(Number(data.arr) || 0)));
        const pat = Math.max(0, Math.min(999, Math.floor(Number(data.pat) || 0)));
        let barStart = 0;
        let barEnd = 0;
        let trackStart = Math.max(1, Math.min(500, Math.floor(Number(data.trackStart) || 1)));
        let trackEnd = Math.max(1, Math.min(500, Math.floor(Number(data.trackEnd) || 1)));
        if (trackEnd < trackStart) [trackStart, trackEnd] = [trackEnd, trackStart];

        if (scope === "pat") {
          if (pat < 1) return;
          if (action === "zone.toggle_pat") {
            for (const [id, z] of this.zones) {
              if (z.scope === "pat" && z.pat === pat && z.ownerId === from.user.id) {
                this.zones.delete(id);
                const hist = this.pushHistory(from.user.name, from.user.color ?? "", `liberou zona ${zoneLabel(z)}`);
                this.emitCoopDelta("zone.update", [...this.zones.values()], false, hist);
                return;
              }
            }
          }
        } else {
          const rawBarStart = Number(data.barStart);
          const rawBarEnd = Number(data.barEnd);
          if (!Number.isFinite(rawBarStart) || !Number.isFinite(rawBarEnd)) return;
          barStart = Math.max(0, Math.min(100000000, Math.floor(rawBarStart)));
          barEnd = Math.max(0, Math.min(100000000, Math.floor(rawBarEnd)));
          if (barEnd < barStart) [barStart, barEnd] = [barEnd, barStart];
          if (barEnd <= barStart) barEnd = barStart + 384;
        }

        const candidate: Omit<CoopZone, "id" | "ownerId" | "ownerName" | "ownerColor" | "createdAt" | "lastActiveAt" | "idle"> = {
          scope,
          arr: scope === "pat" ? 0 : arr,
          pat: scope === "pat" ? pat : 0,
          barStart: scope === "pat" ? 0 : barStart,
          barEnd: scope === "pat" ? 0 : barEnd,
          ...(scope === "pl_rect" ? { trackStart, trackEnd } : {}),
        };

        for (const z of this.zones.values()) {
          if (zonesOverlap(candidate, z)) {
            send(from.ws, {
              t: "error",
              code: "zone_conflict",
              zoneId: z.id,
              ownerName: z.ownerName,
              msg: `Area ja travada por ${z.ownerName} (${zoneLabel(z)})`,
            });
            return;
          }
        }

        if (this.countZonesOf(from.user.id) >= MAX_ZONES_PER_USER) {
          send(from.ws, {
            t: "error",
            code: "zone_limit",
            msg: `Limite de ${MAX_ZONES_PER_USER} zonas simultaneas por participante.`,
          });
          return;
        }

        const now = Date.now();
        const zone: CoopZone = {
          id: this.nextZoneId++,
          ownerId: from.user.id,
          ownerName: from.user.name,
          ownerColor: from.user.color ?? "",
          ...candidate,
          createdAt: now,
          lastActiveAt: now,
          idle: false,
        };
        this.zones.set(zone.id, zone);
        const hist = this.pushHistory(from.user.name, from.user.color ?? "", `travou ${zoneLabel(zone)}`);
        this.emitCoopDelta("zone.update", [...this.zones.values()], false, hist);
        return;
      }

      case "zone.release": {
        const id = Math.floor(Number(data.id) || 0);
        const z = this.zones.get(id);
        if (!z) return;
        if (z.ownerId !== from.user.id && from.user.id !== this.leaderId) return;
        this.zones.delete(id);
        const hist = this.pushHistory(from.user.name, from.user.color ?? "", `liberou ${zoneLabel(z)}`);
        this.emitCoopDelta("zone.update", [...this.zones.values()], false, hist);
        return;
      }

      case "zone.release_all": {
        const releaseEveryone = Boolean(data.all) && from.user.id === this.leaderId;
        let removed = 0;
        if (releaseEveryone) {
          removed = this.zones.size;
          this.zones.clear();
        } else {
          for (const [id, z] of this.zones) {
            if (z.ownerId === from.user.id) {
              this.zones.delete(id);
              removed++;
            }
          }
        }
        if (removed > 0) {
          const hist = this.pushHistory(from.user.name, from.user.color ?? "",
            releaseEveryone ? "liberou todas as zonas da sala" : "liberou todas as suas zonas");
          this.emitCoopDelta("zone.update", [...this.zones.values()], false, hist);
        }
        return;
      }

      case "zone.request_access": {
        const id = Math.floor(Number(data.id) || 0);
        const z = this.zones.get(id);
        if (!z || z.ownerId === from.user.id) return;
        const lbl = zoneLabel(z);
        this.pushHistory(from.user.name, from.user.color ?? "", `pediu acesso a ${lbl} (${z.ownerName})`);
        for (const c of this.clients) {
          if (c.user.id === z.ownerId) {
            send(c.ws, {
              t: "coop_fx",
              kind: "zone_request",
              zoneId: z.id,
              fromId: from.user.id,
              by: from.user.name,
              color: from.user.color ?? "",
              text: `${from.user.name} pediu acesso a ${lbl}`,
            });
          }
        }
        return;
      }

      case "zone.deny_access": {
        const id = Math.floor(Number(data.id) || 0);
        const targetId = cleanText(data.targetId, 64);
        const z = this.zones.get(id);
        if (!z || z.ownerId !== from.user.id) return;
        const lbl = zoneLabel(z);
        this.pushHistory(from.user.name, from.user.color ?? "", `recusou acesso a ${lbl}`);
        for (const c of this.clients) {
          if (targetId ? c.user.id === targetId : c.user.id !== from.user.id) {
            send(c.ws, {
              t: "coop_fx",
              kind: "zone_denied",
              zoneId: z.id,
              fromId: from.user.id,
              by: from.user.name,
              color: from.user.color ?? "",
              text: `${from.user.name} manteve ${lbl} travada`,
            });
          }
        }
        return;
      }

      case "vst.suggest_bounce": {
        const plugin = cleanText(data.plugin, 64) || "plugin ausente";
        const forUser = cleanText(data.forUser, 32);
        const now = Date.now();
        const msgText = forUser
          ? `[Bounce] Sugestao: consolidar/bounce de "${plugin}" (ausente para ${forUser})`
          : `[Bounce] Sugestao: consolidar/bounce de "${plugin}"`;
        const chatMsg: CoopChatMessage = {
          id: this.nextCoopId++,
          fromId: from.user.id,
          by: from.user.name,
          color: from.user.color ?? "",
          text: msgText,
          time: fmtHHMM(now),
          at: now,
        };
        this.chat.push(chatMsg);
        if (this.chat.length > 100) this.chat.shift();
        this.chatSeq++;
        const hist = this.pushHistory(from.user.name, from.user.color ?? "", `sugeriu bounce de ${plugin}`);
        this.emitCoopDelta("chat.add", chatMsg, false, hist);
        return;
      }

      case "todo.add": {
        const text = cleanText(data.text, 120);
        if (!text) return;
        const item: CoopTodoItem = {
          id: this.nextTodoId++,
          text,
          done: false,
          by: from.user.name,
          byId: from.user.id,
          time: fmtHHMM(Date.now()),
        };
        this.todos.push(item);
        if (this.todos.length > 50) this.todos.shift();
        const hist = this.pushHistory(from.user.name, from.user.color ?? "", `adicionou tarefa "${text.slice(0, 40)}"`);
        this.savePersisted();
        this.emitCoopDelta("todo.update", this.todos, false, hist);
        return;
      }

      case "todo.toggle": {
        const id = Math.floor(Number(data.id) || 0);
        const item = this.todos.find((t) => t.id === id);
        if (!item) return;
        item.done = !item.done;
        item.doneBy = item.done ? from.user.name : undefined;
        const hist = this.pushHistory(from.user.name, from.user.color ?? "", `${item.done ? "concluiu" : "reabriu"} "${item.text.slice(0, 40)}"`);
        this.savePersisted();
        this.emitCoopDelta("todo.update", this.todos, false, hist);
        return;
      }

      case "todo.del": {
        const id = Math.floor(Number(data.id) || 0);
        const idx = this.todos.findIndex((t) => t.id === id);
        if (idx < 0) return;
        const item = this.todos[idx];
        if (from.user.id !== this.leaderId && item.byId && item.byId !== from.user.id) return;
        this.todos.splice(idx, 1);
        this.savePersisted();
        this.emitCoopDelta("todo.update", this.todos);
        return;
      }

      case "vst.missing": {
        const raw = Array.isArray(data.plugins) ? data.plugins : [];
        const plugins = [...new Set(raw.map((v) => cleanText(v, 64)).filter(Boolean))].slice(0, 32);
        let hist: CoopHistoryItem | undefined;
        if (plugins.length === 0) {
          this.missingVsts.delete(from.user.id);
        } else {
          this.missingVsts.set(from.user.id, { userId: from.user.id, by: from.user.name, plugins });
          const preview = plugins.slice(0, 4).join(", ") + (plugins.length > 4 ? ` (+${plugins.length - 4})` : "");
          hist = this.pushHistory(from.user.name, from.user.color ?? "", `sem plugins: ${preview}`);
        }
        this.emitCoopDelta("vsts.update", [...this.missingVsts.values()], false, hist);
        return;
      }

      case "checkpoint.save": {
        if (from.user.id !== this.leaderId) {
          send(from.ws, { t: "error", code: "not_leader", msg: "Apenas o host pode salvar checkpoints" });
          return;
        }
        const label = cleanText(data.label, 64) || "Checkpoint";
        const flpInline = typeof data.flp === "string" && data.flp.length > 0 ? data.flp : (this.flp ?? "");
        const flpHashIn = typeof data.flpHash === "string" && HEX64.test(data.flpHash) ? data.flpHash : "";
        const flpSizeIn = typeof data.flpSize === "number" && data.flpSize > 0 ? Math.floor(data.flpSize) : 0;
        const id = this.nextCheckpointId++;
        const version = `v${String(id).padStart(2, "0")}`;
        const now = Date.now();
        const recent = this.history.slice(this.lastCheckpointHistIdx);
        const summary = recent.length > 0
          ? recent.slice(-3).map((h) => `${h.by} ${h.text}`).join("; ").slice(0, 140)
          : "Sem alteracoes registradas desde o ponto anterior";
        this.lastCheckpointHistIdx = this.history.length;

        const cp: InternalCheckpoint = {
          id,
          version,
          label,
          by: from.user.name,
          time: fmtHHMM(now),
          at: now,
          summary,
          ...(flpHashIn ? { flpHash: flpHashIn, flpSize: flpSizeIn, compressed: true } : {}),
          ...(flpInline ? { flpInline } : {}),
        };
        if (flpInline) {
          this.flp = flpInline;
          this.flpPersistDirty = true;
        }
        this.checkpoints.push(cp);
        if (this.checkpoints.length > MAX_CHECKPOINTS) this.checkpoints.shift();
        const hist = this.pushHistory(from.user.name, from.user.color ?? "", `salvou checkpoint ${version} "${label}"`);
        if (flpInline && !cp.flpHash) {
          const raw = Buffer.from(flpInline, "base64");
          if (raw.length > 0) {
            zlib.gzip(raw, (err, gz) => {
              if (err || this.ended) return;
              void storeBlobBuffer(this.blobKey, gz).then((ref) => {
                if (ref && !this.ended) {
                  cp.flpHash = ref.hash;
                  cp.flpSize = ref.size;
                  cp.compressed = true;
                  delete cp.flpInline; // release RAM copy once persisted as blob
                  this.emitCoopDelta("checkpoint.update", this.checkpointViews());
                }
              }).catch(() => {});
            });
          }
        }
        this.savePersisted();
        this.emitCoopDelta("checkpoint.update", this.checkpointViews(), false, hist);
        return;
      }

      case "checkpoint.restore": {
        if (from.user.id !== this.leaderId) {
          send(from.ws, { t: "error", code: "not_leader", msg: "Apenas o host pode restaurar checkpoints" });
          return;
        }
        const id = typeof data.id === "number" ? Math.floor(data.id) : -1;
        const cp = this.checkpoints.find((c) => c.id === id);
        if (!cp) {
          send(from.ws, { t: "error", code: "not_found", msg: "Checkpoint nao encontrado" });
          return;
        }
        const finishRestore = (flpB64?: string) => {
          if (this.ended || !this.clients.has(from)) return;
          if (cp.flpHash) {
            this.projectSwap(from, {
              ...(flpB64 ? { flp: flpB64 } : {}),
              flpHash: cp.flpHash,
              flpSize: cp.flpSize,
              compressed: cp.compressed ?? true,
            }, true);
          } else if (flpB64) {
            this.projectSwap(from, { flp: flpB64 }, true);
          } else {
            send(from.ws, { t: "error", code: "no_snapshot", msg: "Checkpoint sem arquivo .flp associado" });
            return;
          }
          const hist = this.pushHistory(from.user.name, from.user.color ?? "", `restaurou checkpoint ${cp.version} "${cp.label}"`);
          this.emitCoopDelta("checkpoint.update", this.checkpointViews(), false, hist);
        };
        if (cp.flpInline) {
          finishRestore(cp.flpInline);
        } else if (cp.flpHash) {
          // If any peer lacks CAP_FLP_BLOB, hydrate inline base64 from the stored gzipped blob asynchronously.
          const needsInline = [...this.clients].some((c) => !c.caps?.has(CAP_FLP_BLOB));
          if (!needsInline) {
            finishRestore(undefined);
          } else {
            void readBlobBuffer(this.blobKey, cp.flpHash).then((buf) => {
              if (!buf) { finishRestore(undefined); return; }
              if (cp.compressed ?? true) {
                zlib.gunzip(buf, (err, raw) => finishRestore(!err && raw ? raw.toString("base64") : undefined));
              } else {
                finishRestore(buf.toString("base64"));
              }
            }).catch(() => finishRestore(undefined));
          }
        } else {
          send(from.ws, { t: "error", code: "no_snapshot", msg: "Checkpoint sem arquivo .flp associado" });
        }
        return;
      }

      case "syncplay.toggle": {
        const next = typeof data.enabled === "boolean" ? data.enabled : !this.syncPlayEnabled;
        if (next === this.syncPlayEnabled) return;
        this.syncPlayEnabled = next;
        const hist = this.pushHistory(from.user.name, from.user.color ?? "", next ? "ativou Sync Play" : "desativou Sync Play");
        this.emitCoopDelta("syncplay.update", { enabled: this.syncPlayEnabled, by: from.user.name }, false, hist);
        return;
      }

      case "transport.sync": {
        if (!this.syncPlayEnabled) return;
        const now = Date.now();
        if (now - this.lastTransportAt < SYNC_PLAY_DEBOUNCE_MS && this.lastTransportBy !== from.user.id) return;
        this.lastTransportAt = now;
        this.lastTransportBy = from.user.id;
        const playing = Boolean(data.playing);
        const bar = typeof data.bar === "number" && Number.isFinite(data.bar) ? Math.max(0, Math.floor(data.bar)) : undefined;
        const mode = typeof data.mode === "number" && (data.mode === 0 || data.mode === 1) ? data.mode : undefined;
        const pos = typeof data.pos === "number" && Number.isFinite(data.pos) && data.pos >= 0 ? Math.floor(data.pos) : undefined;
        for (const c of this.clients) {
          if (c === from) continue;
          send(c.ws, {
            t: "coop_fx",
            kind: "transport",
            fromId: from.user.id,
            by: from.user.name,
            color: from.user.color ?? "",
            playing,
            ...(bar !== undefined ? { bar } : {}),
            ...(mode !== undefined ? { mode } : {}),
            ...(pos !== undefined ? { pos } : {}),
          });
        }
        return;
      }

      case "export": {
        const ts = new Date().toISOString().replace(/[:.]/g, "-").slice(0, 19);
        const filename = `flcoop-historico-${this.code}-${ts}.md`;
        const content = this.buildMdExport();
        send(from.ws, { t: "coop_export", format: "md", filename, content });
        return;
      }
    }
  }
}
