// Local relay latency benchmark: host + 3 members, measures op delivery p50/p95/p99.
const { spawn } = require("child_process");
const path = require("path");
const { WebSocket } = require("ws");

const PORT = 18089;
const URL = `ws://127.0.0.1:${PORT}`;
const MEMBERS = 3;
const OPS = 200;

function waitOpen(ws) {
  return new Promise((res, rej) => {
    ws.once("open", res);
    ws.once("error", rej);
  });
}

function nextMsg(ws, pred) {
  return new Promise((res) => {
    const onMsg = (raw) => {
      const m = JSON.parse(raw.toString());
      if (pred(m)) { ws.off("message", onMsg); res(m); }
    };
    ws.on("message", onMsg);
  });
}

function pct(sorted, p) {
  const idx = Math.min(sorted.length - 1, Math.floor((p / 100) * sorted.length));
  return sorted[idx].toFixed(3);
}

async function main() {
  const srv = spawn(process.execPath, [path.join(__dirname, "..", "dist", "server.js")], {
    env: { ...process.env, PORT: String(PORT) },
    stdio: "ignore",
  });
  await new Promise((r) => setTimeout(r, 400));

  const sockets = [];
  try {
    const host = new WebSocket(URL);
    sockets.push(host);
    await waitOpen(host);
    const wHost = nextMsg(host, (m) => m.t === "welcome");
    host.send(JSON.stringify({ t: "host", user: { id: "u0", name: "Host" }, password: "pw" }));
    const { session } = await wHost;

    const members = [];
    for (let i = 1; i <= MEMBERS; i++) {
      const m = new WebSocket(URL);
      sockets.push(m);
      await waitOpen(m);
      const w = nextMsg(m, (msg) => msg.t === "welcome");
      m.send(JSON.stringify({ t: "join", user: { id: `u${i}`, name: `M${i}` }, session, password: "pw" }));
      await w;
      members.push(m);
    }

    const latencies = [];
    for (let i = 0; i < OPS; i++) {
      const t0 = process.hrtime.bigint();
      const waits = members.map((m) => nextMsg(m, (msg) => msg.t === "op" && msg.op.i === i));
      host.send(JSON.stringify({ t: "op", op: { kind: "param.set", key: "param:1", v: i, i } }));
      await Promise.all(waits);
      const ms = Number(process.hrtime.bigint() - t0) / 1e6;
      latencies.push(ms);
    }

    latencies.sort((a, b) => a - b);
    console.log(`Relay benchmark (${OPS} ops -> ${MEMBERS} peers): p50=${pct(latencies, 50)}ms p95=${pct(latencies, 95)}ms p99=${pct(latencies, 99)}ms max=${latencies[latencies.length - 1].toFixed(3)}ms`);
  } finally {
    for (const s of sockets) try { s.close(); } catch {}
    srv.kill();
  }
}

main().catch((err) => { console.error(err); process.exit(1); });
