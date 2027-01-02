"""Unit tests for client/launcher/device_flcoop.py outside FL Studio.

Mocks FL's embedded Python modules (device, transport, mixer, channels,
plugins, patterns, general, ui, midi) to verify:
1. OnSysEx and OnRefresh perform ZERO FL API calls and ZERO midiOutSysex sends.
2. OnIdle drains the inbox, enforces TTL, coalesces rapid updates, and retries
   transient "operation unsafe at current time" errors.
3. All channels.* and plugins.* calls pass useGlobalIndex=1 and pickupMode=0.
4. OnProjectLoad clears queues/caches and announces reload.
5. UTF-8 names (PT-BR accents) survive 7-bit SysEx percent-encoding cleanly.
6. New official API handlers (tempo, mixer routing, pattern jump, meta, diag).
"""

from __future__ import annotations

import pathlib
import sys
import types
import unittest

LAUNCHER_DIR = pathlib.Path(__file__).resolve().parent.parent / "launcher"
sys.path.insert(0, str(LAUNCHER_DIR))

import device_flcoop as mod  # noqa: E402


class FakeEvent:
    def __init__(self, sysex: bytes) -> None:
        self.sysex = sysex
        self.handled = False


def make_sysex(msg_type: int, payload: str = "") -> bytes:
    return mod.MAGIC + bytes([msg_type & 0x7F]) + payload.encode("ascii") + b"\xF7"


