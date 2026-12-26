import crypto from "crypto";
import { WebSocket } from "ws";
import { addWsEgress } from "./egress";
import {
  CoopChatMessage, CoopClaim, CoopHistoryItem, CoopInviteView, CoopMissingVstReport, CoopPollView, CoopStickyNote,
  LOCK_TTL_MS, NotesMode, Op, PeerInfo, Role, ServerMsg, UnitKey, UserInfo,
} from "./protocol";

interface InternalInvite {
  code: string; // normalized 6-char uppercase (e.g. "A7K9M2")
  oneTime: boolean;
  expiresAt: number;
}

const INVITE_ALPHABET = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
function normalizeInviteCode(v: unknown): string {
  return String(v ?? "").toUpperCase().replace(/[^A-Z0-9]/g, "").slice(0, 12);
}
function genInviteCode(): string {
  const bytes = crypto.randomBytes(6);
  let out = "";
  for (let i = 0; i < 6; i++) out += INVITE_ALPHABET[bytes[i] % INVITE_ALPHABET.length];
  return out;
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

function cleanText(v: unknown, max: number): string {
  return String(v ?? "").replace(/[\u0000-\u001f\u007f]/g, " ").trim().slice(0, max);
}

function cleanName(v: unknown): string {
  return String(v ?? "").replace(/[\u0000-\u001f\u007f"\\<>]/g, "").trim().slice(0, 24);
}

function cleanColor(v: unknown): string {
  const s = String(v ?? "").trim().replace(/^#/, "");
  return /^[0-9a-fA-F]{6}$/.test(s) ? `#${s.toUpperCase()}` : "";
}

function fmtHHMM(ts: number): string {
  const d = new Date(ts);
  return `${String(d.getHours()).padStart(2, "0")}:${String(d.getMinutes()).padStart(2, "0")}`;
}

export interface Client {
  ws: WebSocket;
  user: UserInfo;
  role: Role;
  alive: boolean; // for ping/pong liveness
  ip: string;
}

interface Lock {
  owner: string; // user id
  at: number;
}

function sendRaw(ws: WebSocket, data: string, bytes: number): void {
  if (ws.readyState !== WebSocket.OPEN) return;
  addWsEgress(ws, bytes);
  ws.send(data);
}

export function send(ws: WebSocket, msg: ServerMsg): void {
  if (ws.readyState !== WebSocket.OPEN) return;
  const data = JSON.stringify(msg);
  sendRaw(ws, data, Buffer.byteLength(data));
}

export function hashPasswordAsync(pw: string, salt: Buffer): Promise<Buffer> {
  return new Promise((resolve, reject) => {
    crypto.scrypt(pw, salt, 32, (err, derivedKey) => {
      if (err) reject(err);
      else resolve(derivedKey);
    });
  });
}

const MAX_CLAIMS = 64;

// One session = one slot. Everything a session holds (clients, locks, snapshot, ops, sample
// files via blobKey) stays inside it: no message from one session ever reaches another.
export class Session {
  readonly code: string;
  readonly blobKey = crypto.randomBytes(32).toString("hex"); // sample store access (blobs.ts)
  leaderResumeToken = crypto.randomBytes(32).toString("hex"); // secret token to reclaim leadership in grace period
  leaderId: string;
  lastActive = Date.now(); // any message from any member; idle sessions are closed
  readonly endsAt: number | null; // time limit (null = none)
  readonly notesMode: NotesMode;   // the host's choice, fixed for the session
  readonly hostVersion: string;    // flim client version reported by the host (S12)
  private readonly pwSalt: Buffer;
  private readonly pwHash: Buffer;
  private ended = false;
  private clients = new Set<Client>();
  private locks = new Map<UnitKey, Lock>();
  private seq = 0;
  private flp: string | null = null;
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
  private claims = new Map<string, CoopClaim>();
  private missingVsts = new Map<string, CoopMissingVstReport>();
  private leaveMarks = new Map<string, LeaveMark>();
  private memberResumeTokens = new Map<string, string>();
  private totalEditOps = 0;
  private chatSeq = 0;
  private historySeq = 0;
  private lastOpHistoryBroadcast = 0;
  private coopRev = 0;
  private lastBroadcastCoopRev = 0;

  constructor(code: string, pwSalt: Buffer, pwHash: Buffer, leader: Client, endsAt: number | null, onEmpty: () => void,
              notesMode: NotesMode = "lock", leaderGraceMs = 0, hostVersion = "") {
    this.code = code;
    this.endsAt = endsAt;
    this.notesMode = notesMode;
    this.hostVersion = hostVersion;
    this.leaderGraceMs = leaderGraceMs;
    this.pwSalt = pwSalt;
    this.pwHash = pwHash;
    this.leaderId = leader.user.id;
    this.onEmpty = onEmpty;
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

  touch(): void {
    this.lastActive = Date.now();
  }

  ips(): string[] {
    return [...new Set([...this.clients].map((c) => c.ip))];
  }

  // Close the session for everyone (idle / time limit): the slot is free again.
  end(code: string, msg: string, cooldown?: number): void {
    for (const c of this.clients) {
      send(c.ws, { t: "error", code, msg, ...(cooldown ? { cooldown } : {}) });
      c.ws.close(4002, code);
    }
    this.clients.clear();
    this.locks.clear();
    this.flp = null;
    this.finish();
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

  private broadcast(msg: ServerMsg, except?: Client): void {
    if (this.clients.size === 0 || (except && this.clients.size === 1)) return;
    const data = JSON.stringify(msg);
    const bytes = Buffer.byteLength(data);
    for (const c of this.clients) if (c !== except) sendRaw(c.ws, data, bytes);
  }

  private clientOf(ws: WebSocket): Client | undefined {
    for (const c of this.clients) if (c.ws === ws) return c;
    return undefined;
  }

  private markCoopDirty(): void {
    this.coopRev += 1;
  }

  private pushHistory(by: string, color: string, text: string): void {
    const now = Date.now();
    this.historySeq += 1;
    this.history.push({ id: this.nextCoopId++, by, color, text, time: fmtHHMM(now), at: now });
    if (this.history.length > 80) this.history.shift();
    this.markCoopDirty();
  }

  private recordEditHistory(user: UserInfo, kind: string): void {
    this.totalEditOps += 1;
    let grp = "alteracoes";
    let verb = "fez alteracoes no projeto";
    if (kind.startsWith("note")) { grp = "notes"; verb = "editou notas no Piano Roll"; }
    else if (kind.startsWith("param")) { grp = "params"; verb = "ajustou parametros / mixer"; }
    else if (kind.startsWith("clip") || kind.startsWith("pl.")) { grp = "clips"; verb = "editou clips na Playlist"; }
    else if (kind.startsWith("chan") || kind.startsWith("plug")) { grp = "chan"; verb = "alterou canais / plugins"; }
    else if (kind.startsWith("pat")) { grp = "pat"; verb = "alterou patterns"; }

    const now = Date.now();
    const last = this.history[this.history.length - 1];
    if (last && last.userId === user.id && last.opGroup === grp && now - last.at < 20_000) {
      last.opCount = (last.opCount ?? 1) + 1;
      last.by = user.name;
      last.color = user.color ?? "";
      last.text = `${verb} (x${last.opCount})`;
      last.at = now;
      last.time = fmtHHMM(now);
    } else {
      this.historySeq += 1;
      this.history.push({
        id: this.nextCoopId++,
        by: user.name,
        color: user.color ?? "",
        text: verb,
        time: fmtHHMM(now),
        at: now,
        userId: user.id,
        opGroup: grp,
        opCount: 1,
      });
      if (this.history.length > 80) this.history.shift();
    }
    this.markCoopDirty();
    if (now - this.lastOpHistoryBroadcast >= 2500) {
      this.lastOpHistoryBroadcast = now;
      this.broadcastCoopState(false);
    }
  }

  add(client: Client, resumeToken?: string, clientVer = "", viaInvite = false): void {
    // Leader returning within grace period must present the secret resume token.
    if (this.isLeaderInGrace(client.user.id) && this.leaderResumeOk(resumeToken)) {
      clearTimeout(this.leaderGraceTimer!);
      this.leaderGraceTimer = null;
      client.role = "leader";
    }
    this.clients.add(client);
    const catchup = this.buildCatchup(client.user.id);
    const joinText = client.role === "leader" ? "abriu a sessao" : (viaInvite ? "entrou por convite curto" : "entrou na sessao");
    this.pushHistory(client.user.name, client.user.color ?? "", joinText);
    const mismatch = Boolean(this.hostVersion && clientVer && this.hostVersion !== clientVer);
    let resumeForClient = this.leaderResumeToken;
    if (client.role !== "leader") {
      let tok = this.memberResumeTokens.get(client.user.id);
      if (!tok) {
        tok = crypto.randomBytes(32).toString("hex");
        this.memberResumeTokens.set(client.user.id, tok);
      }
      resumeForClient = tok;
    }
    send(client.ws, {
      t: "welcome", session: this.code, role: client.role, you: client.user, peers: this.peers(), blob: this.blobKey,
      ends_in: this.endsAt === null ? 0 : Math.max(1, this.endsAt - Date.now()), notes: this.notesMode,
      resume: resumeForClient,
      ...(this.hostVersion ? { host_ver: this.hostVersion } : {}),
      ...(mismatch ? { ver_mismatch: true } : {}),
    });
    send(client.ws, { t: "snapshot", flp: this.flp, epoch: this.epoch });
    send(client.ws, { t: "lock_state", locks: [...this.locks].map(([key, l]) => ({ key, owner: l.owner })) });
    this.sendCoopState(client, catchup);
    this.broadcast({ t: "presence", peers: this.peers() }, client);
    for (const c of this.clients) if (c !== client) this.sendCoopState(c);
    this.lastBroadcastCoopRev = this.coopRev;
  }

  // Leader seeds the initial project blob (host upload).
  setSnapshot(from: Client, flp: string): void {
    if (from.user.id !== this.leaderId) {
      send(from.ws, { t: "error", code: "not_leader", msg: "Only the party leader can set the project." });
      return;
    }
    this.flp = flp;
    this.broadcast({ t: "snapshot", flp: this.flp, epoch: this.epoch }, from);
  }

  // Leader swaps the whole project; members must resync. Clears all locks.
  projectSwap(from: Client, flp: string): void {
    if (from.user.id !== this.leaderId) {
      send(from.ws, { t: "error", code: "not_leader", msg: "Can't change FLP as non party leader" });
      return;
    }
    this.flp = flp;
    this.epoch += 1;
    this.locks.clear();
    this.notes.length = 0;
    this.claims.clear();
    this.missingVsts.clear();
    this.pushHistory(from.user.name, from.user.color ?? "", "trocou o projeto (.flp)");
    this.broadcast({ t: "project_swap", flp, epoch: this.epoch }, from);
    this.broadcastCoopState();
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
    this.seq += 1;
    if (op.kind !== "cur" && op.kind !== "focus" && op.kind !== "state.req" && op.kind !== "state.full") {
      this.recordEditHistory(from.user, op.kind);
    }
    this.broadcast({ t: "op", seq: this.seq, from: from.user.id, op }, from);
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
    let coopChanged = false;
    for (const p of this.polls) {
      if (!p.closed && p.closesAt > 0 && now >= p.closesAt) {
        this.finalizePoll(p);
        coopChanged = true;
      }
    }
    for (const [code, inv] of this.invites) {
      if (now >= inv.expiresAt) {
        this.invites.delete(code);
        coopChanged = true;
      }
    }
    if (coopChanged) {
      this.broadcastCoopState(true);
    } else if (this.coopRev !== this.lastBroadcastCoopRev && now - this.lastOpHistoryBroadcast >= 2500) {
      this.lastOpHistoryBroadcast = now;
      this.broadcastCoopState(false);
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
    this.clients.delete(client);

    // release this user's locks
    for (const [key, l] of this.locks) {
      if (l.owner === client.user.id) {
        this.locks.delete(key);
        this.broadcast({ t: "lock_released", key });
      }
    }
    // release claims owned by this user (promoting queue) & clear VST report
    this.missingVsts.delete(client.user.id);
    this.releaseClaimsOf(client.user.id);

    // leader leaving: immediate close if graceful (bye) or no grace period; otherwise hold room for leaderGraceMs.
    if (client.user.id === this.leaderId) {
      if (!graceful && this.leaderGraceMs > 0 && this.clients.size > 0) {
        this.pushHistory(client.user.name, client.user.color ?? "", "perdeu conexao (aguardando reconexao)");
        this.broadcast({ t: "presence", peers: this.peers() });
        this.broadcastCoopState();
        if (this.leaderGraceTimer) clearTimeout(this.leaderGraceTimer);
        this.leaderGraceTimer = setTimeout(() => {
          this.leaderGraceTimer = null;
          for (const c of this.clients) {
            send(c.ws, { t: "leader_left" });
            c.ws.close(4000, "leader_left");
          }
          this.clients.clear();
          this.locks.clear();
          this.flp = null;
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
      this.pushHistory(client.user.name, client.user.color ?? "", "saiu da sessao");
      this.broadcast({ t: "presence", peers: this.peers() });
      this.broadcastCoopState();
    }

    if (this.clients.size === 0) {
      this.locks.clear();
      this.flp = null;
      this.finish();
    }
  }

  allClients(): Client[] {
    return [...this.clients];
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

  private releaseClaimsOf(userId: string): void {
    for (const [key, cl] of this.claims) {
      cl.queue = cl.queue.filter((q) => q.id !== userId);
      if (cl.ownerId === userId) {
        const next = cl.queue.shift();
        if (next) {
          cl.ownerId = next.id;
          cl.ownerName = next.name;
          cl.ownerColor = next.color;
          this.pushHistory(next.name, next.color, `assumiu ${cl.label} pela fila`);
        } else {
          this.claims.delete(key);
        }
      }
    }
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

  private sendCoopState(client: Client, catchup = ""): void {
    send(client.ws, {
      t: "coop_state",
      polls: this.pollViewsFor(client.user.id),
      chat: this.chat,
      history: this.historyViews(),
      claims: [...this.claims.values()],
      missingVsts: [...this.missingVsts.values()],
      notes: this.notes,
      invites: client.user.id === this.leaderId ? this.inviteViews() : [],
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
          for (const cl of this.claims.values()) {
            if (cl.ownerId === from.user.id) {
              cl.ownerName = from.user.name;
              cl.ownerColor = from.user.color ?? "";
            }
            for (const q of cl.queue) {
              if (q.id === from.user.id) {
                q.name = from.user.name;
                q.color = from.user.color ?? "";
              }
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
        this.chat.push({
          id: this.nextCoopId++,
          fromId: from.user.id,
          by: from.user.name,
          color: from.user.color ?? "",
          text,
          time: fmtHHMM(now),
          at: now,
        });
        if (this.chat.length > 100) this.chat.shift();
        this.broadcastCoopState();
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
        this.pushHistory(from.user.name, from.user.color ?? "", `criou votacao "${question}"`);
        this.broadcastCoopState();
        return;
      }

      case "poll.vote": {
        const pollId = Number(data.pollId);
        const optIdx = Number(data.optionIdx);
        const poll = this.polls.find((p) => p.id === pollId);
        if (!poll || poll.closed || !Number.isInteger(optIdx) || optIdx < 0 || optIdx >= poll.options.length) return;
        poll.votes.set(from.user.id, optIdx);
        this.broadcastCoopState();
        return;
      }

      case "poll.close": {
        const pollId = Number(data.pollId);
        const poll = this.polls.find((p) => p.id === pollId);
        if (!poll || poll.closed) return;
        if (from.user.id !== this.leaderId && from.user.id !== poll.byId) return;
        this.finalizePoll(poll);
        this.broadcastCoopState();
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
        this.notes.push({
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
        });
        if (this.notes.length > 32) this.notes.shift();
        const loc = w === "pl" ? `Playlist c.${Math.max(1, Math.floor(rx / 384) + 1)}` : `Pattern ${rp}`;
        this.pushHistory(from.user.name, from.user.color ?? "", `fixou nota em ${loc}: "${text}"`);
        this.broadcastCoopState();
        return;
      }

      case "note.del": {
        const noteId = Number(data.id);
        const idx = this.notes.findIndex((n) => n.id === noteId);
        if (idx < 0) return;
        const n = this.notes[idx];
        if (from.user.id !== n.fromId && from.user.id !== this.leaderId) return;
        this.notes.splice(idx, 1);
        this.broadcastCoopState();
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
          exHostTok = crypto.randomBytes(24).toString("hex");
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
        this.releaseClaimsOf(target.user.id);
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
        this.sendCoopState(from);
        return;
      }

      case "invite.revoke": {
        if (from.user.id !== this.leaderId) return;
        const code = normalizeInviteCode(data.code);
        if (code && this.invites.delete(code)) this.sendCoopState(from);
        return;
      }

      case "claim.toggle": {
        const key = cleanText(data.key, 48);
        const label = cleanText(data.label, 48) || key;
        if (!key) return;
        const existing = this.claims.get(key);
        if (!existing) {
          if (this.claims.size >= MAX_CLAIMS) {
            const oldest = this.claims.keys().next().value;
            if (oldest) this.claims.delete(oldest);
          }
          this.claims.set(key, {
            key,
            label,
            ownerId: from.user.id,
            ownerName: from.user.name,
            ownerColor: from.user.color ?? "",
            queue: [],
          });
          this.pushHistory(from.user.name, from.user.color ?? "", `reivindicou ${label}`);
        } else if (existing.ownerId === from.user.id) {
          const next = existing.queue.shift();
          if (next) {
            existing.ownerId = next.id;
            existing.ownerName = next.name;
            existing.ownerColor = next.color;
            this.pushHistory(from.user.name, from.user.color ?? "", `passou ${existing.label} para ${next.name}`);
          } else {
            this.claims.delete(key);
            this.pushHistory(from.user.name, from.user.color ?? "", `liberou ${existing.label}`);
          }
        } else {
          const idx = existing.queue.findIndex((q) => q.id === from.user.id);
          if (idx >= 0) {
            existing.queue.splice(idx, 1);
          } else {
            existing.queue.push({ id: from.user.id, name: from.user.name, color: from.user.color ?? "" });
          }
        }
        this.broadcastCoopState();
        return;
      }

      case "vst.missing": {
        const raw = Array.isArray(data.plugins) ? data.plugins : [];
        const plugins = [...new Set(raw.map((v) => cleanText(v, 64)).filter(Boolean))].slice(0, 32);
        if (plugins.length === 0) {
          this.missingVsts.delete(from.user.id);
        } else {
          this.missingVsts.set(from.user.id, { userId: from.user.id, by: from.user.name, plugins });
          const preview = plugins.slice(0, 4).join(", ") + (plugins.length > 4 ? ` (+${plugins.length - 4})` : "");
          this.pushHistory(from.user.name, from.user.color ?? "", `sem plugins: ${preview}`);
        }
        this.broadcastCoopState();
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
