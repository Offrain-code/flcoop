// Phase 3 Step 2 tests: Polls (S2 blind + S15 timed auto-close), Comments/Nominations/Sticky Notes (S6/S16),
// Decisions (S5), Release Checklist + Locks (U11), Split-Sheet (S7 + CSV), Summary (S8 MD) & Catch-Up (S9).
const WebSocket = require("ws");
const os = require("os");
const path = require("path");
const { spawn } = require("child_process");

const PORT = "8092";
const BASE = `ws://localhost:${PORT}`;
const srv = spawn(process.execPath, [path.join(__dirname, "..", "dist", "server.js")], {
  env: {
    ...process.env,
    PORT,
    FLIM_PUBLIC: "1",
    FLIM_OWNER_KEY: "",
    FLIM_PASSWORD: "",
    FLIM_MAX_CONNS_PER_IP: "100",
    FLIM_BLOB_DIR: path.join(os.tmpdir(), "flim-coop-test"),
  },
  stdio: "ignore",
});
process.on("exit", () => srv.kill());

let failed = 0;
const ok = (c, what) => { console.log(`${c ? "PASS" : "FAIL"}  ${what}`); if (!c) failed++; };
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

function client(name) {
  const ws = new WebSocket(BASE);
  const c = { ws, name, msgs: [], user: { id: "id-" + name, name } };
  ws.on("message", (m) => c.msgs.push(JSON.parse(m.toString())));
  c.open = new Promise((r) => ws.on("open", r));
  c.send = (o) => ws.send(JSON.stringify(o));
  c.waitLast = async (pred, ms = 3500) => {
    const t = Date.now();
    while (Date.now() - t < ms) {
      for (let i = c.msgs.length - 1; i >= 0; i--) if (pred(c.msgs[i])) return c.msgs[i];
      await sleep(25);
    }
    return null;
  };
  return c;
}

