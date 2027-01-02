# name=flcoop Bridge
# url=https://github.com/Offrain-code/flcoop
# supportedDevices=flcoop Bridge
"""Official FL Studio Python MIDI Scripting bridge for flcoop.

Architecture & safety invariants:
- OnSysEx() and OnMidiMsg() run on FL's MIDI input thread (or WinMM callback
  thread): they ONLY decode and queue messages into _inbox / _jam_out_q. They
  NEVER call FL APIs or device.midiOutSysex() directly (prevents deadlock).
- OnRefresh() fires every few ms during automation playback: it ONLY records
  dirty flags. All reads and SysEx sends happen on OnIdle() (FL's main thread).
- All channels.* and plugins.* calls explicitly pass useGlobalIndex=1 (GLOBAL)
  and pickupMode=0 (PICKUP_NONE) so Channel Rack filter groups and MIDI Pickup
  mode never misroute or swallow remote edits.
- Checks general.safeToEdit() when available and parks transient FL refusals
  ("operation unsafe at current time") in _deferred_ops within a bounded TTL.
- OnProjectLoad(status) flushes stale queues/caches and notifies the C engine.
"""

from collections import deque
import threading
import time

try:
    import channels
    import device
    import general
    import midi
    import mixer
    import patterns
    import playlist
    import plugins
    import transport
    import ui
except ImportError:
    channels = device = general = midi = None
    mixer = patterns = playlist = plugins = transport = ui = None

MAGIC = bytes([0xF0, 0x7D, 0x46, 0x4C, 0x43, 0x01])
SCRIPT_VER = 6
SCRIPT_BUILD = "__FLCOOP_SCRIPT_BUILD__"

MSG_HELLO = 0x01
MSG_HELLO_ACK = 0x02
MSG_PING = 0x03
MSG_PONG = 0x04
MSG_HELLO_REQ = 0x05
MSG_PROJECT_LOAD = 0x06
MSG_DIAG_STATE = 0x07
MSG_FOCUS_INFO = 0x08
MSG_TRANSPORT_STATE = 0x10
MSG_TRANSPORT_APPLY = 0x11
MSG_TEMPO_APPLY = 0x12
MSG_NAV_JUMP = 0x13
MSG_PARAM_LABEL_REQ = 0x15
MSG_PARAM_LABEL_RES = 0x16
MSG_UI_HIGHLIGHT = 0x17
MSG_HINT = 0x18
MSG_SNAP_STATE = 0x19
MSG_SNAP_APPLY = 0x1A
MSG_ZOOM_APPLY = 0x1B
MSG_MIXER_APPLY = 0x20
MSG_MIXER_SEL = 0x21
MSG_MIXER_ROUTE = 0x22
MSG_PL_TRACK_APPLY = 0x23
MSG_CHAN_APPLY = 0x30
MSG_CHAN_SEL = 0x31
MSG_PLUG_APPLY = 0x32
MSG_META_APPLY = 0x33
MSG_VST_SCAN_REQ = 0x34
MSG_VST_SCAN_RES = 0x35
MSG_JAM_NOTE_OUT = 0x40
MSG_JAM_NOTE_IN = 0x41

GLOBAL = 1
PICKUP_NONE = 0

INBOX_CAP = 128
JAM_OUT_CAP = 64
DEFER_MAX_TICKS = 200
TTL_TRANSPORT_S = 2.5
TTL_APPLY_S = 4.0
TTL_JAM_S = 0.6
POLL_MIN_INTERVAL_S = 0.04

_acked = False
_idle_ticks = 0
_dirty_flags = 0
_force_poll = False
_last_poll_at = 0.0
_last_play = -1
_last_mode = -1
_last_ticks = -1
_last_mix_sel = -1
_last_mix_name = ""
_last_chan_sel = -1
_last_chan_name = ""
_last_snap_mode = -1
_last_focus_sig = None
_tr_suppress_until = 0.0

_q_lock = threading.Lock()
_inbox = deque()
_deferred_ops = deque()
_jam_out_q = deque()
_active_jam_notes = {}  # (ch, note) -> last_on_time
_dropped_expired = 0
_err_count = 0
_last_diag_sig = None

_SAFE_ASCII = frozenset(
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
    "-_.~()[]+:=@#/,;!?"
)


def _now():
    return time.monotonic()


def _clamp(v, lo, hi):
    if v < lo:
        return lo
    if v > hi:
        return hi
    return v


def is_unsafe_guard(message):
    guard = "operation unsafe at current time"
    low = str(message).strip().lower()
    return low in (guard, guard + ": mid-cycle", guard + " (mid-cycle)")


