import fs from "fs";
import path from "path";
import zlib from "zlib";
import { CoopChatMessage, CoopCheckpoint, CoopHistoryItem, CoopStickyNote, CoopTodoItem } from "./protocol";

export interface PersistedMeta {
  savedAt: number;
  code: string;
  chat: CoopChatMessage[];
  history: CoopHistoryItem[];
  notes: CoopStickyNote[];
  checkpoints: CoopCheckpoint[];
  todos: CoopTodoItem[];
  syncPlay: boolean;
  totalOps: number;
}

export interface LoadedSessionState {
  meta: Partial<PersistedMeta> | null;
  flpB64: string | null;
  flpGz: Buffer | null;
}

export function persistPaths(persistDir: string, code: string): { meta: string; flp: string } {
  const safe = code.replace(/[^a-zA-Z0-9_-]/g, "_");
  return {
    meta: path.join(persistDir, `slot-${safe}.json`),
    flp: path.join(persistDir, `slot-${safe}.flp.gz`),
  };
}

export function loadPersistedSession(persistDir: string, code: string): LoadedSessionState {
  const result: LoadedSessionState = { meta: null, flpB64: null, flpGz: null };
  if (!persistDir) return result;
  try {
    const { meta, flp } = persistPaths(persistDir, code);
    if (fs.existsSync(meta)) {
      result.meta = JSON.parse(fs.readFileSync(meta, "utf8")) as Partial<PersistedMeta>;
    }
    if (fs.existsSync(flp)) {
      const gz = fs.readFileSync(flp);
      const inflated = zlib.gunzipSync(gz);
      if (inflated.length > 0) {
        result.flpB64 = inflated.toString("base64");
        result.flpGz = gz;
      }
    }
  } catch { /* ignore corrupted persisted state */ }
  return result;
}

export async function writePersistedAsync(
  persistDir: string,
  code: string,
  metaJson: string,
  flpB64ToSave: string | null,
): Promise<void> {
  if (!persistDir) return;
  const { meta, flp } = persistPaths(persistDir, code);
  await fs.promises.mkdir(persistDir, { recursive: true });
  if (flpB64ToSave) {
    const raw = Buffer.from(flpB64ToSave, "base64");
    if (raw.length > 0) {
      const gz = await new Promise<Buffer>((res, rej) => zlib.gzip(raw, (err, out) => (err ? rej(err) : res(out))));
      const tmpFlp = `${flp}.${process.pid}.${Math.random().toString(36).slice(2)}.tmp`;
      await fs.promises.writeFile(tmpFlp, gz);
      await fs.promises.rename(tmpFlp, flp);
    }
  }
  const tmp = `${meta}.${process.pid}.${Math.random().toString(36).slice(2)}.tmp`;
  await fs.promises.writeFile(tmp, metaJson, "utf8");
  await fs.promises.rename(tmp, meta);
}

export function writePersistedSync(
  persistDir: string,
  code: string,
  metaJson: string,
  flpB64: string | null,
  flpDirty: boolean,
): boolean {
  if (!persistDir) return false;
  let wroteFlp = false;
  try {
    fs.mkdirSync(persistDir, { recursive: true });
    const { meta, flp } = persistPaths(persistDir, code);
    if (flpB64 && (flpDirty || !fs.existsSync(flp))) {
      const raw = Buffer.from(flpB64, "base64");
      if (raw.length > 0) {
        fs.writeFileSync(flp, zlib.gzipSync(raw));
        wroteFlp = true;
      }
    }
    const tmp = `${meta}.${process.pid}.tmp`;
    fs.writeFileSync(tmp, metaJson, "utf8");
    fs.renameSync(tmp, meta);
  } catch { /* best-effort persistence */ }
  return wroteFlp;
}
