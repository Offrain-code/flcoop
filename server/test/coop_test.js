// Phase 3 tests: Status/Profile sync (name + color to all peers), Global Chat (WhatsApp style),
// Polls (S2 blind + S15 timed auto-close), Automatic Activity History, MD Export & Catch-Up (S9).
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

function client(name, color) {
  const ws = new WebSocket(BASE);
  const c = { ws, name, msgs: [], user: { id: "id-" + name, name, ...(color ? { color } : {}) } };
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

  // 1. Host + Member join with custom colors
  const h = client("Leo", "#FF5500"); await h.open;
  h.send({ t: "host", user: h.user, password: "p1", ver: "26.12.08" });
  const hw = await h.waitLast((m) => m.t === "welcome");
  ok(hw && hw.session === "01" && hw.peers[0].color === "#FF5500", "host opened slot 01 with chosen color");

  const m = client("Alex", "#3DC8FF"); await m.open;
  m.send({ t: "join", user: m.user, session: "01", password: "p1", ver: "26.12.08" });
  const mw = await m.waitLast((x) => x.t === "welcome");
  ok(mw && mw.peers.some((p) => p.name === "Leo" && p.color === "#FF5500"), "member sees host's chosen color on join");

  // Second isolated session
  const h2 = client("Other", "#00FF00"); await h2.open;
  h2.send({ t: "host", user: h2.user, password: "p2", ver: "26.12.08" });
  await h2.waitLast((x) => x.t === "welcome");
  h2.msgs.length = 0;

  // 2. Live profile.update (name + color synced to all peers!)
  h.msgs.length = 0; m.msgs.length = 0;
  m.send({ t: "coop", action: "profile.update", data: { name: "AlexBeat", color: "#00FF88" } });
  const pres = await h.waitLast((x) => x.t === "presence");
  ok(pres && pres.peers.some((p) => p.id === "id-Alex" && p.name === "AlexBeat" && p.color === "#00FF88"),
     "profile.update broadcasts new name + color to other peers");

  // 3. Global Chat (WhatsApp style) with author's chosen color
  h.msgs.length = 0;
  m.send({ t: "coop", action: "chat.send", data: { text: "salve, sobe o 808 no drop" } });
  const stChat = await h.waitLast((x) => x.t === "coop_state" && x.chat.length === 1);
  ok(stChat && stChat.chat[0].by === "AlexBeat" && stChat.chat[0].color === "#00FF88" && stChat.chat[0].text.includes("808"),
     "global chat delivers message with author's chosen color and timestamp");

  // 4. S2 Blind Poll + S15 Auto-close logged into automatic History
  h.msgs.length = 0; m.msgs.length = 0;
  h.send({ t: "coop", action: "poll.create", data: { question: "Subir 808 +2dB?", options: ["Sim", "Nao"], blind: true, durationSec: 2 } });
  const st1 = await m.waitLast((x) => x.t === "coop_state" && x.polls.length === 1);
  ok(st1 && st1.polls[0].blind === true && st1.polls[0].counts.length === 0, "S2: blind poll hides counts");
  const pollId = st1.polls[0].id;

  h.msgs.length = 0;
  m.send({ t: "coop", action: "poll.vote", data: { pollId, optionIdx: 0 } });
  const stVoted = await h.waitLast((x) => x.t === "coop_state" && x.polls[0].votedCount === 1);
  ok(stVoted && stVoted.polls[0].counts.length === 0, "S2: host cannot see blind tally before close");

  h.msgs.length = 0;
  const stClosed = await h.waitLast((x) => x.t === "coop_state" && x.polls[0].closed === true, 4000);
  ok(stClosed && stClosed.polls[0].counts[0] === 1 && stClosed.history.some((e) => e.text.includes("Subir 808 +2dB?")),
     "S15: quick poll auto-closed and logged winner to History");

  // 5. Automatic Activity History coalescing (ops grouped cleanly, no spam)
  h.send({ t: "op", op: { kind: "notes.merge", pat: 1 } });
  h.send({ t: "op", op: { kind: "notes.merge", pat: 1 } });
  h.send({ t: "op", op: { kind: "notes.merge", pat: 1 } });
  h.send({ t: "op", op: { kind: "param.set", id: 1, v: 50 } });
  await sleep(100);
  h.msgs.length = 0;
  h.send({ t: "coop", action: "sync" });
  const stHist = await h.waitLast((x) => x.t === "coop_state");
  ok(stHist && stHist.history.some((e) => e.by === "Leo" && e.text.includes("notas") && e.text.includes("x3")),
     "History automatically groups consecutive note edits");

  // 6. Markdown History export
  h.msgs.length = 0;
  h.send({ t: "coop", action: "export", data: { format: "md" } });
  const mdExp = await h.waitLast((x) => x.t === "coop_export" && x.format === "md");
  ok(mdExp && mdExp.content.includes("# flim Session History") && mdExp.content.includes("salve, sobe o 808 no drop"),
     "Markdown export includes History and Chat");

  // 7. Phase 3 Step 3: Visual Ping + Ephemeral Cursor Chat (coop_fx)
  m.msgs.length = 0;
  h.send({ t: "coop", action: "fx.ping", data: { w: "pr", p: 2, x: 384, y: 6000 } });
  const fxPing = await m.waitLast((x) => x.t === "coop_fx" && x.kind === "ping");
  ok(fxPing && fxPing.by === "Leo" && fxPing.color === "#FF5500" && fxPing.w === "pr" && fxPing.p === 2 && fxPing.x === 384,
     "Ping visual broadcasts musical coordinates + author color");

  h.msgs.length = 0;
  m.send({ t: "coop", action: "fx.cursor_chat", data: { text: "olha essa nota" } });
  const fxChat = await h.waitLast((x) => x.t === "coop_fx" && x.kind === "cursor_chat");
  ok(fxChat && fxChat.by === "AlexBeat" && fxChat.color === "#00FF88" && fxChat.text === "olha essa nota",
     "Cursor chat broadcasts ephemeral message + author color");

  // 8. U5 Reaction Stamps on grid (30s TTL)
  h.msgs.length = 0;
  m.send({ t: "coop", action: "stamp.add", data: { w: "pl", p: 0, x: 768, y: 250, code: "fire" } });
  const stStamp = await h.waitLast((x) => x.t === "coop_state" && x.stamps && x.stamps.length === 1);
  ok(stStamp && stStamp.stamps[0].code === "FIRE" && stStamp.stamps[0].by === "AlexBeat" && stStamp.stamps[0].leftSec > 0,
     "U5: reaction stamp synced with normalized code and TTL");

  // 9. U7 Claim + Contention Queue + Auto-promotion on release
  h.msgs.length = 0; m.msgs.length = 0;
  h.send({ t: "coop", action: "claim.toggle", data: { key: "pat:3", label: "Pattern 3" } });
  const stCl1 = await m.waitLast((x) => x.t === "coop_state" && x.claims && x.claims.length === 1);
  ok(stCl1 && stCl1.claims[0].ownerName === "Leo" && stCl1.claims[0].queue.length === 0,
     "U7: host claims Pattern 3");

  h.msgs.length = 0;
  m.send({ t: "coop", action: "claim.toggle", data: { key: "pat:3", label: "Pattern 3" } });
  const stCl2 = await h.waitLast((x) => x.t === "coop_state" && x.claims[0] && x.claims[0].queue.length === 1);
  ok(stCl2 && stCl2.claims[0].queue[0].name === "AlexBeat",
     "U7: member enters contention queue for claimed Pattern 3");

  m.msgs.length = 0;
  h.send({ t: "coop", action: "claim.toggle", data: { key: "pat:3", label: "Pattern 3" } });
  const stCl3 = await m.waitLast((x) => x.t === "coop_state" && x.claims[0] && x.claims[0].ownerName === "AlexBeat");
  ok(stCl3 && stCl3.claims[0].ownerName === "AlexBeat" && stCl3.claims[0].queue.length === 0,
     "U7: releasing claim auto-promotes next peer in queue");

  // 10. E6 Missing VSTs report
  h.msgs.length = 0;
  m.send({ t: "coop", action: "vst.missing", data: { plugins: ["Serum_x64", "FabFilter Pro-Q 3", "Serum_x64"] } });
  const stVst = await h.waitLast((x) => x.t === "coop_state" && x.missingVsts && x.missingVsts.length === 1);
  ok(stVst && stVst.missingVsts[0].by === "AlexBeat" && stVst.missingVsts[0].plugins.length === 2,
     "E6: missing VST report deduplicated and visible to host");

  // 11. S9 Catch-Up on reconnect + auto-release claims/VSTs on disconnect
  m.ws.close();
  await sleep(150);
  h.send({ t: "op", op: { kind: "param.set", id: 2, v: 99 } });
  h.send({ t: "coop", action: "chat.send", data: { text: "mudei o synth" } });
  await sleep(150);
  const m2 = client("Alex", "#00FF88"); await m2.open;
  m2.send({ t: "join", user: m2.user, session: "01", password: "p1", ver: "26.12.08" });
  const m2State = await m2.waitLast((x) => x.t === "coop_state");
  ok(m2State && m2State.catchup.includes("+1 edicoes") && m2State.catchup.includes("+1 msgs no chat"),
     "S9: rejoining member receives catch-up digest");
  ok(m2State && m2State.claims.length === 0 && m2State.missingVsts.length === 0,
     "Disconnect auto-releases claims and clears stale missing VST reports");

  // 12. Isolation
  ok(h2.msgs.length === 0, "Session 02 received zero leaks from Session 01");

  h.ws.close(); m2.ws.close(); h2.ws.close();
  srv.kill();
  console.log(failed ? `${failed} FAILED` : "all coop tests passed");
  process.exit(failed ? 1 : 0);
})();