def _safe_to_edit():
    if general is None or not hasattr(general, "safeToEdit"):
        return True
    try:
        return bool(general.safeToEdit())
    except Exception:
        return True


def _pct_encode_utf8(text, max_out=180):
    if not text:
        return ""
    raw = str(text).encode("utf-8", "ignore")
    out = []
    out_len = 0
    for b in raw:
        ch = chr(b)
        if b < 0x80 and ch in _SAFE_ASCII:
            tok = ch
        else:
            tok = "%%%02X" % b
        if out_len + len(tok) > max_out:
            break
        out.append(tok)
        out_len += len(tok)
    return "".join(out)


def _pct_decode_utf8(text):
    if not text:
        return ""
    out = bytearray()
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        if c == "%" and i + 2 < n:
            hx = text[i + 1 : i + 3]
            try:
                out.append(int(hx, 16))
                i += 3
                continue
            except ValueError:
                pass
        out.append(ord(c) & 0x7F)
        i += 1
    return out.decode("utf-8", "replace")


def _send(msg_type, text=""):
    if device is None or not device.isAssigned():
        return
    try:
        raw = bytes(b & 0x7F for b in text.encode("ascii", "ignore"))
        if len(raw) > 480:
            cut = 480
            if raw[cut - 1] == 0x25:
                cut -= 1
            elif cut >= 2 and raw[cut - 2] == 0x25:
                cut -= 2
            raw = raw[:cut]
        device.midiOutSysex(MAGIC + bytes([msg_type & 0x7F]) + raw + b"\xF7")
    except Exception:
        pass


def _send_hello():
    ver = "unknown"
    api_ver = 0
    ppq = 96
    try:
        ver = str(ui.getVersion())
    except Exception:
        pass
    try:
        api_ver = int(general.getVersion())
    except Exception:
        pass
    try:
        ppq = int(general.getRecPPQ())
    except Exception:
        pass
    _send(
        MSG_HELLO,
        "v=%d;b=%s;fl=%s;api=%d;ppq=%d" % (SCRIPT_VER, SCRIPT_BUILD, ver, api_ver, ppq),
    )


def _send_diag(force=False):
    global _last_diag_sig
    changed = -1
    upos = -1
    ucnt = -1
    ulast = -1
    try:
        changed = 1 if int(general.getChangedFlag()) != 0 else 0
    except Exception:
        pass
    try:
        upos = int(general.getUndoHistoryPos())
        ucnt = int(general.getUndoHistoryCount())
        ulast = int(general.getUndoHistoryLast())
    except Exception:
        pass
    sig = (len(_deferred_ops), _dropped_expired, _err_count, changed, upos, ucnt, ulast)
    if force or sig != _last_diag_sig:
        _last_diag_sig = sig
        if _acked:
            _send(MSG_DIAG_STATE, "%d,%d,%d,%d,%d,%d,%d" % sig)


def _get_song_ticks():
    try:
        return int(transport.getSongPos(midi.SONGLENGTH_ABSTICKS))
    except Exception:
        return -1


def _reset_caches():
    global _last_play, _last_mode, _last_ticks
    global _last_mix_sel, _last_mix_name, _last_chan_sel, _last_chan_name
    global _last_focus_sig, _tr_suppress_until, _dirty_flags, _last_diag_sig, _last_snap_mode
    _last_play = -1
    _last_mode = -1
    _last_ticks = -1
    _last_mix_sel = -1
    _last_mix_name = ""
    _last_chan_sel = -1
    _last_chan_name = ""
    _last_focus_sig = None
    _last_snap_mode = -1
    _tr_suppress_until = 0.0
    _dirty_flags = 0
    _last_diag_sig = None


def _poll_focus(force=False):
    global _last_focus_sig
    if ui is None:
        return
    wid = -1
    try:
        for w in (0, 1, 2, 3, 4, 5):
            if ui.getFocused(w):
                wid = w
                break
    except Exception:
        pass
    pname = ""
    try:
        pname = str(ui.getFocusedPluginName() or "")[:48]
    except Exception:
        pass
    cap = ""
    try:
        cap = str(ui.getFocusedFormCaption() or "")[:64]
    except Exception:
        pass
    in_popup = 0
    try:
        in_popup = 1 if ui.isInPopupMenu() else 0
    except Exception:
        pass
    closing = 0
    try:
        closing = 1 if ui.isClosing() else 0
    except Exception:
        pass
    sig = (wid, pname, cap, in_popup, closing)
    if force or sig != _last_focus_sig:
        _last_focus_sig = sig
        if _acked:
            _send(
                MSG_FOCUS_INFO,
                "%d|%s|%s|%d|%d"
                % (wid, _pct_encode_utf8(pname, 120), _pct_encode_utf8(cap, 140), in_popup, closing),
            )


