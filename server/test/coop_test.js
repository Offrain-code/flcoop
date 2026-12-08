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

  // 8. U7 Claim + Contention Queue + Auto-promotion on release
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

  // 12. Phase 3 Step 4: Sticky Notes (note.add / note.del / MD export)
  h.msgs.length = 0; m2.msgs.length = 0;
  m2.send({ t: "coop", action: "note.add", data: { w: "pl", p: 0, x: 1536, y: 240, text: "subir riser antes do drop" } });
  const stNote = await h.waitLast((x) => x.t === "coop_state" && x.notes && x.notes.length === 1);
  ok(stNote && stNote.notes[0].text === "subir riser antes do drop" && stNote.notes[0].w === "pl" && stNote.notes[0].by === "Alex",
     "Sticky Note synced to all peers with musical coordinates");
  const noteId = stNote ? stNote.notes[0].id : 0;

  h.msgs.length = 0;
  h.send({ t: "coop", action: "export", data: { format: "md" } });
  const mdWithNote = await h.waitLast((x) => x.t === "coop_export" && x.format === "md");
  ok(mdWithNote && mdWithNote.content.includes("## Notas na Grade") && mdWithNote.content.includes("subir riser antes do drop"),
     "Markdown export includes Sticky Notes section");

  m2.msgs.length = 0;
  h.send({ t: "coop", action: "note.del", data: { id: noteId } });
  const stNoteDel = await m2.waitLast((x) => x.t === "coop_state" && x.notes && x.notes.length === 0);
  ok(stNoteDel && stNoteDel.notes.length === 0, "Host can remove a Sticky Note");

  // 13. U6 Follow / Bring all to me (fx.follow)
  m2.msgs.length = 0;
  h.send({ t: "coop", action: "fx.follow", data: { w: "pl", p: 0, x: 3072, y: 310, bar: 9 } });
  const fxFollow = await m2.waitLast((x) => x.t === "coop_fx" && x.kind === "follow");
  ok(fxFollow && fxFollow.by === "Leo" && fxFollow.w === "pl" && fxFollow.bar === 9 && fxFollow.x === 3072,
     "U6: fx.follow broadcasts location + bar to peers");

  // 14. S11 One-time short invite code (leader only, no password needed, consumed on use)
  h.msgs.length = 0; m2.msgs.length = 0;
  h.send({ t: "coop", action: "invite.create", data: { oneTime: true, ttlSec: 120 } });
  const stInv = await h.waitLast((x) => x.t === "coop_state" && x.invites && x.invites.length === 1);
  const invCode = stInv && stInv.invites[0] ? stInv.invites[0].code : "";
  ok(invCode.length === 6 && stInv.invites[0].oneTime === true, "S11: host generated 6-char one-time invite code");

  m2.msgs.length = 0;
  m2.send({ t: "coop", action: "sync" });
  const m2Sync = await m2.waitLast((x) => x.t === "coop_state");
  ok(m2Sync && Array.isArray(m2Sync.invites) && m2Sync.invites.length === 0,
     "S11: non-host members cannot see active invite codes");

  const g1 = client("Guest1", "#AA66FF"); await g1.open;
  g1.send({ t: "join", user: g1.user, invite: invCode, ver: "26.12.08" });
  const g1w = await g1.waitLast((x) => x.t === "welcome");
  ok(g1w && g1w.session === "01" && g1w.role === "member", "S11: guest joined via short invite without password");

  // Second use of the same one-time code must fail with bad_invite
  const g2 = client("Guest2", "#FF66AA"); await g2.open;
  g2.send({ t: "join", user: g2.user, invite: invCode, ver: "26.12.08" });
  const g2Err = await g2.waitLast((x) => x.t === "error");
  ok(g2Err && g2Err.code === "bad_invite", "S11: one-time invite is consumed after first join");
  g2.ws.close();

  // 15. S10 Host handover + Kick
  h.msgs.length = 0; m2.msgs.length = 0;
  h.send({ t: "coop", action: "host.transfer", data: { targetId: m2.user.id } });
  const m2Role = await m2.waitLast((x) => x.t === "role_change" && x.role === "leader");
  const hRole = await h.waitLast((x) => x.t === "role_change" && x.role === "member");
  ok(m2Role && typeof m2Role.resume === "string" && m2Role.resume.length > 10 && hRole && hRole.role === "member",
     "S10: host.transfer promotes target to leader with resume token and demotes old host");

  // Old host can no longer kick; new host (m2) can kick Guest1
  h.msgs.length = 0;
  h.send({ t: "coop", action: "peer.kick", data: { targetId: g1.user.id } });
  const notLeaderErr = await h.waitLast((x) => x.t === "error" && x.code === "not_leader");
  ok(Boolean(notLeaderErr), "S10: former host rejected on peer.kick after handover");

  g1.msgs.length = 0; h.msgs.length = 0;
  m2.send({ t: "coop", action: "peer.kick", data: { targetId: g1.user.id } });
  const kickedErr = await g1.waitLast((x) => x.t === "error" && x.code === "kicked");
  const presAfterKick = await h.waitLast((x) => x.t === "presence" && !x.peers.some((p) => p.id === g1.user.id));
  ok(Boolean(kickedErr) && Boolean(presAfterKick), "S10: new host kicked Guest1 and room presence updated");

  // 16. Isolation
  ok(h2.msgs.length === 0, "Session 02 received zero leaks from Session 01");

  // 17. Security: forged proxy headers ignored without FLIM_TRUST_PROXY (rate limit still trips)
  let throttled = false;
  for (let attempt = 0; attempt < 10; attempt++) {
    const spoofIp = `203.0.113.${attempt + 1}`;
    const ws = new WebSocket(`ws://127.0.0.1:${PORT}`, {
      headers: { "cf-connecting-ip": spoofIp, "fly-client-ip": spoofIp },
    });
    const err = await new Promise((res) => {
      ws.on("open", () => ws.send(JSON.stringify({ t: "join", session: "01", password: "wrong", user: { id: `atk-${attempt}`, name: "Atk" } })));
      ws.on("message", (d) => { const m = JSON.parse(d.toString()); if (m.t === "error") res(m); });
      ws.on("error", () => res(null));
      setTimeout(() => res(null), 2000);
    });
    ws.close();
    if (err && err.code === "too_many_attempts") { throttled = true; break; }
  }
  ok(throttled, "Security: forged cf-connecting-ip / fly-client-ip ignored when FLIM_TRUST_PROXY is unset");

  h.ws.close(); m2.ws.close(); g1.ws.close(); h2.ws.close();
  srv.kill();
  console.log(failed ? `${failed} FAILED` : "all coop tests passed");
  process.exit(failed ? 1 : 0);
})();