(async () => {
  await sleep(1200);

  // 1. Host + Member join and get initial coop_state
  const h = client("Leo"); await h.open;
  h.send({ t: "host", user: h.user, password: "p1", ver: "26.12.08" });
  const hw = await h.waitLast((m) => m.t === "welcome");
  ok(hw && hw.session === "01", "host opened slot 01");
  const initSt = await h.waitLast((m) => m.t === "coop_state");
  ok(initSt && Array.isArray(initSt.polls) && Array.isArray(initSt.splits), "initial coop_state received");

  const m = client("Alex"); await m.open;
  m.send({ t: "join", user: m.user, session: "01", password: "p1", ver: "26.12.08" });
  await m.waitLast((m0) => m0.t === "welcome");
  await m.waitLast((m0) => m0.t === "coop_state");

  // Second isolated session to verify zero cross-session leakage
  const h2 = client("Other"); await h2.open;
  h2.send({ t: "host", user: h2.user, password: "p2", ver: "26.12.08" });
  await h2.waitLast((x) => x.t === "welcome");
  h2.msgs.length = 0;

  // 2. S2 Blind Poll + S15 Auto-close into S5 Decisions
  h.msgs.length = 0; m.msgs.length = 0;
  h.send({ t: "coop", action: "poll.create", data: { question: "Subir 808 +2dB?", options: ["Sim", "Nao"], blind: true, durationSec: 2 } });
  const st1 = await m.waitLast((x) => x.t === "coop_state" && x.polls.length === 1);
  ok(st1 && st1.polls[0].blind === true && st1.polls[0].counts.length === 0, "S2: blind poll created with hidden counts");
  const pollId = st1.polls[0].id;

  h.msgs.length = 0; m.msgs.length = 0;
  m.send({ t: "coop", action: "poll.vote", data: { pollId, optionIdx: 0 } });
  const stVoted = await h.waitLast((x) => x.t === "coop_state" && x.polls[0].votedCount === 1);
  ok(stVoted && stVoted.polls[0].counts.length === 0 && stVoted.polls[0].myVote === -1, "S2: host cannot see blind vote tally before close");

  // Wait for S15 2-second timer to auto-close the poll and log into S5 Decisions
  h.msgs.length = 0;
  const stClosed = await h.waitLast((x) => x.t === "coop_state" && x.polls[0].closed === true, 4000);
  ok(stClosed && stClosed.polls[0].counts[0] === 1 && stClosed.decisions.some((d) => d.text.includes("Subir 808 +2dB?")),
     "S15->S5: quick poll auto-closed, revealed counts, and logged winner to Decisions");

  // 3. S6 Comments, S16 Nomination & Sticky Note + Resolve
  h.msgs.length = 0;
  m.send({ t: "coop", action: "comment.add", data: { text: "Subir riser aqui", kind: "sticky", target: "Pat 2 B:8", pat: 2, tick: 768, y: 4 } });
  m.send({ t: "coop", action: "comment.add", data: { text: "Revisar mix do drop", kind: "nomination", target: "Drop" } });
  const stCom = await h.waitLast((x) => x.t === "coop_state" && x.comments.length === 2);
  ok(stCom && stCom.comments[0].kind === "sticky" && stCom.comments[0].target === "Pat 2 B:8", "Sticky Note saved with musical coordinates");
  const stickyId = stCom.comments[0].id;
  h.msgs.length = 0;
  h.send({ t: "coop", action: "comment.resolve", data: { id: stickyId, resolved: true } });
  const stRes = await h.waitLast((x) => x.t === "coop_state" && x.comments[0].resolved === true);
  ok(Boolean(stRes), "Comment/Sticky resolve synced");

  // 4. S5 Manual Decision + U11 Checklist & Leader Lock enforcement
  h.msgs.length = 0;
  h.send({ t: "coop", action: "decision.add", data: { text: "BPM fixado em 140" } });
  h.send({ t: "coop", action: "check.add", data: { label: "Drums mix" } });
  const stChk = await h.waitLast((x) => x.t === "coop_state" && x.checklist.length === 1);
  const chkId = stChk.checklist[0].id;
  h.msgs.length = 0;
  h.send({ t: "coop", action: "check.toggle", data: { id: chkId, done: true, locked: true } });
  const stLocked = await h.waitLast((x) => x.t === "coop_state" && x.checklist[0].locked === true && x.checklist[0].done === true);
  ok(Boolean(stLocked), "U11: leader checked and locked track item");

  // Non-leader attempting to unlock/uncheck a locked item must be ignored
  m.send({ t: "coop", action: "check.toggle", data: { id: chkId, done: false, locked: false } });
  await sleep(250);
  h.msgs.length = 0;
  h.send({ t: "coop", action: "sync" });
  const stStillLocked = await h.waitLast((x) => x.t === "coop_state");
  ok(stStillLocked && stStillLocked.checklist[0].done === true && stStillLocked.checklist[0].locked === true,
     "U11: member cannot modify leader-locked checklist item");

  // 5. S7 Split-Sheet op counting + CSV export + S8 MD export
  h.send({ t: "op", op: { kind: "notes.merge", pat: 1 } });
  h.send({ t: "op", op: { kind: "notes.merge", pat: 1 } });
  h.send({ t: "op", op: { kind: "param.set", id: 1, v: 50 } });
  m.send({ t: "op", op: { kind: "clip.move", id: 2 } });
  await sleep(150);

  h.msgs.length = 0;
  h.send({ t: "coop", action: "export", data: { format: "csv" } });
  const csvExp = await h.waitLast((x) => x.t === "coop_export" && x.format === "csv");
  ok(csvExp && csvExp.content.includes("author,ops,notes,params,clips,other,share_pct") && csvExp.content.includes('"Leo",3,2,1,0,0,75') && csvExp.content.includes('"Alex",1,0,0,1,0,25'),
     "S7: split-sheet counts ops accurately and exports valid CSV");

  h.msgs.length = 0;
  h.send({ t: "coop", action: "export", data: { format: "md" } });
  const mdExp = await h.waitLast((x) => x.t === "coop_export" && x.format === "md");
  ok(mdExp && mdExp.content.includes("# flim Session Summary") && mdExp.content.includes("BPM fixado em 140") && mdExp.content.includes("[STICKY] @ Pat 2 B:8"),
     "S8: Markdown summary includes splits, decisions, checklist, and sticky notes");

  // 6. S9 Catch-Up Digest on reconnect
  m.ws.close();
  await sleep(150);
  h.send({ t: "op", op: { kind: "param.set", id: 2, v: 99 } });
  h.send({ t: "coop", action: "decision.add", data: { text: "Adicionamos vocal chop" } });
  await sleep(150);
  const m2 = client("Alex"); await m2.open;
  m2.send({ t: "join", user: m2.user, session: "01", password: "p1", ver: "26.12.08" });
  const m2State = await m2.waitLast((x) => x.t === "coop_state");
  ok(m2State && typeof m2State.catchup === "string" && m2State.catchup.includes("+1 ops") && m2State.catchup.includes("+1 decisoes"),
     "S9: rejoining member receives catch-up digest");

  // 7. Cross-session isolation
  ok(h2.msgs.length === 0, "Session 02 received zero coop_state leaks from Session 01");

  h.ws.close(); m2.ws.close(); h2.ws.close();
  srv.kill();
  console.log(failed ? `${failed} FAILED` : "all coop tests passed");
  process.exit(failed ? 1 : 0);
})();