def _poll_state(force=False):
    global _last_play, _last_mode, _last_ticks
    global _last_mix_sel, _last_mix_name, _last_chan_sel, _last_chan_name, _last_snap_mode
    global _last_poll_at, _force_poll, _dirty_flags
    now = _now()
    if not force and not _dirty_flags and (now - _last_poll_at) < POLL_MIN_INTERVAL_S:
        return
    _last_poll_at = now
    _dirty_flags = 0
    _force_poll = False

    try:
        playing = 1 if transport.isPlaying() else 0
        mode = 1 if transport.getLoopMode() else 0
        ticks = _get_song_ticks()
    except Exception:
        playing, mode, ticks = _last_play, _last_mode, _last_ticks
    if playing >= 0:
        if _last_play < 0:
            _last_play, _last_mode, _last_ticks = playing, mode, ticks
            if force and _acked:
                _send(MSG_TRANSPORT_STATE, "%d,%d,%d" % (playing, mode, ticks))
        elif now >= _tr_suppress_until:
            changed = (playing != _last_play) or (mode != _last_mode)
            if not changed and ticks >= 0 and _last_ticks >= 0:
                if playing == 0 and ticks != _last_ticks:
                    changed = True
                elif playing == 1 and (ticks < _last_ticks or (ticks - _last_ticks) > 384):
                    changed = True
            if changed or force:
                _last_play, _last_mode, _last_ticks = playing, mode, ticks
                if _acked:
                    _send(MSG_TRANSPORT_STATE, "%d,%d,%d" % (playing, mode, ticks))
            else:
                _last_ticks = ticks

    try:
        sel = int(mixer.trackNumber())
        try:
            mname = str(mixer.getTrackName(sel) or "")[:48]
        except Exception:
            mname = ""
        if force or sel != _last_mix_sel or mname != _last_mix_name:
            _last_mix_sel = sel
            _last_mix_name = mname
            if _acked:
                _send(MSG_MIXER_SEL, "%d|%s" % (sel, _pct_encode_utf8(mname)))
    except Exception:
        pass

    try:
        try:
            csel = int(channels.selectedChannel(1, 0, GLOBAL))
        except TypeError:
            csel = int(channels.selectedChannel(1))
        if csel >= 0:
            try:
                cname = str(channels.getChannelName(csel, GLOBAL) or "")[:48]
            except TypeError:
                cname = str(channels.getChannelName(csel) or "")[:48]
            except Exception:
                cname = ""
            if force or csel != _last_chan_sel or cname != _last_chan_name:
                _last_chan_sel = csel
                _last_chan_name = cname
                if _acked:
                    _send(MSG_CHAN_SEL, "%d|%s" % (csel, _pct_encode_utf8(cname)))
    except Exception:
        pass

    try:
        if ui is not None and hasattr(ui, "getSnapMode"):
            sm = int(ui.getSnapMode())
            if force or sm != _last_snap_mode:
                _last_snap_mode = sm
                if _acked:
                    _send(MSG_SNAP_STATE, "%d" % sm)
    except Exception:
        pass

    _send_diag(force=force)


def _coalesce_key(msg_type, payload):
    if msg_type in (MSG_TRANSPORT_APPLY, MSG_TEMPO_APPLY, MSG_HINT, MSG_SNAP_APPLY, MSG_ZOOM_APPLY):
        return (msg_type,)
    if msg_type == MSG_NAV_JUMP:
        parts = payload.split(",")
        if parts:
            return (msg_type, parts[0])
    if msg_type == MSG_CHAN_APPLY:
        parts = payload.split(",")
        if len(parts) >= 3 and parts[0] == "g":
            return (msg_type, parts[0], parts[1], parts[2])
        if len(parts) >= 2:
            return (msg_type, parts[0], parts[1])
    if msg_type in (MSG_MIXER_APPLY, MSG_PL_TRACK_APPLY):
        parts = payload.split(",")
        if len(parts) >= 2:
            return (msg_type, parts[0], parts[1])
    if msg_type == MSG_MIXER_ROUTE:
        parts = payload.split(",")
        if len(parts) >= 2:
            return (msg_type, parts[0], parts[1])
    if msg_type == MSG_PLUG_APPLY:
        parts = payload.split(",")
        if len(parts) >= 4:
            return (msg_type, parts[1], parts[2], parts[3])
    if msg_type == MSG_META_APPLY:
        parts = payload.split(",", 3)
        if len(parts) >= 3:
            return (msg_type, parts[0], parts[1], parts[2])
    if msg_type == MSG_PARAM_LABEL_REQ:
        parts = payload.split(",")
        if parts:
            return (msg_type, parts[0])
    return None


