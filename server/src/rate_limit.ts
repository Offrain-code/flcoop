import http from "http";
import { RawData } from "ws";

// 2-tier token buckets per connection:
// Main bucket: exceeding closes with 4008. Cursor bucket: excess `cur` silently dropped.
export const RATE_PER_S = 400;
export const RATE_BURST = 4000;
export const CUR_RATE_PER_S = 60;
export const CUR_RATE_BURST = 120;
export const FAIL_MAX = 8;
export const FAIL_WINDOW_MS = 10 * 60_000;

export interface RateState {
  tokens: number;
  tokensAt: number;
  curTokens: number;
  curTokensAt: number;
}

export function createRateState(now = Date.now()): RateState {
  return {
    tokens: RATE_BURST,
    tokensAt: now,
    curTokens: CUR_RATE_BURST,
    curTokensAt: now,
  };
}

export function rateOk(conn: RateState): boolean {
  const now = Date.now();
  conn.tokens = Math.min(RATE_BURST, conn.tokens + ((now - conn.tokensAt) / 1000) * RATE_PER_S);
  conn.tokensAt = now;
  if (conn.tokens < 1) return false;
  conn.tokens -= 1;
  return true;
}

export function curRateOk(conn: RateState): boolean {
  const now = Date.now();
  conn.curTokens = Math.min(CUR_RATE_BURST, conn.curTokens + ((now - conn.curTokensAt) / 1000) * CUR_RATE_PER_S);
  conn.curTokensAt = now;
  if (conn.curTokens < 1) return false;
  conn.curTokens -= 1;
  return true;
}

export class FailTracker {
  private readonly fails = new Map<string, { n: number; since: number }>();

  count(ip: string): number {
    const f = this.fails.get(ip);
    if (!f) return 0;
    if (Date.now() - f.since > FAIL_WINDOW_MS) {
      this.fails.delete(ip);
      return 0;
    }
    return f.n;
  }

  add(ip: string): void {
    const f = this.fails.get(ip);
    if (!f || Date.now() - f.since > FAIL_WINDOW_MS) this.fails.set(ip, { n: 1, since: Date.now() });
    else f.n += 1;
  }

  sweep(now = Date.now()): void {
    for (const [ip, f] of this.fails) if (now - f.since > FAIL_WINDOW_MS) this.fails.delete(ip);
  }
}

export function isLoopbackAddr(addr: string): boolean {
  return addr === "127.0.0.1" || addr === "::1" || addr === "::ffff:127.0.0.1" || addr === "localhost";
}

function firstHeaderIp(h: string | string[] | undefined): string {
  const raw = Array.isArray(h) ? (h[0] ?? "") : (h ?? "");
  return raw.split(",")[0].trim();
}

export function clientIp(req: http.IncomingMessage, trustProxy: string): string {
  const remote = req.socket.remoteAddress ?? "?";
  if (trustProxy === "cloudflare" && isLoopbackAddr(remote)) {
    const ip = firstHeaderIp(req.headers["cf-connecting-ip"]);
    if (ip) return ip;
  }
  return remote;
}

export function rawByteLength(raw: RawData): number {
  if (Buffer.isBuffer(raw)) return raw.length;
  if (Array.isArray(raw)) return raw.reduce((n, b) => n + b.length, 0);
  return raw.byteLength;
}
