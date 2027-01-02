import { CoopZone, Op } from "./protocol";
import { envNum } from "./util";

export const MAX_ZONES_PER_USER = 4;
export const ZONE_IDLE_MS = envNum("FLIM_ZONE_IDLE_MS", 5 * 60_000, 100);

const CLIP_RECORD_BYTES = 0x50;
const CLIP_GRP_OFFSET = 12;

export type ZoneGeometry = Pick<CoopZone, "scope" | "arr" | "pat" | "barStart" | "barEnd" | "trackStart" | "trackEnd">;

export function zonesOverlap(a: ZoneGeometry, b: ZoneGeometry): boolean {
  if (a.scope === "pat" || b.scope === "pat") {
    return a.scope === "pat" && b.scope === "pat" && a.pat === b.pat;
  }
  if (a.arr !== b.arr) return false;
  if (!(a.barStart < b.barEnd && b.barStart < a.barEnd)) return false;
  if (a.scope === "pl_rect" && b.scope === "pl_rect") {
    const aT0 = a.trackStart ?? 1, aT1 = a.trackEnd ?? 500;
    const bT0 = b.trackStart ?? 1, bT1 = b.trackEnd ?? 500;
    return aT0 <= bT1 && bT0 <= aT1;
  }
  return true;
}

export function zoneLabel(z: Pick<CoopZone, "scope" | "barStart" | "barEnd" | "trackStart" | "trackEnd" | "pat">): string {
  if (z.scope === "pat") return `Pattern ${z.pat}`;
  const b0 = Math.floor(z.barStart / 384) + 1;
  const b1 = Math.max(b0, Math.ceil(z.barEnd / 384));
  if (z.scope === "pl_rect" && z.trackStart && z.trackEnd) {
    return z.trackStart === z.trackEnd
      ? `Track ${z.trackStart} · c.${b0}-${b1}`
      : `Tracks ${z.trackStart}-${z.trackEnd} · c.${b0}-${b1}`;
  }
  return `Playlist c.${b0}-${b1}`;
}

export function extractClipSpans(dataB64: unknown, fallbackTrack?: number): Array<{ track: number; s: number; e: number }> {
  const spans: Array<{ track: number; s: number; e: number }> = [];
  if (typeof dataB64 === "string" && dataB64.length > 0) {
    const buf = Buffer.from(dataB64, "base64");
    const count = Math.floor(buf.length / CLIP_RECORD_BYTES);
    for (let i = 0; i < count; i++) {
      const o = i * CLIP_RECORD_BYTES;
      const pos = buf.readInt32LE(o);
      const len = Math.max(1, buf.readInt32LE(o + 8));
      const grp = buf.readUInt16LE(o + CLIP_GRP_OFFSET);
      const track = fallbackTrack && fallbackTrack > 0 ? fallbackTrack : Math.max(1, 500 - grp);
      spans.push({ track, s: pos, e: pos + len });
    }
  }
  return spans;
}

export function checkZonesForOp(
  zones: Map<number, CoopZone>,
  userId: string,
  op: Op,
  now: number,
): { blocker: CoopZone | null; idleCleared: boolean } {
  if (zones.size === 0) return { blocker: null, idleCleared: false };
  const kind = op.kind;
  let idleCleared = false;

  if (kind === "notes.set" || kind === "notes.part" || kind === "notes.merge" || kind === "notes.mergefull" || kind === "pat.op") {
    let pat = typeof op.pat === "number" ? op.pat : (typeof op.idx === "number" ? op.idx : -1);
    if (pat < 1 && typeof op.key === "string" && op.key.startsWith("pat:")) {
      pat = parseInt(op.key.slice(4), 10);
    }
    if (pat >= 1) {
      for (const z of zones.values()) {
        if (z.scope !== "pat" || z.pat !== pat) continue;
        if (z.ownerId === userId) {
          z.lastActiveAt = now;
          if (z.idle) { z.idle = false; idleCleared = true; }
        } else {
          return { blocker: z, idleCleared };
        }
      }
    }
  } else if (kind === "clips.part" || kind === "clips.set") {
    const arr = typeof op.arr === "number" ? op.arr : 0;
    const grp = typeof op.grp === "number" ? op.grp : -1;
    const track = grp >= 0 ? Math.max(1, 500 - grp) : 0;
    const hasExplicitSpan = typeof op.t0 === "number" && typeof op.t1 === "number" && op.t1 > op.t0;
    const spans: Array<{ track: number; s: number; e: number }> = [];
    if (hasExplicitSpan && track > 0) {
      spans.push({ track, s: op.t0 as number, e: op.t1 as number });
    } else {
      spans.push(...extractClipSpans(op.data, track > 0 ? track : undefined));
      if (spans.length === 0 && ((kind === "clips.part" && track > 0) || kind === "clips.set")) {
        spans.push({ track: track > 0 ? track : 1, s: 0, e: Number.MAX_SAFE_INTEGER });
      }
    }
    for (const z of zones.values()) {
      if (z.scope === "pat" || z.arr !== arr) continue;
      let hit = false;
      for (const sp of spans) {
        const trackHit = (kind === "clips.set" && spans.length === 1 && sp.e === Number.MAX_SAFE_INTEGER) ||
          z.scope === "pl_range" ||
          (sp.track >= (z.trackStart ?? 1) && sp.track <= (z.trackEnd ?? 500));
        if (trackHit && sp.s < z.barEnd && z.barStart < sp.e) {
          hit = true;
          break;
        }
      }
      if (!hit) continue;
      if (z.ownerId === userId) {
        z.lastActiveAt = now;
        if (z.idle) { z.idle = false; idleCleared = true; }
      } else {
        return { blocker: z, idleCleared };
      }
    }
  }

  return { blocker: null, idleCleared };
}