def _ttl_for(msg_type):
    if msg_type in (MSG_HELLO_ACK, MSG_PING, MSG_HELLO_REQ, MSG_VST_SCAN_REQ):
        return None
    if msg_type == MSG_JAM_NOTE_IN:
        return TTL_JAM_S
    if msg_type == MSG_TRANSPORT_APPLY:
        return TTL_TRANSPORT_S
    return TTL_APPLY_S


def _enqueue_item(queue, msg_type, payload, arrived, ticks=0):
    key = _coalesce_key(msg_type, payload)
    item = [msg_type, payload, arrived, ticks, key]
    with _q_lock:
        if key is not None:
            for i in range(len(queue)):
                if queue[i][4] == key:
                    queue[i] = item
                    return
        if len(queue) >= INBOX_CAP:
            queue.popleft()
        queue.append(item)


def _apply_transport(payload):
    global _last_play, _last_mode, _last_ticks, _tr_suppress_until
    parts = payload.split(",")
    if len(parts) < 1:
        return
    try:
        want_play = int(parts[0])
        want_mode = int(parts[1]) if len(parts) > 1 else -1
        want_ticks = int(parts[2]) if len(parts) > 2 else -1
    except ValueError:
        return
    _tr_suppress_until = _now() + 0.45
    if want_mode >= 0:
        cur_mode = 1 if transport.getLoopMode() else 0
        if cur_mode != want_mode:
            transport.setLoopMode()
    if want_ticks >= 0:
        transport.setSongPos(want_ticks, midi.SONGLENGTH_ABSTICKS)
    cur_play = 1 if transport.isPlaying() else 0
    if want_play == 1 and cur_play == 0:
        transport.start()
    elif want_play == 0 and cur_play == 1:
        transport.stop()
    _last_play = want_play
    if want_mode >= 0:
        _last_mode = want_mode
    if want_ticks >= 0:
        _last_ticks = want_ticks


def _apply_tempo(payload):
    try:
        bpm_milli = int(payload)
    except ValueError:
        return
    if bpm_milli < 10000 or bpm_milli > 999000:
        return
    try:
        mixer.setCurrentTempo(bpm_milli / 1000.0, 1)
        return
    except RuntimeError:
        raise
    except Exception:
        pass
    general.processRECEvent(
        midi.REC_Tempo, bpm_milli, midi.REC_UpdateValue | midi.REC_UpdateControl
    )


def _apply_nav_jump(payload):
    if ui is not None:
        try:
            if ui.isInPopupMenu():
                return
        except Exception:
            pass
    parts = payload.split(",")
    if len(parts) < 2:
        return
    kind = parts[0]
    try:
        a = int(parts[1])
        b = int(parts[2]) if len(parts) > 2 else -1
    except ValueError:
        return
    if kind == "p" and a >= 1 and patterns is not None:
        patterns.jumpToPattern(a)
    elif kind == "w" and ui is not None and a >= 0:
        ui.showWindow(a)
        ui.setFocused(a)
    elif kind == "c" and channels is not None and a >= 0:
        try:
            channels.selectOneChannel(a, GLOBAL)
        except TypeError:
            channels.selectOneChannel(a)
        if b > 0:
            try:
                channels.focusEditor(a, GLOBAL)
            except TypeError:
                channels.focusEditor(a)
    elif kind == "m" and mixer is not None and a >= 0:
        mixer.setTrackNumber(a)
        if b >= 0:
            try:
                mixer.focusEditor(a, b)
            except Exception:
                pass
    elif kind == "s" and playlist is not None and a >= 1:
        playlist.scrollTo(a)


def _apply_ui_highlight(payload):
    if ui is None:
        return
    parts = payload.split(",")
    if len(parts) < 3:
        return
    kind = parts[0]
    try:
        idx = int(parts[1])
        dur = _clamp(int(parts[2]), 200, 4000)
    except ValueError:
        return
    if kind == "m" and idx >= 0:
        ui.miDisplayRect(idx, idx, dur)
    elif kind == "c" and idx >= 0:
        ui.crDisplayRect(0, idx, 1, 1, dur)


def _apply_param_label_req(payload):
    if mixer is None:
        return
    parts = payload.split(",")
    if len(parts) < 2:
        return
    try:
        rec_id = int(parts[0], 16)
        raw_val = int(parts[1])
    except ValueError:
        return
    name = ""
    val_str = ""
    try:
        name = str(mixer.getEventIDName(rec_id) or "")[:48]
    except Exception:
        pass
    try:
        val_str = str(mixer.getEventIDValueString(rec_id, raw_val) or "")[:32]
    except Exception:
        pass
    if name or val_str:
        _send(
            MSG_PARAM_LABEL_RES,
            "%x|%s|%s" % (rec_id, _pct_encode_utf8(name, 120), _pct_encode_utf8(val_str, 80)),
        )