class FakeFL:
    def __init__(self) -> None:
        self.sent: list[tuple[int, str]] = []
        self.calls: list[tuple[str, tuple]] = []
        self.playing = False
        self.loop_mode = 0
        self.song_ticks = 0
        self.mix_sel = 2
        self.mix_names = {2: "Violão Master | Solo"}
        self.chan_sel = 4
        self.chan_names = {4: "Bateria — Refrão"}
        self.fail_unsafe_remaining = 0
        self.safe_to_edit = True
        self.in_popup = False
        self.changed_flag = 0
        self.undo_pos = 1
        self.undo_cnt = 1
        self.undo_last = 0
        self.now = 100.0

    def install(self) -> None:
        fl = self

        device = types.SimpleNamespace(
            isAssigned=lambda: True,
            midiOutSysex=self._record_send,
        )
        midi = types.SimpleNamespace(
            SONGLENGTH_ABSTICKS=2,
            REC_UpdateValue=1,
            REC_UpdateControl=2,
            REC_Tempo=0x40000005,
            PL_Start=0,
            PL_LoadOk=100,
            PL_LoadError=200,
        )

        def maybe_unsafe(name: str, *args):
            fl.calls.append((name, args))
            if fl.fail_unsafe_remaining > 0:
                fl.fail_unsafe_remaining -= 1
                raise RuntimeError("Operation unsafe at current time: mid-cycle")

        transport = types.SimpleNamespace(
            isPlaying=lambda: fl.playing,
            getLoopMode=lambda: fl.loop_mode,
            getSongPos=lambda mode=0: fl.song_ticks,
            setLoopMode=lambda: (maybe_unsafe("transport.setLoopMode"), setattr(fl, "loop_mode", 1 - fl.loop_mode)),
            setSongPos=lambda pos, mode=0: (maybe_unsafe("transport.setSongPos", pos, mode), setattr(fl, "song_ticks", pos)),
            start=lambda: (maybe_unsafe("transport.start"), setattr(fl, "playing", True)),
            stop=lambda: (maybe_unsafe("transport.stop"), setattr(fl, "playing", False)),
        )
        mixer = types.SimpleNamespace(
            trackNumber=lambda: fl.mix_sel,
            getTrackName=lambda tr: fl.mix_names.get(tr, f"Insert {tr}"),
            isTrackMuted=lambda tr: False,
            muteTrack=lambda tr, val=-1: maybe_unsafe("mixer.muteTrack", tr, val),
            setTrackVolume=lambda tr, v, pm=-1: maybe_unsafe("mixer.setTrackVolume", tr, round(v, 4), pm),
            setTrackPan=lambda tr, p, pm=-1: maybe_unsafe("mixer.setTrackPan", tr, round(p, 4), pm),
            setTrackStereoSep=lambda tr, s, pm=-1: maybe_unsafe("mixer.setTrackStereoSep", tr, round(s, 4), pm),
            setCurrentTempo=lambda bpm, wait=0: maybe_unsafe("mixer.setCurrentTempo", bpm, wait),
            setRouteTo=lambda src, dst, on: maybe_unsafe("mixer.setRouteTo", src, dst, on),
            afterRoutingChanged=lambda: maybe_unsafe("mixer.afterRoutingChanged"),
            setRouteToLevel=lambda src, dst, lvl: maybe_unsafe("mixer.setRouteToLevel", src, dst, round(lvl, 4)),
            setTrackName=lambda tr, name: maybe_unsafe("mixer.setTrackName", tr, name),
            setTrackColor=lambda tr, col: maybe_unsafe("mixer.setTrackColor", tr, col),
            trackCount=lambda: 8,
            isTrackPluginValid=lambda tr, sl: (tr == 1 and sl == 0),
            getEventIDName=lambda rid: "Cutoff",
            getEventIDValueString=lambda rid, val: "1.2 kHz",
            setEqGain=lambda tr, b, v: maybe_unsafe("mixer.setEqGain", tr, b, round(v, 3)),
            enableTrackSlots=lambda tr, on: maybe_unsafe("mixer.enableTrackSlots", tr, on),
            setTrackNumber=lambda tr: maybe_unsafe("mixer.setTrackNumber", tr),
            focusEditor=lambda tr, sl: maybe_unsafe("mixer.focusEditor", tr, sl),
        )
        channels = types.SimpleNamespace(
            channelCount=lambda use_global=0: 4,
            selectedChannel=lambda can_none=0, offset=0, use_global=0: (
                fl.calls.append(("channels.selectedChannel", (can_none, offset, use_global))) or fl.chan_sel
            ),
            getChannelName=lambda ch, use_global=0: (
                fl.calls.append(("channels.getChannelName", (ch, use_global))) or fl.chan_names.get(ch, f"Ch {ch}")
            ),
            isChannelMuted=lambda ch, use_global=0: False,
            muteChannel=lambda ch, val=-1, use_global=0: maybe_unsafe("channels.muteChannel", ch, val, use_global),
            setChannelVolume=lambda ch, v, pm=-1, use_global=0: maybe_unsafe("channels.setChannelVolume", ch, round(v, 4), pm, use_global),
            setChannelPan=lambda ch, p, pm=-1, use_global=0: maybe_unsafe("channels.setChannelPan", ch, round(p, 4), pm, use_global),
            setChannelPitch=lambda ch, v, mode=0, pm=-1, use_global=0: maybe_unsafe("channels.setChannelPitch", ch, round(v, 4), mode, pm, use_global),
            setTargetFxTrack=lambda ch, tr, use_global=0: maybe_unsafe("channels.setTargetFxTrack", ch, tr, use_global),
            setChannelName=lambda ch, name, use_global=0: maybe_unsafe("channels.setChannelName", ch, name, use_global),
            setChannelColor=lambda ch, col, use_global=0: maybe_unsafe("channels.setChannelColor", ch, col, use_global),
            selectOneChannel=lambda ch, use_global=0: maybe_unsafe("channels.selectOneChannel", ch, use_global),
            focusEditor=lambda ch, use_global=0: maybe_unsafe("channels.focusEditor", ch, use_global),
            setGridBit=lambda ch, st, on, use_global=0: maybe_unsafe("channels.setGridBit", ch, st, on, use_global),
            midiNoteOn=lambda ch, n, v, channel=-1: maybe_unsafe("channels.midiNoteOn", ch, n, v, channel),
        )
        plugins = types.SimpleNamespace(
            isValid=lambda idx, slot=-1, use_global=0: (
                fl.calls.append(("plugins.isValid", (idx, slot, use_global))) or (idx in (0, 3) and slot == -1) or (idx == 1 and slot == 0)
            ),
            getPluginName=lambda idx, slot=-1, user=0, use_global=0: "Serum 2" if slot == -1 else "Pro-Q 3",
            setParamValue=lambda v, pidx, idx, slot=-1, pm=-1, use_global=0: maybe_unsafe(
                "plugins.setParamValue", round(v, 4), pidx, idx, slot, pm, use_global
            ),
        )
        playlist = types.SimpleNamespace(
            scrollTo=lambda tr: maybe_unsafe("playlist.scrollTo", tr),
            setTrackName=lambda tr, name: maybe_unsafe("playlist.setTrackName", tr, name),
            setTrackColor=lambda tr, col: maybe_unsafe("playlist.setTrackColor", tr, col),
            isTrackMuted=lambda tr: False,
            muteTrack=lambda tr: maybe_unsafe("playlist.muteTrack", tr),
            isTrackSolo=lambda tr: False,
            soloTrack=lambda tr: maybe_unsafe("playlist.soloTrack", tr),
            isTrackMuteLock=lambda tr: False,
            muteTrackLock=lambda tr: maybe_unsafe("playlist.muteTrackLock", tr),
        )
        patterns = types.SimpleNamespace(
            jumpToPattern=lambda p: maybe_unsafe("patterns.jumpToPattern", p),
            setPatternName=lambda p, name: maybe_unsafe("patterns.setPatternName", p, name),
            setPatternColor=lambda p, col: maybe_unsafe("patterns.setPatternColor", p, col),
        )
        general = types.SimpleNamespace(
            getVersion=lambda: 45,
            getRecPPQ=lambda: 96,
            safeToEdit=lambda: fl.safe_to_edit,
            getChangedFlag=lambda: fl.changed_flag,
            getUndoHistoryPos=lambda: fl.undo_pos,
            getUndoHistoryCount=lambda: fl.undo_cnt,
            getUndoHistoryLast=lambda: fl.undo_last,
            processRECEvent=lambda rid, val, flags: maybe_unsafe("general.processRECEvent", rid, val, flags),
        )
        ui = types.SimpleNamespace(
            getVersion=lambda: "25.2.3.5171",
            getFocused=lambda w: w == 5,
            getFocusedPluginName=lambda: "Serum 2",
            getFocusedFormCaption=lambda: "Serum 2",
            isInPopupMenu=lambda: fl.in_popup,
            isClosing=lambda: False,
            showWindow=lambda w: maybe_unsafe("ui.showWindow", w),
            setFocused=lambda w: maybe_unsafe("ui.setFocused", w),
            miDisplayRect=lambda a, b, d: maybe_unsafe("ui.miDisplayRect", a, b, d),
            crDisplayRect=lambda a, b, c, d, dur: maybe_unsafe("ui.crDisplayRect", a, b, c, d, dur),
            setHintMsg=lambda msg: maybe_unsafe("ui.setHintMsg", msg),
        )

        mod.device = device
        mod.midi = midi
        mod.transport = transport
        mod.mixer = mixer
        mod.channels = channels
        mod.plugins = plugins
        mod.playlist = playlist
        mod.patterns = patterns
        mod.general = general
        mod.ui = ui
        mod._now = lambda: fl.now
        mod._dropped_expired = 0
        mod._err_count = 0

    def _record_send(self, raw: bytes) -> None:
        assert raw[:6] == mod.MAGIC and raw[-1] == 0xF7
        assert all(b < 0x80 for b in raw[1:-1]), f"non-7-bit byte in {raw!r}"
        self.sent.append((raw[6], raw[7:-1].decode("ascii")))


