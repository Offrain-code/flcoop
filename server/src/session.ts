import crypto from "crypto";
import { WebSocket } from "ws";
import { addWsEgress } from "./egress";
import {
  CoopCheckItem, CoopComment, CoopDecision, CoopPollView, CoopSplitEntry,
  LOCK_TTL_MS, NotesMode, Op, PeerInfo, Role, ServerMsg, UnitKey, UserInfo,
} from "./protocol";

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

interface InternalSplit {
  id: string;
  name: string;
  ops: number;
  notes: number;
  params: number;
  clips: number;
  other: number;
}

interface LeaveMark {
  seq: number;
  comments: number;
  decisions: number;
  at: number;
}

function cleanText(v: unknown, max: number): string {
  return String(v ?? "").replace(/[\u0000-\u001f\u007f]/g, " ").trim().slice(0, max);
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

const sha = (v: string) => crypto.createHash("sha256").update(v, "utf8").digest();

// One session = one slot. Everything a session holds (clients, locks, snapshot, ops, sample
// files via blobKey) stays inside it: no message from one session ever reaches another.
export class Session {
  readonly code: string;
  readonly blobKey = crypto.randomBytes(32).toString("hex"); // sample store access (blobs.ts)
  readonly leaderResumeToken = crypto.randomBytes(32).toString("hex"); // secret token to reclaim leadership in grace period
  leaderId: string;
  lastActive = Date.now(); // any message from any member; idle sessions are closed
  readonly endsAt: number | null; // time limit (null = none)
  readonly notesMode: NotesMode;   // the host's choice, fixed for the session
  readonly hostVersion: string;    // flim client version reported by the host (S12)
  private pwHash: Buffer;
  private ended = false;
  private clients = new Set<Client>();
  private locks = new Map<UnitKey, Lock>();
  private seq = 0;
  private flp: string | null = null;
  private epoch = 0;
  private onEmpty: () => void;
  private leaderGraceTimer: NodeJS.Timeout | null = null;
  private leaderGraceMs: number;
  // Phase 3 Step 2: collaborative overlay state (per-session isolated)
  private readonly startedAt = Date.now();
  private nextCoopId = 1;
  private polls: InternalPoll[] = [];
  private comments: CoopComment[] = [];
  private decisions: CoopDecision[] = [];
  private checklist: CoopCheckItem[] = [];
  private splits = new Map<string, InternalSplit>();
  private leaveMarks = new Map<string, LeaveMark>();
  private totalEditOps = 0;

  constructor(code: string, password: string, leader: Client, endsAt: number | null, onEmpty: () => void,
              notesMode: NotesMode = "lock", leaderGraceMs = 0, hostVersion = "") {
    this.code = code;
    this.endsAt = endsAt;
    this.notesMode = notesMode;
    this.hostVersion = hostVersion;
    this.leaderGraceMs = leaderGraceMs;
    this.pwHash = sha(password);
    this.leaderId = leader.user.id;
    this.onEmpty = onEmpty;
    this.add(leader);
  }

  passwordOk(given: unknown): boolean {
    return crypto.timingSafeEqual(sha(typeof given === "string" ? given : ""), this.pwHash);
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
    return [...this.clients].map((c) => ({ id: c.user.id, name: c.user.name, role: c.role }));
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

  add(client: Client, resumeToken?: string, clientVer = ""): void {
    // Leader returning within grace period must present the secret resume token.
    if (client.user.id === this.leaderId && this.leaderGraceTimer && resumeToken &&
        resumeToken.length === this.leaderResumeToken.length &&
        crypto.timingSafeEqual(Buffer.from(resumeToken, "utf8"), Buffer.from(this.leaderResumeToken, "utf8"))) {
      clearTimeout(this.leaderGraceTimer);
      this.leaderGraceTimer = null;
      client.role = "leader";
    }
    this.clients.add(client);
    const mismatch = Boolean(this.hostVersion && clientVer && this.hostVersion !== clientVer);
    send(client.ws, {
      t: "welcome", session: this.code, role: client.role, you: client.user, peers: this.peers(), blob: this.blobKey,
      ends_in: this.endsAt === null ? 0 : Math.max(1, this.endsAt - Date.now()), notes: this.notesMode,
      ...(client.role === "leader" ? { resume: this.leaderResumeToken } : {}),
      ...(this.hostVersion ? { host_ver: this.hostVersion } : {}),
      ...(mismatch ? { ver_mismatch: true } : {}),
    });
    send(client.ws, { t: "snapshot", flp: this.flp, epoch: this.epoch });
    send(client.ws, { t: "lock_state", locks: [...this.locks].map(([key, l]) => ({ key, owner: l.owner })) });
    this.ensureSplit(client.user);
    const catchup = this.buildCatchup(client.user.id);
    this.sendCoopState(client, catchup);
    this.broadcast({ t: "presence", peers: this.peers() }, client);
  }

  // Leader seeds the initial project blob (host upload).
  setSnapshot(from: Client, flp: string): void {
    if (from.user.id !== this.leaderId) {
      send(from.ws, { t: "error", code: "not_leader", msg: "Only the party leader can set the project." });
      return;
    }
    this.flp = flp;
    // epoch unchanged for the initial seed; members already got it via welcome/snapshot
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
    this.broadcast({ t: "project_swap", flp, epoch: this.epoch }, from);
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
    if (op.kind !== "cur" && op.kind !== "focus" && op.kind !== "state.req") {
      this.recordSplitOp(from.user, op.kind);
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
    let pollChanged = false;
    for (const p of this.polls) {
      if (!p.closed && p.closesAt > 0 && now >= p.closesAt) {
        this.finalizePoll(p);
        pollChanged = true;
      }
    }
    if (pollChanged) this.broadcastCoopState();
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
      seq: this.totalEditOps,
      comments: this.comments.length,
      decisions: this.decisions.length,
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

    // leader leaving: immediate close if graceful (bye) or no grace period; otherwise hold room for leaderGraceMs.
    if (client.user.id === this.leaderId) {
      if (!graceful && this.leaderGraceMs > 0 && this.clients.size > 0) {
        this.broadcast({ t: "presence", peers: this.peers() });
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
      this.broadcast({ t: "presence", peers: this.peers() });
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

  // ---- Phase 3 Step 2: Collaborative Overlay State (S2, S5, S6, S7, S8, S9, S15, S16, U11, Sticky) ----

  private ensureSplit(user: UserInfo): InternalSplit {
    let s = this.splits.get(user.id);
    if (!s) {
      s = { id: user.id, name: user.name, ops: 0, notes: 0, params: 0, clips: 0, other: 0 };
      this.splits.set(user.id, s);
    } else {
      s.name = user.name;
    }
    return s;
  }

  private recordSplitOp(user: UserInfo, kind: string): void {
    const s = this.ensureSplit(user);
    s.ops += 1;
    this.totalEditOps += 1;
    if (kind.startsWith("note")) s.notes += 1;
    else if (kind.startsWith("param")) s.params += 1;
    else if (kind.startsWith("clip") || kind.startsWith("pl.")) s.clips += 1;
    else s.other += 1;
  }

  private buildCatchup(userId: string): string {
    const mark = this.leaveMarks.get(userId);
    if (!mark) return "";
    this.leaveMarks.delete(userId);
    const dOps = Math.max(0, this.totalEditOps - mark.seq);
    const dCom = Math.max(0, this.comments.length - mark.comments);
    const dDec = Math.max(0, this.decisions.length - mark.decisions);
    if (dOps === 0 && dCom === 0 && dDec === 0) return "";
    return `Enquanto fora: +${dOps} ops, +${dCom} comentarios, +${dDec} decisoes`;
  }

  private splitViews(): CoopSplitEntry[] {
    const list = [...this.splits.values()].sort((a, b) => b.ops - a.ops);
    const total = list.reduce((acc, x) => acc + x.ops, 0);
    return list.map((x) => ({
      id: x.id, name: x.name, ops: x.ops, notes: x.notes, params: x.params, clips: x.clips, other: x.other,
      pct: total > 0 ? Math.round((x.ops * 100) / total) : 0,
    }));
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
    this.decisions.push({
      id: this.nextCoopId++,
      by: p.by,
      text: `[VOTACAO] ${p.question} -> ${winner}`,
      at: Date.now(),
    });
    if (this.decisions.length > 40) this.decisions.shift();
  }

  private sendCoopState(client: Client, catchup = ""): void {
    send(client.ws, {
      t: "coop_state",
      polls: this.pollViewsFor(client.user.id),
      comments: this.comments,
      decisions: this.decisions,
      checklist: this.checklist,
      splits: this.splitViews(),
      catchup,
      totalOps: this.totalEditOps,
      startedAt: this.startedAt,
    });
  }

  private broadcastCoopState(): void {
    for (const c of this.clients) this.sendCoopState(c);
  }

  private buildCsvExport(): string {
    const rows = ["author,ops,notes,params,clips,other,share_pct"];
    for (const s of this.splitViews()) {
      const safeName = `"${s.name.replace(/"/g, '""')}"`;
      rows.push(`${safeName},${s.ops},${s.notes},${s.params},${s.clips},${s.other},${s.pct}`);
    }
    return rows.join("\n") + "\n";
  }

  private buildMdExport(): string {
    const durMin = Math.max(1, Math.round((Date.now() - this.startedAt) / 60_000));
    const lines: string[] = [
      `# flim Session Summary (Slot ${this.code})`,
      `- Duration: ~${durMin} min | Total edits: ${this.totalEditOps} ops`,
      `- Participants: ${this.splitViews().map((s) => `${s.name} (${s.pct}%)`).join(", ") || "none"}`,
      "",
      "## Split-Sheet (S7)",
      "| Author | Ops | Notes | Params | Clips | Share |",
      "|---|---:|---:|---:|---:|---:|",
      ...this.splitViews().map((s) => `| ${s.name} | ${s.ops} | ${s.notes} | ${s.params} | ${s.clips} | ${s.pct}% |`),
      "",
      "## Decisions (S5)",
      ...(this.decisions.length ? this.decisions.map((d) => `- **${d.by}:** ${d.text}`) : ["- (none)"]),
      "",
      "## Release Checklist (U11)",
      ...(this.checklist.length
        ? this.checklist.map((c) => `- [${c.done ? "x" : " "}] ${c.label}${c.locked ? " [LOCKED]" : ""} (${c.by})`)
        : ["- (none)"]),
      "",
      "## Comments & Sticky Notes (S6 / S16)",
      ...(this.comments.length
        ? this.comments.map((c) => {
            const tag = c.kind === "sticky" ? "[STICKY]" : c.kind === "nomination" ? "[REVIEW]" : "[NOTE]";
            const loc = c.target ? ` @ ${c.target}` : "";
            return `- [${c.resolved ? "x" : " "}] ${tag}${loc} **${c.by}:** ${c.text}`;
          })
        : ["- (none)"]),
      "",
    ];
    return lines.join("\n");
  }

  handleCoop(from: Client, action: string, rawData?: Record<string, unknown>): void {
    const data = rawData && typeof rawData === "object" ? rawData : {};
    switch (action) {
      case "sync":
        this.sendCoopState(from);
        return;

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

      case "comment.add": {
        const text = cleanText(data.text, 140);
        if (!text) return;
        const k = data.kind === "sticky" ? "sticky" : data.kind === "nomination" ? "nomination" : "comment";
        const target = cleanText(data.target, 32);
        const pat = typeof data.pat === "number" ? Math.trunc(data.pat) : -1;
        const tick = typeof data.tick === "number" ? Math.trunc(data.tick) : 0;
        const y = typeof data.y === "number" ? Math.trunc(data.y) : 0;
        this.comments.push({
          id: this.nextCoopId++,
          by: from.user.name,
          text,
          kind: k,
          target,
          pat,
          tick,
          y,
          resolved: false,
          at: Date.now(),
        });
        if (this.comments.length > 40) this.comments.shift();
        this.broadcastCoopState();
        return;
      }

      case "comment.resolve": {
        const id = Number(data.id);
        const item = this.comments.find((c) => c.id === id);
        if (!item) return;
        item.resolved = typeof data.resolved === "boolean" ? data.resolved : !item.resolved;
        this.broadcastCoopState();
        return;
      }

      case "comment.del": {
        const id = Number(data.id);
        const idx = this.comments.findIndex((c) => c.id === id);
        if (idx < 0) return;
        this.comments.splice(idx, 1);
        this.broadcastCoopState();
        return;
      }

      case "decision.add": {
        const text = cleanText(data.text, 140);
        if (!text) return;
        this.decisions.push({ id: this.nextCoopId++, by: from.user.name, text, at: Date.now() });
        if (this.decisions.length > 40) this.decisions.shift();
        this.broadcastCoopState();
        return;
      }

      case "check.add": {
        const label = cleanText(data.label, 64);
        if (!label) return;
        this.checklist.push({ id: this.nextCoopId++, label, done: false, locked: false, by: from.user.name });
        if (this.checklist.length > 24) this.checklist.shift();
        this.broadcastCoopState();
        return;
      }

      case "check.toggle": {
        const id = Number(data.id);
        const item = this.checklist.find((c) => c.id === id);
        if (!item) return;
        if (typeof data.locked === "boolean") {
          if (from.user.id !== this.leaderId) return; // only leader can lock/unlock release items
          item.locked = data.locked;
        }
        if (typeof data.done === "boolean") {
          if (item.locked && from.user.id !== this.leaderId) return;
          item.done = data.done;
        }
        this.broadcastCoopState();
        return;
      }

      case "export": {
        const fmt = data.format === "csv" ? "csv" : "md";
        const ts = new Date().toISOString().replace(/[:.]/g, "-").slice(0, 19);
        const filename = fmt === "csv" ? `flim-split-${this.code}-${ts}.csv` : `flim-summary-${this.code}-${ts}.md`;
        const content = fmt === "csv" ? this.buildCsvExport() : this.buildMdExport();
        send(from.ws, { t: "coop_export", format: fmt, filename, content });
        return;
      }
    }
  }
}