def _apply_mixer(payload):
    parts = payload.split(",")
    if len(parts) != 3:
        return
    op = parts[0]
    try:
        track = int(parts[1])
        raw = int(parts[2])
    except ValueError:
        return
    if op == "m":
        want_muted = 1 if raw == 0 else 0
        try:
            mixer.muteTrack(track, want_muted)
        except TypeError:
            if bool(mixer.isTrackMuted(track)) != bool(want_muted):
                mixer.muteTrack(track)
    elif op == "S":
        mixer.soloTrack(track, 1 if raw != 0 else 0)
    elif op == "e":
        mixer.enableTrackSlots(track, 1 if raw != 0 else 0)
    elif op == "r":
        mixer.revTrackPolarity(track, 1 if raw != 0 else 0)
    elif op == "w":
        mixer.swapTrackChannels(track, 1 if raw != 0 else 0)
    elif op in ("1", "2", "3"):
        band = int(op) - 1
        mixer.setEqGain(track, band, _clamp((raw - 6400.0) / 6400.0, -1.0, 1.0))
    elif op == "v":
        val = _clamp(raw / 16000.0, 0.0, 1.0)
        try:
            mixer.setTrackVolume(track, val, PICKUP_NONE)
        except TypeError:
            mixer.setTrackVolume(track, val)
    elif op == "p":
        try:
            general.processRECEvent(
                0x70000000 + (track << 22) + 0x1FC1,
                raw,
                midi.REC_UpdateValue | midi.REC_UpdateControl,
            )
        except RuntimeError:
            raise
        except Exception:
            val = _clamp((raw - 6400.0) / 6400.0, -1.0, 1.0)
            try:
                mixer.setTrackPan(track, val, PICKUP_NONE)
            except TypeError:
                mixer.setTrackPan(track, val)
    elif op == "s":
        try:
            general.processRECEvent(
                0x70000000 + (track << 22) + 0x1FC2,
                raw,
                midi.REC_UpdateValue | midi.REC_UpdateControl,
            )
        except RuntimeError:
            raise
        except Exception:
            val = _clamp((raw - 6400.0) / 6400.0, -1.0, 1.0)
            try:
                mixer.setTrackStereoSep(track, val, PICKUP_NONE)
            except TypeError:
                mixer.setTrackStereoSep(track, val)


def _apply_mixer_route(payload):
    parts = payload.split(",")
    if len(parts) < 3:
        return
    try:
        src = int(parts[0])
        dst = int(parts[1])
        on = int(parts[2]) != 0
        level_milli = int(parts[3]) if len(parts) > 3 else -1
    except ValueError:
        return
    mixer.setRouteTo(src, dst, on)
    mixer.afterRoutingChanged()
    if on and level_milli >= 0:
        mixer.setRouteToLevel(src, dst, _clamp(level_milli / 1000.0, 0.0, 1.0))


def _apply_pl_track(payload):
    if playlist is None:
        return
    parts = payload.split(",", 2)
    if len(parts) != 3:
        return
    op, tr_s, val_s = parts
    try:
        tr = int(tr_s)
    except ValueError:
        return
    if tr < 1:
        return
    if op == "n":
        playlist.setTrackName(tr, _pct_decode_utf8(val_s))
    elif op == "c":
        try:
            playlist.setTrackColor(tr, int(val_s, 16))
        except ValueError:
            return
    elif op == "m":
        try:
            want = int(val_s) != 0
        except ValueError:
            return
        if bool(playlist.isTrackMuted(tr)) != want:
            playlist.muteTrack(tr)
    elif op == "S":
        try:
            want = int(val_s) != 0
        except ValueError:
            return
        if bool(playlist.isTrackSolo(tr)) != want:
            playlist.soloTrack(tr)
    elif op == "L":
        try:
            want = int(val_s) != 0
        except ValueError:
            return
        if bool(playlist.isTrackMuteLock(tr)) != want:
            playlist.muteTrackLock(tr)


