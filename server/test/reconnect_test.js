// Phase 1 regression tests: P1-03 (leaderGraceTimer without resumeToken),
// P1-04 (one-time invite not burned on failed admission), P1-09 (monotonic catchup + claims cap).
const os = require("os");
const path = require("path");
const WebSocket = require("ws");
const { spawn } = require("child_process");

const PORT = 8094;
const BASE = `ws://localhost:${PORT}`;

const srv = spawn(process.execPath, [path.join(__dirname, "..", "dist", "server.js")], {
  env: {
    ...process.env,
    PORT: String(PORT),
    FLIM_PUBLIC: "1",
    FLIM_OWNER_KEY: "",
    FLIM_PASSWORD: "",
    FLIM_MAX_CONNS_PER_IP: "100",
    FLIM_LEADER_GRACE_MS: "1200",
    FLIM_STRICT_VERSION: "1",
    FLIM_BLOB_DIR: path.join(os.tmpdir(), `flcoop-reconnect-test-${process.pid}`),
  },
  stdio: "ignore",
});
process.on("exit", () => { try { srv.kill(); } catch {} });

let failed = 0;
const ok = (c, what) => { console.log(`${c ? "PASS" : "FAIL"}  ${what}`); if (!c) failed++; };
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

function client(name, idOverride) {
  const ws = new WebSocket(BASE);
  const c = { ws, name, msgs: [], user: { id: idOverride || ("id-" + name), name } };
  ws.on("message", (m) => c.msgs.push(JSON.parse(m.toString())));
  c.open = new Promise((r) => ws.on("open", r));
  c.send = (o) => ws.send(JSON.stringify(o));
  c.waitLast = async (pred, ms = 3500) => {
    const t = Date.now();
    while (Date.now() - t < ms) {
      for (let i = c.msgs.length - 1; i >= 0; i--) if (pred(c.msgs[i])) return c.msgs[i];
      await sleep(20);
    }
    return null;
  };
  return c;
}

