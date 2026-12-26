// flim wire protocol. JSON messages over WebSocket; the `.flp` snapshot is
// carried as base64 in `flp`. Keep this file in sync with the FL client.

export type Role = "leader" | "member";
// How simultaneous piano-roll edits combine (the host picks): "lock" = one person per pattern + channel
// at a time, "merge" = both kept (note identities, engine's notes.merge ops). Clients that can merge
// say so in join.caps; a merge session refuses members that can't.
export type NotesMode = "lock" | "merge";
export const CAP_NOTES_MERGE = "notes.merge";
export const CAP_COOP_DELTA = "coop.delta";
export const CAP_FLP_BLOB = "flp.blob";

export interface UserInfo {
  id: string;
  name: string;
  color?: string; // "#RRGGBB" chosen by the participant in Personalizar
}

export interface PeerInfo {
  id: string;
  name: string;
  role: Role;
  color?: string;
}

// A unit key identifies the lockable edit atom (see docs/NETWORKING.md).
//  - parameter:   `param:<recEventId>`
//  - mixer track: `mixtrack:<index>`
//  - channel:     `chan:<flimUid>`
//  - note:        `note:<patternUid>:<noteUid>`   (or `group:<patternUid>:<groupId>`)
//  - clip:        `clip:<flimUid>`
//  - pattern:     `pat:<flimUid>`
export type UnitKey = string;

// An op is opaque to the server: it only orders and relays it. The FL client
// defines/interprets the payload. `key` (optional) ties the op to a lock unit.
// `samples` (optional, project.load / plug.state / chan.add) lists the sample files the op's
// data uses: [{p: base64 UTF-16 path, h: sha256 hex, s: bytes}], fetched from /blob/<h> (blobs.ts).
export interface Op {
  kind: string;
  key?: UnitKey;
  [k: string]: unknown;
}

// ---- client -> server ----
export type ClientMsg =
  // host: take the first free public slot (01..08) with a new session password. `owner` = the
  // server's owner key (FLIM_OWNER_KEY) asks for the reserved slot 00 instead.
  | { t: "host"; user: UserInfo; password: string; owner?: string; notes?: NotesMode; ver?: string; caps?: string[] }
  | { t: "join"; user: UserInfo; session?: string; password?: string; invite?: string; caps?: string[]; resume?: string; ver?: string; lastSeq?: number; epoch?: number } // session = slot id ("03") or short invite code (S11)
  | { t: "snapshot"; flp?: string; flpHash?: string; flpSize?: number; compressed?: boolean } // leader seeds/updates the project blob
  | { t: "project_swap"; flp?: string; flpHash?: string; flpSize?: number; compressed?: boolean } // leader only; replaces the project
  | { t: "op"; op: Op }
  | { t: "lock_acquire"; key: UnitKey }
  | { t: "lock_release"; key: UnitKey }
  | { t: "coop"; action: string; data?: Record<string, unknown> }
  | { t: "ping"; ts: number }
  | { t: "bye" };

export interface CoopPollView {
  id: number;
  question: string;
  options: string[];
  blind: boolean;
  by: string;
  closesInSec: number;
  closed: boolean;
  votedCount: number;
  counts: number[]; // empty while blind && !closed
  myVote: number;   // -1 if not voted
}

export interface CoopChatMessage {
  id: number;
  fromId: string;
  by: string;
  color: string;
  text: string;
  time: string; // "HH:MM"
  at: number;
}

export interface CoopHistoryItem {
  id: number;
  by: string;
  color: string;
  text: string;
  time: string; // "HH:MM"
  at: number;
}

export interface CoopClaimQueueEntry {
  id: string;
  name: string;
  color: string;
}

export interface CoopClaim {
  key: string;
  label: string;
  ownerId: string;
  ownerName: string;
  ownerColor: string;
  queue: CoopClaimQueueEntry[];
}

export type CoopZoneScope = "pl_range" | "pl_rect" | "pat";