def _apply_channel(payload):
    parts = payload.split(",")
    if len(parts) < 3:
        return
    op = parts[0]
    try:
        ch = int(parts[1])
        raw = int(parts[2])
    except ValueError:
        return
    if op == "m":
        want_muted = 1 if raw == 0 else 0
        try:
            channels.muteChannel(ch, want_muted, GLOBAL)
        except TypeError:
            try:
                is_muted = bool(channels.isChannelMuted(ch, GLOBAL))
            except TypeError:
                is_muted = bool(channels.isChannelMuted(ch))
            if is_muted != bool(want_muted):
                channels.muteChannel(ch)
    elif op == "S":
        want_solo = 1 if raw != 0 else 0
        try:
            channels.soloChannel(ch, want_solo, GLOBAL)
        except TypeError:
            channels.soloChannel(ch, want_solo)
    elif op == "v":
        val = _clamp(raw / 12800.0, 0.0, 1.0)
        try:
            channels.setChannelVolume(ch, val, PICKUP_NONE, GLOBAL)
        except TypeError:
            channels.setChannelVolume(ch, val)
    elif op == "p":
        val = _clamp((raw - 6400.0) / 6400.0, -1.0, 1.0)
        try:
            channels.setChannelPan(ch, val, PICKUP_NONE, GLOBAL)
        except TypeError:
            channels.setChannelPan(ch, val)
    elif op == "t":
        val = _clamp(raw / 100.0, -1.0, 1.0)
        try:
            channels.setChannelPitch(ch, val, 0, PICKUP_NONE, GLOBAL)
        except TypeError:
            channels.setChannelPitch(ch, val)
    elif op == "r":
        try:
            channels.setTargetFxTrack(ch, raw, GLOBAL)
        except TypeError:
            channels.setTargetFxTrack(ch, raw)
    elif op == "g" and len(parts) >= 4:
        try:
            step = raw
            on = int(parts[3]) != 0
        except ValueError:
            return
        try:
            channels.setGridBit(ch, step, on, GLOBAL)
        except TypeError:
            channels.setGridBit(ch, step, on)


def _apply_plugin(payload):
    parts = payload.split(",")
    if len(parts) != 5:
        return
    try:
        rec_id = int(parts[0], 16)
        idx = int(parts[1])
        slot = int(parts[2])
        pidx = int(parts[3])
        raw = int(parts[4])
    except ValueError:
        return
    if 0 <= raw <= 65536:
        try:
            valid = plugins.isValid(idx, slot, GLOBAL)
        except TypeError:
            valid = plugins.isValid(idx, slot)
        if valid:
            val = _clamp(raw / 65536.0, 0.0, 1.0)
            try:
                plugins.setParamValue(val, pidx, idx, slot, PICKUP_NONE, GLOBAL)
                return
            except TypeError:
                plugins.setParamValue(val, pidx, idx, slot)
                return
            except RuntimeError:
                raise
            except Exception:
                pass
    general.processRECEvent(
        rec_id, raw, midi.REC_UpdateValue | midi.REC_UpdateControl
    )


def _apply_meta(payload):
    parts = payload.split(",", 3)
    if len(parts) != 4:
        return
    kind, idx_s, field, raw_val = parts
    try:
        idx = int(idx_s)
    except ValueError:
        return
    if field == "n":
        name = _pct_decode_utf8(raw_val)
        if kind == "m":
            mixer.setTrackName(idx, name)
        elif kind == "c":
            try:
                channels.setChannelName(idx, name, GLOBAL)
            except TypeError:
                channels.setChannelName(idx, name)
        elif kind == "p" and patterns is not None:
            patterns.setPatternName(idx, name)
    elif field == "c":
        try:
            col = int(raw_val, 16)
        except ValueError:
            return
        if kind == "m":
            mixer.setTrackColor(idx, col)
        elif kind == "c":
            try:
                channels.setChannelColor(idx, col, GLOBAL)
            except TypeError:
                channels.setChannelColor(idx, col)
        elif kind == "p" and patterns is not None:
            patterns.setPatternColor(idx, col)


def _apply_vst_scan():
    if plugins is None or channels is None or mixer is None:
        return
    names = []
    seen = set()
    try:
        cnt = int(channels.channelCount(GLOBAL))
    except Exception:
        cnt = 0
    for ch in range(cnt):
        try:
            if plugins.isValid(ch, -1, GLOBAL):
                pn = str(plugins.getPluginName(ch, -1, 0, GLOBAL) or "").strip()
                if pn and pn not in seen:
                    seen.add(pn)
                    names.append(pn)
        except Exception:
            pass
    try:
        mcnt = min(int(mixer.trackCount()), 128)
    except Exception:
        mcnt = 0
    for tr in range(mcnt):
        for sl in range(10):
            try:
                if mixer.isTrackPluginValid(tr, sl):
                    pn = str(plugins.getPluginName(tr, sl, 0, GLOBAL) or "").strip()
                    if pn and pn not in seen:
                        seen.add(pn)
                        names.append(pn)
            except Exception:
                pass
    # Send in <= 420 byte chunks: "<seq>/<total>|<pct1>,<pct2>,..."
    chunks = []
    cur = []
    cur_len = 0
    for nm in names:
        enc = _pct_encode_utf8(nm, 64)
        if not enc:
            continue
        add_len = len(enc) + (1 if cur else 0)
        if cur and cur_len + add_len > 400:
            chunks.append(",".join(cur))
            cur = [enc]
            cur_len = len(enc)
        else:
            cur.append(enc)
            cur_len += add_len
    if cur or not chunks:
        chunks.append(",".join(cur))
    total = len(chunks)
    for seq, body in enumerate(chunks):
        _send(MSG_VST_SCAN_RES, "%d/%d|%s" % (seq, total, body))