(async () => {
  await sleep(1000);

  // 1. Host opens session
  const host = client("Host"); await host.open;
  host.send({ t: "host", user: host.user, password: "pw1", ver: "26.12.09" });
  const hw = await host.waitLast((m) => m.t === "welcome");
  ok(Boolean(hw && hw.role === "leader" && hw.resume), "host opened session with resume token");
  const resumeToken = hw.resume;

  // 2. P1-04: One-time invite is NOT burned when join is rejected (version_mismatch)
  host.send({ t: "coop", action: "invite.create", data: { oneTime: true, ttlSec: 300 } });
  const invState = await host.waitLast((m) => m.t === "coop_state" && m.invites && m.invites.length === 1);
  const code = invState && invState.invites[0].code;
  ok(Boolean(code), "host created one-time invite");

  const badVerGuest = client("BadVer"); await badVerGuest.open;
  badVerGuest.send({ t: "join", user: badVerGuest.user, invite: code, ver: "26.01.01" });
  const badVerErr = await badVerGuest.waitLast((m) => m.t === "error" && m.code === "version_mismatch");
  ok(Boolean(badVerErr), "guest with wrong version rejected with version_mismatch");

  const goodGuest = client("GoodGuest"); await goodGuest.open;
  goodGuest.send({ t: "join", user: goodGuest.user, invite: code, ver: "26.12.09" });
  const goodWelcome = await goodGuest.waitLast((m) => m.t === "welcome");
  ok(Boolean(goodWelcome && goodWelcome.role === "member" && goodWelcome.resume), "one-time invite preserved after rejection and accepted valid guest with resume token");
  const guestResumeToken = goodWelcome.resume;

  const secondGuest = client("SecondGuest"); await secondGuest.open;
  secondGuest.send({ t: "join", user: secondGuest.user, invite: code, ver: "26.12.09" });
  const burnedErr = await secondGuest.waitLast((m) => m.t === "error" && m.code === "bad_invite");
  ok(Boolean(burnedErr), "one-time invite is consumed after successful join");

  // 3. P1-03: Leader disconnects ungracefully -> rejoin without resumeToken rejected; with resumeToken succeeds
  host.ws.terminate();
  await sleep(150);

  const hostBadResume = client("Host", host.user.id); await hostBadResume.open;
  hostBadResume.send({ t: "join", user: hostBadResume.user, session: "01", password: "pw1", ver: "26.12.09" });
  const badResErr = await hostBadResume.waitLast((m) => m.t === "error" && m.code === "bad_resume");
  ok(Boolean(badResErr), "leader rejoin during grace without resumeToken refused with bad_resume");

  const hostGoodResume = client("Host", host.user.id); await hostGoodResume.open;
  hostGoodResume.send({ t: "join", user: hostGoodResume.user, session: "01", password: "pw1", resume: resumeToken, ver: "26.12.09" });
  const resumedW = await hostGoodResume.waitLast((m) => m.t === "welcome");
  ok(Boolean(resumedW && resumedW.role === "leader"), "leader rejoin during grace with valid resumeToken restores leader");

  // Wait past FLIM_LEADER_GRACE_MS (1200ms) to confirm grace timer was cancelled
  await sleep(1400);
  const leaderLeft = goodGuest.msgs.find((m) => m.t === "leader_left");
  ok(!leaderLeft && goodGuest.ws.readyState === WebSocket.OPEN, "session stays alive past grace period after leader resumes");

  // 4. P1-09: Monotonic Catch-Up past chat cap (100) + claims cap (64)
  goodGuest.ws.close();
  await sleep(100);
  for (let i = 0; i < 105; i++) {
    hostGoodResume.send({ t: "coop", action: "chat.send", data: { text: `msg ${i}` } });
  }
  await sleep(300);

  const guestBack = client("GoodGuest", goodGuest.user.id); await guestBack.open;
  guestBack.send({ t: "join", user: guestBack.user, session: "01", password: "", resume: guestResumeToken, ver: "26.12.09" });
  const guestBackW = await guestBack.waitLast((m) => m.t === "welcome");
  ok(Boolean(guestBackW && guestBackW.role === "member"), "one-time invite guest reconnected via member resume token without password");
  const catchupState = await guestBack.waitLast((m) => m.t === "coop_state" && typeof m.catchup === "string" && m.catchup.length > 0);
  ok(Boolean(catchupState && catchupState.catchup.includes("+105 msgs no chat")), "buildCatchup stays accurate past 100-message chat cap");

  for (let i = 0; i < 70; i++) {
    hostGoodResume.send({ t: "coop", action: "claim.toggle", data: { key: `k${i}`, label: `Track ${i}` } });
  }
  const claimsState = await hostGoodResume.waitLast((m) => m.t === "coop_state" && m.claims && m.claims.some((c) => c.key === "k69"));
  ok(Boolean(claimsState && claimsState.claims.length === 64), "claims map is capped at 64 entries");

  // 5. Phase 0: host.transfer issues member resume token to ex-host so they can auto-reconnect without password
  hostGoodResume.send({ t: "coop", action: "host.transfer", data: { targetId: goodGuest.user.id } });
  const exHostRole = await hostGoodResume.waitLast((m) => m.t === "role_change" && m.role === "member");
  const newHostRole = await guestBack.waitLast((m) => m.t === "role_change" && m.role === "leader");
  ok(Boolean(exHostRole && exHostRole.resume && newHostRole && newHostRole.resume), "host.transfer sends resume tokens to both new host and ex-host");

  hostGoodResume.ws.close();
  await sleep(100);
  const exHostBack = client("Host", host.user.id); await exHostBack.open;
  exHostBack.send({ t: "join", user: exHostBack.user, session: "01", password: "", resume: exHostRole.resume, ver: "26.12.09" });
  const exHostBackW = await exHostBack.waitLast((m) => m.t === "welcome");
  ok(Boolean(exHostBackW && exHostBackW.role === "member"), "ex-host reconnected via member resume token after host.transfer");

  srv.kill();
  process.exit(failed ? 1 : 0);
})();
