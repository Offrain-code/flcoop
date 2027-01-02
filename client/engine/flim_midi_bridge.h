// In-process virtual MIDI device ("flcoop Bridge") for FL Studio's official Python MIDI Scripting API.
// Hooks winmm.dll's jmp-[rip+disp32] forwarding stubs so FL Studio sees an extra MIDI input/output port
// with zero external drivers, zero loopMIDI, and zero admin privileges.
//
// SysEx framing (7-bit clean):
//   F0 7D 46 4C 43 01 <msgType> <7-bit payload...> F7
#pragma once

#include <windows.h>
#include <stdint.h>

#define FLCOOP_BRIDGE_NAME_W    L"flcoop Bridge"
#define FLCOOP_BRIDGE_NAME_A    "flcoop Bridge"

#define FLCOOP_SYSEX_HELLO           0x01
#define FLCOOP_SYSEX_HELLO_ACK       0x02
#define FLCOOP_SYSEX_PING            0x03
#define FLCOOP_SYSEX_PONG            0x04
#define FLCOOP_SYSEX_HELLO_REQ       0x05
#define FLCOOP_SYSEX_PROJECT_LOAD    0x06
#define FLCOOP_SYSEX_DIAG_STATE      0x07
#define FLCOOP_SYSEX_FOCUS_INFO      0x08
#define FLCOOP_SYSEX_TRANSPORT_STATE 0x10
#define FLCOOP_SYSEX_TRANSPORT_APPLY 0x11
#define FLCOOP_SYSEX_TEMPO_APPLY     0x12
#define FLCOOP_SYSEX_NAV_JUMP        0x13
#define FLCOOP_SYSEX_PARAM_LABEL_REQ 0x15
#define FLCOOP_SYSEX_PARAM_LABEL_RES 0x16
#define FLCOOP_SYSEX_UI_HIGHLIGHT    0x17
#define FLCOOP_SYSEX_HINT            0x18
#define FLCOOP_SYSEX_SNAP_STATE      0x19
#define FLCOOP_SYSEX_SNAP_APPLY      0x1A
#define FLCOOP_SYSEX_ZOOM_APPLY      0x1B
#define FLCOOP_SYSEX_MIXER_APPLY     0x20
#define FLCOOP_SYSEX_MIXER_SEL       0x21
#define FLCOOP_SYSEX_MIXER_ROUTE     0x22
#define FLCOOP_SYSEX_PL_TRACK_APPLY  0x23
#define FLCOOP_SYSEX_CHAN_APPLY      0x30
#define FLCOOP_SYSEX_CHAN_SEL        0x31
#define FLCOOP_SYSEX_PLUG_APPLY      0x32
#define FLCOOP_SYSEX_META_APPLY      0x33
#define FLCOOP_SYSEX_VST_SCAN_REQ    0x34
#define FLCOOP_SYSEX_VST_SCAN_RES    0x35
#define FLCOOP_SYSEX_JAM_NOTE_OUT    0x40
#define FLCOOP_SYSEX_JAM_NOTE_IN     0x41

typedef void (*flcoop_bridge_log_t)(const char *line);
typedef void (*flcoop_bridge_transport_cb_t)(int playing, int loopMode, int songTicks);
typedef void (*flcoop_bridge_projload_cb_t)(int status);
typedef void (*flcoop_bridge_jam_cb_t)(int ch, int note, int vel);
typedef void (*flcoop_bridge_param_label_cb_t)(uint32_t recId, const char *nameUtf8, const char *valUtf8);

void flim_midi_bridge_set_logger(flcoop_bridge_log_t fn);
void flim_midi_bridge_set_transport_cb(flcoop_bridge_transport_cb_t fn);
void flim_midi_bridge_set_projload_cb(flcoop_bridge_projload_cb_t fn);
void flim_midi_bridge_set_jam_cb(flcoop_bridge_jam_cb_t fn);
void flim_midi_bridge_set_param_label_cb(flcoop_bridge_param_label_cb_t fn);

void flim_midi_bridge_install(void);
void flim_midi_bridge_start_tx_thread(void);
void flim_midi_bridge_shutdown(void);

int  flim_midi_bridge_is_ready(void);
int  flim_midi_bridge_hooks_installed(void);
int  flim_midi_bridge_hooks_total(void);
int  flim_midi_bridge_script_stale(void);
int  flim_midi_bridge_last_rtt_ms(void);
int  flim_midi_bridge_tx_dropped(void);
int  flim_midi_bridge_selected_mixer_track(void);
int  flim_midi_bridge_selected_channel(void);
int  flim_midi_bridge_snap_mode(void);
void flim_midi_bridge_selected_mixer_name(char *out, int cap);
void flim_midi_bridge_selected_channel_name(char *out, int cap);
void flim_midi_bridge_get_diag(char *out, int cap, int flMajor);

int  flim_midi_bridge_send_sysex_ex(unsigned char msgType, const char *payload, uint32_t coalesceKey);
int  flim_midi_bridge_send_sysex(unsigned char msgType, const char *payload);

int  flim_midi_bridge_apply_transport(int playing, int loopMode, int songTicks);
int  flim_midi_bridge_apply_tempo(int32_t bpmMilli);
int  flim_midi_bridge_jump_pattern(int pat);
int  flim_midi_bridge_focus_window(int wid);
int  flim_midi_bridge_focus_channel(int ch, int openEditor);
int  flim_midi_bridge_focus_mixer(int track, int slot);
int  flim_midi_bridge_scroll_playlist(int plTrack);
int  flim_midi_bridge_set_snap_mode(int mode);
int  flim_midi_bridge_zoom(int horDelta, int verDelta);
int  flim_midi_bridge_request_param_label(uint32_t recId, uint32_t rawVal);
int  flim_midi_bridge_hint(const char *utf8Msg);
int  flim_midi_bridge_apply_pl_track(char op, int track, const char *valStr);
int  flim_midi_bridge_jam_note(int ch, int note, int vel);
int  flim_midi_bridge_apply_mixer(char op, int track, int32_t rawVal);
int  flim_midi_bridge_apply_mixer_route(int src, int dst, int on, int32_t levelMilli);
int  flim_midi_bridge_apply_channel(char op, int ch, int32_t rawVal);
int  flim_midi_bridge_apply_plugin(uint32_t recId, int idx, int slot, int paramIdx, int32_t rawVal);
int  flim_midi_bridge_apply_meta_name(char kind, int idx, const char *utf8Name);
int  flim_midi_bridge_apply_meta_color(char kind, int idx, uint32_t color);