def _apply_jam_note_in(payload):
    if channels is None:
        return
    parts = payload.split(",")
    if len(parts) != 3:
        return
    try:
        ch = int(parts[0])
        note = int(parts[1])
        vel = int(parts[2])
    except ValueError:
        return
    if note < 0:
        # Release all active jam notes (for a specific channel if ch >= 0, else all)
        to_off = [k for k in list(_active_jam_notes.keys()) if ch < 0 or k[0] == ch]
        for c_idx, n_idx in to_off:
            _active_jam_notes.pop((c_idx, n_idx), None)
            try:
                channels.midiNoteOn(c_idx, n_idx, 0)
            except Exception:
                pass
        return
    if ch < 0 or note > 127:
        return
    vel = _clamp(vel, 0, 127)
    try:
        channels.midiNoteOn(ch, note, vel)
    except Exception:
        pass
    if vel > 0:
        _active_jam_notes[(ch, note)] = _now()
    else:
        _active_jam_notes.pop((ch, note), None)


def _sweep_stuck_jam_notes():
    if not _active_jam_notes or channels is None:
        return
    now = _now()
    stale = [k for k, ts in _active_jam_notes.items() if (now - ts) > 12.0]
    for c_idx, n_idx in stale:
        _active_jam_notes.pop((c_idx, n_idx), None)
        try:
            channels.midiNoteOn(c_idx, n_idx, 0)
        except Exception:
            pass


def _flush_jam_out():
    if not _acked:
        return
    with _q_lock:
        if not _jam_out_q:
            return
        batch = list(_jam_out_q)
        _jam_out_q.clear()
    ch = _last_chan_sel
    if ch < 0 and channels is not None:
        try:
            ch = int(channels.selectedChannel(1, 0, GLOBAL))
        except Exception:
            ch = 0
    if ch < 0:
        ch = 0
    for note, vel in batch:
        _send(MSG_JAM_NOTE_OUT, "%d,%d,%d" % (ch, note, vel))


_MUTATING_OPS = frozenset(
    (
        MSG_TRANSPORT_APPLY,
        MSG_TEMPO_APPLY,
        MSG_SNAP_APPLY,
        MSG_ZOOM_APPLY,
        MSG_MIXER_APPLY,
        MSG_MIXER_ROUTE,
        MSG_PL_TRACK_APPLY,
        MSG_CHAN_APPLY,
        MSG_PLUG_APPLY,
        MSG_META_APPLY,
    )
)