class DeviceFlcoopTests(unittest.TestCase):
    def setUp(self) -> None:
        self.fl = FakeFL()
        self.fl.install()
        mod.OnInit()
        self.fl.sent.clear()
        self.fl.calls.clear()

    def test_onsysex_and_onrefresh_never_call_fl_or_send(self) -> None:
        ev1 = FakeEvent(make_sysex(mod.MSG_PING, "42"))
        ev2 = FakeEvent(make_sysex(mod.MSG_MIXER_APPLY, "v,1,8000"))
        mod.OnSysEx(ev1)
        mod.OnSysEx(ev2)
        mod.OnRefresh(0xFFFF)

        self.assertTrue(ev1.handled)
        self.assertTrue(ev2.handled)
        self.assertEqual(self.fl.sent, [])
        self.assertEqual(self.fl.calls, [])

        mod.OnIdle()
        self.assertTrue(any(t == mod.MSG_PONG and p == "42" for t, p in self.fl.sent))
        self.assertIn(("mixer.setTrackVolume", (1, 0.5, 0)), self.fl.calls)

    def test_global_index_and_pickup_none_and_explicit_mute(self) -> None:
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_HELLO_ACK, "v=1;ok=1")))
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_CHAN_APPLY, "v,3,6400")))
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_CHAN_APPLY, "p,3,9600")))
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_CHAN_APPLY, "m,3,0")))
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_CHAN_APPLY, "r,3,7")))
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_MIXER_APPLY, "m,2,0")))
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_PLUG_APPLY, "00038005,3,-1,5,32768")))
        mod.OnIdle()

        self.assertIn(("channels.setChannelVolume", (3, 0.5, 0, 1)), self.fl.calls)
        self.assertIn(("channels.setChannelPan", (3, 0.5, 0, 1)), self.fl.calls)
        self.assertIn(("channels.muteChannel", (3, 1, 1)), self.fl.calls)
        self.assertIn(("channels.setTargetFxTrack", (3, 7, 1)), self.fl.calls)
        self.assertIn(("mixer.muteTrack", (2, 1)), self.fl.calls)
        self.assertIn(("plugins.isValid", (3, -1, 1)), self.fl.calls)
        self.assertIn(("plugins.setParamValue", (0.5, 5, 3, -1, 0, 1)), self.fl.calls)
        self.assertIn(("channels.selectedChannel", (1, 0, 1)), self.fl.calls)
        self.assertIn(("channels.getChannelName", (4, 1)), self.fl.calls)

    def test_coalescing_keeps_latest_value_per_target(self) -> None:
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_MIXER_APPLY, "v,5,1000")))
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_MIXER_APPLY, "v,5,4000")))
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_MIXER_APPLY, "v,5,16000")))
        mod.OnIdle()

        vol_calls = [c for c in self.fl.calls if c[0] == "mixer.setTrackVolume"]
        self.assertEqual(vol_calls, [("mixer.setTrackVolume", (5, 1.0, 0))])

    def test_unsafe_guard_defers_and_retries_on_next_idle(self) -> None:
        self.fl.fail_unsafe_remaining = 2
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_TEMPO_APPLY, "128000")))

        mod.OnIdle()  # fails 1st -> deferred
        self.assertEqual(len(mod._deferred_ops), 1)
        self.fl.now += 0.05
        mod.OnIdle()  # fails 2nd -> deferred
        self.assertEqual(len(mod._deferred_ops), 1)
        self.fl.now += 0.05
        mod.OnIdle()  # succeeds 3rd
        self.assertEqual(len(mod._deferred_ops), 0)
        tempo_calls = [c for c in self.fl.calls if c[0] == "mixer.setCurrentTempo"]
        self.assertEqual(len(tempo_calls), 3)
        self.assertEqual(tempo_calls[-1][1], (128.0, 1))

    def test_ttl_drops_stale_transport_after_modal_pause(self) -> None:
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_TRANSPORT_APPLY, "1,1,96")))
        self.fl.now += mod.TTL_TRANSPORT_S + 0.5
        mod.OnIdle()

        self.assertFalse(self.fl.playing)
        self.assertEqual(mod._dropped_expired, 1)

    def test_on_project_load_clears_queues_and_reannounces_hello(self) -> None:
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_MIXER_APPLY, "v,1,8000")))
        mod.OnProjectLoad(mod.midi.PL_Start)
        self.assertEqual(len(mod._inbox), 0)
        self.assertEqual(self.fl.sent[-1], (mod.MSG_PROJECT_LOAD, "0"))

        self.fl.sent.clear()
        mod.OnProjectLoad(mod.midi.PL_LoadOk)
        types_sent = [t for t, _ in self.fl.sent]
        self.assertEqual(types_sent, [mod.MSG_PROJECT_LOAD, mod.MSG_HELLO])
        self.assertFalse(mod._acked)

    def test_utf8_roundtrip_over_7bit_sysex(self) -> None:
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_HELLO_ACK, "v=1;ok=1")))
        mod.OnIdle()

        mix_msgs = [p for t, p in self.fl.sent if t == mod.MSG_MIXER_SEL]
        chan_msgs = [p for t, p in self.fl.sent if t == mod.MSG_CHAN_SEL]
        self.assertTrue(mix_msgs)
        self.assertTrue(chan_msgs)
        _, enc_mix = mix_msgs[-1].split("|", 1)
        _, enc_chan = chan_msgs[-1].split("|", 1)
        self.assertEqual(mod._pct_decode_utf8(enc_mix), "Violão Master | Solo")
        self.assertEqual(mod._pct_decode_utf8(enc_chan), "Bateria — Refrão")

    def test_official_route_nav_and_meta_ops(self) -> None:
        enc_name = mod._pct_encode_utf8("Violão Base")
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_MIXER_ROUTE, "2,5,1,750")))
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_NAV_JUMP, "p,4")))
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_META_APPLY, f"c,1,n,{enc_name}")))
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_META_APPLY, "m,2,c,ff3366")))
        mod.OnIdle()

        self.assertIn(("mixer.setRouteTo", (2, 5, True)), self.fl.calls)
        self.assertIn(("mixer.afterRoutingChanged", ()), self.fl.calls)
        self.assertIn(("mixer.setRouteToLevel", (2, 5, 0.75)), self.fl.calls)
        self.assertIn(("patterns.jumpToPattern", (4,)), self.fl.calls)
        self.assertIn(("channels.setChannelName", (1, "Violão Base", 1)), self.fl.calls)
        self.assertIn(("mixer.setTrackColor", (2, 0xFF3366)), self.fl.calls)

    def test_hello_req_pull_and_backoff_without_200_tick_cutoff(self) -> None:
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_HELLO_REQ, "1")))
        mod.OnIdle()
        self.assertEqual(self.fl.sent[-1][0], mod.MSG_HELLO)
        self.assertIn("v=6;b=", self.fl.sent[-1][1])

        self.fl.sent.clear()
        mod._idle_ticks = 299
        mod.OnIdle()
        self.assertEqual([t for t, _ in self.fl.sent], [mod.MSG_HELLO])

    def test_live_jam_note_in_and_stuck_note_release(self) -> None:
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_HELLO_ACK, "v=1;ok=1")))
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_JAM_NOTE_IN, "2,60,110")))
        mod.OnIdle()
        self.assertIn(("channels.midiNoteOn", (2, 60, 110, -1)), self.fl.calls)

        # Stuck note auto-release after > 12s
        self.fl.now += 13.0
        mod.OnIdle()
        self.assertIn(("channels.midiNoteOn", (2, 60, 0, -1)), self.fl.calls)

        # Hardware MIDI OnMidiMsg queues without sending until OnIdle
        self.fl.sent.clear()
        ev = types.SimpleNamespace(status=0x90, data1=64, data2=95)
        mod.OnMidiMsg(ev)
        self.assertEqual(self.fl.sent, [])
        mod.OnIdle()
        self.assertTrue(any(t == mod.MSG_JAM_NOTE_OUT and p.endswith(",64,95") for t, p in self.fl.sent))

    def test_param_label_vst_scan_highlight_and_nav_popup_guard(self) -> None:
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_HELLO_ACK, "v=1;ok=1")))
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_PARAM_LABEL_REQ, "00038005,32768")))
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_VST_SCAN_REQ, "1")))
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_UI_HIGHLIGHT, "m,2,1200")))
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_PL_TRACK_APPLY, "n,3,Vocais%20Lead")))
        mod.OnIdle()

        self.assertTrue(any(t == mod.MSG_PARAM_LABEL_RES and "Cutoff" in p for t, p in self.fl.sent))
        self.assertTrue(any(t == mod.MSG_VST_SCAN_RES and "Serum" in p and "Pro-Q" in p for t, p in self.fl.sent))
        self.assertIn(("ui.miDisplayRect", (2, 2, 1200)), self.fl.calls)
        self.assertIn(("playlist.setTrackName", (3, "Vocais Lead")), self.fl.calls)

        # Popup menu active -> nav jump must not steal focus
        self.fl.calls.clear()
        self.fl.in_popup = True
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_NAV_JUMP, "w,0")))
        mod.OnIdle()
        self.assertEqual([c for c in self.fl.calls if c[0] == "ui.showWindow"], [])

    def test_step_sequencer_coalescing_preserves_distinct_steps(self) -> None:
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_CHAN_APPLY, "g,1,0,1")))
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_CHAN_APPLY, "g,1,4,1")))
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_CHAN_APPLY, "g,1,0,0")))
        mod.OnIdle()

        grid_calls = [c for c in self.fl.calls if c[0] == "channels.setGridBit"]
        self.assertEqual(
            grid_calls,
            [
                ("channels.setGridBit", (1, 0, False, 1)),
                ("channels.setGridBit", (1, 4, True, 1)),
            ],
        )

    def test_channel_solo_and_mute_legacy_2arg_fallback(self) -> None:
        solo_log: list[tuple[int, int]] = []
        mute_log: list[int] = []
        mod.channels.soloChannel = lambda ch, val: solo_log.append((ch, val))
        mod.channels.isChannelMuted = lambda ch: False
        mod.channels.muteChannel = lambda ch: mute_log.append(ch)

        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_CHAN_APPLY, "S,2,0")))
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_CHAN_APPLY, "S,2,1")))
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_CHAN_APPLY, "m,2,0")))
        mod.OnIdle()

        self.assertEqual(solo_log, [(2, 1)])  # coalesced to latest S,2,1
        mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_CHAN_APPLY, "S,2,0")))
        mod.OnIdle()
        self.assertEqual(solo_log[-1], (2, 0))  # unsolo must pass 0, never GLOBAL=1
        self.assertEqual(mute_log, [2])

    def test_concurrent_sysex_and_idle_thread_safety(self) -> None:
        import threading

        errors: list[Exception] = []

        def producer() -> None:
            try:
                for i in range(200):
                    mod.OnSysEx(FakeEvent(make_sysex(mod.MSG_MIXER_APPLY, f"v,{i % 8},{i * 10}")))
                    mod.OnMidiMsg(types.SimpleNamespace(status=0x90, data1=60 + (i % 12), data2=100))
            except Exception as exc:  # pragma: no cover
                errors.append(exc)

        def consumer() -> None:
            try:
                for _ in range(100):
                    mod.OnIdle()
            except Exception as exc:  # pragma: no cover
                errors.append(exc)

        t1 = threading.Thread(target=producer)
        t2 = threading.Thread(target=consumer)
        t1.start()
        t2.start()
        t1.join()
        t2.join()
        self.assertEqual(errors, [])


if __name__ == "__main__":
    unittest.main()