export interface CoopZone {
  id: number;
  ownerId: string;
  ownerName: string;
  ownerColor: string;
  scope: CoopZoneScope;
  arr: number;
  pat: number;
  barStart: number;
  barEnd: number;
  trackStart?: number;
  trackEnd?: number;
  createdAt: number;
  lastActiveAt: number;
  idle: boolean;
}

export interface CoopMissingVstReport {
  userId: string;
  by: string;
  plugins: string[];
}

export interface CoopStickyNote {
  id: number;
  fromId: string;
  by: string;
  color: string;
  w: "pr" | "pl";
  p: number;
  x: number;
  y: number;
  text: string;
  time: string;
}

export interface CoopInviteView {
  code: string;
  oneTime: boolean;
  leftSec: number;
}

export interface CoopCheckpoint {
  id: number;
  version: string; // "v01", "v02", ...
  label: string;
  by: string;
  time: string;
  at: number;
  summary: string;
  flpHash?: string;
  flpSize?: number;
  compressed?: boolean;
}

export interface CoopTodoItem {
  id: number;
  text: string;
  done: boolean;
  by: string;
  doneBy?: string;
  time: string;
}

// ---- server -> client ----
export type ServerMsg =
  // blob: this session's key for the sample store (header x-flim-key, see blobs.ts)
  // ends_in: ms until the session's time limit ends it (0 = no limit, slot 00)
  | { t: "welcome"; session: string; role: Role; you: UserInfo; peers: PeerInfo[]; blob: string; ends_in: number; notes: NotesMode; resume?: string; host_ver?: string; ver_mismatch?: boolean; seq?: number; epoch?: number; replayed?: boolean }
  | { t: "snapshot"; flp: string | null; epoch: number; flpHash?: string; flpSize?: number; compressed?: boolean }
  | { t: "op"; seq: number; from: string; op: Op }
  | { t: "lock"; key: UnitKey; granted: boolean; owner: string | null }
  | { t: "lock_state"; locks: Array<{ key: UnitKey; owner: string }> }
  | { t: "lock_released"; key: UnitKey }
  | { t: "project_swap"; flp?: string; epoch: number; flpHash?: string; flpSize?: number; compressed?: boolean } // members: show resync notice, reload
  | { t: "presence"; peers: PeerInfo[] }
  | { t: "role_change"; role: Role; resume?: string; by?: string } // S10 host handover
  | { t: "coop_state"; polls: CoopPollView[]; chat: CoopChatMessage[]; history: CoopHistoryItem[]; claims: CoopClaim[]; zones: CoopZone[]; missingVsts: CoopMissingVstReport[]; notes: CoopStickyNote[]; invites: CoopInviteView[]; checkpoints: CoopCheckpoint[]; todos: CoopTodoItem[]; syncPlay: boolean; catchup: string; totalOps: number; startedAt: number }
  | { t: "coop_delta"; op: "chat.add" | "history.add" | "poll.update" | "zone.update" | "note.add" | "note.del" | "claims.update" | "vsts.update" | "invites.update" | "checkpoint.update" | "syncplay.update" | "todo.update"; data: unknown; totalOps?: number }
  | { t: "coop_fx"; kind: "ping" | "cursor_chat" | "zone_request" | "zone_denied" | "transport"; fromId: string; by: string; color: string; w?: "pr" | "pl"; p?: number; x?: number; y?: number; text?: string; zoneId?: number; playing?: boolean; bar?: number }
  | { t: "coop_export"; format: "md"; filename: string; content: string }
  | { t: "pong"; ts: number }
  | { t: "leader_left" } // session is ending
  // codes: bad_json, bad_password, bad_owner, owner_required, no_session, full, in_use, id_in_use, session_full,
  // bad_request, too_many_attempts, too_many_connections, data_limit, cooldown (+retry_in ms), idle / time_up
  // (session closed; time_up + cooldown ms), not_joined, not_leader, locked, zone_locked, zone_conflict, zone_limit, unknown
  | { t: "error"; code: string; msg: string; retry_in?: number; cooldown?: number; zoneId?: number; ownerName?: string };

export const LOCK_TTL_MS = 30_000; // safety auto-release if a client never releases
export const PING_INTERVAL_MS = 15_000;