def _dispatch_item(msg_type, payload, arrived, ticks):
    global _acked, _force_poll, _dropped_expired, _err_count
    ttl = _ttl_for(msg_type)
    if ttl is not None and (_now() - arrived) > ttl:
        _dropped_expired += 1
        return

    if msg_type == MSG_HELLO_ACK:
        _acked = True
        if _force_poll:
            _poll_state(True)
        return
    if msg_type == MSG_HELLO_REQ:
        _send_hello()
        return
    if msg_type == MSG_PING:
        _acked = True
        _send(MSG_PONG, payload)
        _send_diag(force=True)
        return
    if msg_type == MSG_PARAM_LABEL_REQ:
        _apply_param_label_req(payload)
        return
    if msg_type == MSG_VST_SCAN_REQ:
        _apply_vst_scan()
        return
    if msg_type == MSG_HINT:
        if ui is not None:
            try:
                ui.setHintMsg(_pct_decode_utf8(payload))
            except Exception:
                pass
        return
    if msg_type == MSG_UI_HIGHLIGHT:
        try:
            _apply_ui_highlight(payload)
        except Exception:
            pass
        return
    if msg_type == MSG_JAM_NOTE_IN:
        try:
            _apply_jam_note_in(payload)
        except Exception:
            _err_count += 1
        return

    if msg_type in _MUTATING_OPS and not _safe_to_edit():
        if ticks < DEFER_MAX_TICKS:
            _enqueue_item(_deferred_ops, msg_type, payload, arrived, ticks + 1)
            return

    try:
        if msg_type == MSG_TRANSPORT_APPLY:
            _apply_transport(payload)
        elif msg_type == MSG_TEMPO_APPLY:
            _apply_tempo(payload)
        elif msg_type == MSG_NAV_JUMP:
            _apply_nav_jump(payload)
        elif msg_type == MSG_SNAP_APPLY:
            if ui is not None and hasattr(ui, "setSnapMode"):
                sm = _clamp(int(payload), 0, 14)
                ui.setSnapMode(sm)
                global _last_snap_mode
                _last_snap_mode = sm
        elif msg_type == MSG_ZOOM_APPLY:
            if ui is not None:
                parts = payload.split(",")
                if len(parts) >= 2:
                    hz = int(parts[0])
                    vz = int(parts[1])
                    if hz != 0 and hasattr(ui, "horZoom"):
                        ui.horZoom(hz)
                    if vz != 0 and hasattr(ui, "verZoom"):
                        ui.verZoom(vz)
        elif msg_type == MSG_MIXER_APPLY:
            _apply_mixer(payload)
        elif msg_type == MSG_MIXER_ROUTE:
            _apply_mixer_route(payload)
        elif msg_type == MSG_PL_TRACK_APPLY:
            _apply_pl_track(payload)
        elif msg_type == MSG_CHAN_APPLY:
            _apply_channel(payload)
        elif msg_type == MSG_PLUG_APPLY:
            _apply_plugin(payload)
        elif msg_type == MSG_META_APPLY:
            _apply_meta(payload)
    except RuntimeError as exc:
        if ticks < DEFER_MAX_TICKS and is_unsafe_guard(exc):
            _enqueue_item(_deferred_ops, msg_type, payload, arrived, ticks + 1)
            return
        _err_count += 1
    except Exception:
        _err_count += 1


def _serve_inbox():
    while True:
        with _q_lock:
            if not _inbox:
                break
            msg_type, payload, arrived, ticks, _ = _inbox.popleft()
        _dispatch_item(msg_type, payload, arrived, ticks)


def _retry_deferred():
    with _q_lock:
        n = len(_deferred_ops)
    for _ in range(n):
        with _q_lock:
            if not _deferred_ops:
                break
            msg_type, payload, arrived, ticks, _ = _deferred_ops.popleft()
        _dispatch_item(msg_type, payload, arrived, ticks)


def OnInit():
    global _acked, _idle_ticks, _force_poll
    _acked = False
    _idle_ticks = 0
    _force_poll = True
    with _q_lock:
        _inbox.clear()
        _deferred_ops.clear()
        _jam_out_q.clear()
    _active_jam_notes.clear()
    _reset_caches()
    _send_hello()


def OnDeInit():
    with _q_lock:
        _inbox.clear()
        _deferred_ops.clear()
        _jam_out_q.clear()
    _active_jam_notes.clear()


def OnProjectLoad(status):
    global _acked, _idle_ticks, _force_poll
    with _q_lock:
        _inbox.clear()
        _deferred_ops.clear()
        _jam_out_q.clear()
    _active_jam_notes.clear()
    _reset_caches()
    _send(MSG_PROJECT_LOAD, str(int(status)))
    if midi is not None and status == midi.PL_LoadOk:
        _acked = False
        _idle_ticks = 0
        _force_poll = True
        _send_hello()


def OnRefresh(flags):
    global _dirty_flags
    _dirty_flags |= int(flags)


def OnMidiMsg(event):
    # Queue hardware MIDI Note On / Note Off for Live Jam without consuming the event.
    status = event.status & 0xF0
    if status == 0x90 or status == 0x80:
        note = event.data1 & 0x7F
        vel = (event.data2 & 0x7F) if status == 0x90 else 0
        with _q_lock:
            if len(_jam_out_q) >= JAM_OUT_CAP:
                _jam_out_q.popleft()
            _jam_out_q.append((note, vel))


def OnIdle():
    global _idle_ticks
    _flush_jam_out()
    _retry_deferred()
    _serve_inbox()
    _sweep_stuck_jam_notes()
    if not _acked:
        _idle_ticks += 1
        if (_idle_ticks <= 200 and (_idle_ticks % 20 == 0)) or (
            _idle_ticks > 200 and (_idle_ticks % 100 == 0)
        ):
            _send_hello()
    else:
        _poll_state(_force_poll)


def OnSysEx(event):
    data = event.sysex
    if not data or len(data) < 8:
        return
    if data[:6] != MAGIC or data[-1] != 0xF7:
        return
    event.handled = True
    msg_type = data[6]
    payload = data[7:-1].decode("ascii", "ignore")
    _enqueue_item(_inbox, msg_type, payload, _now(), 0)
