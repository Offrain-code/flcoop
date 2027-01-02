// In-process virtual MIDI device ("flcoop Bridge") for FL Studio's official Python MIDI Scripting API.
// Hooks winmm.dll's jmp-[rip+disp32] forwarding stubs (the same atomic slot-swap pattern used by
// splash_hook_install) so FL Studio sees an extra MIDI input/output port with zero external drivers,
// zero loopMIDI, and zero admin privileges.
//
// SysEx framing (7-bit clean):
//   F0 7D 46 4C 43 01 <msgType> <7-bit payload...> F7
//   0x01 HELLO          (Script -> Engine)
//   0x02 HELLO_ACK      (Engine -> Script)
//   0x03 PING           (Engine -> Script)
//   0x04 PONG           (Script -> Engine)
//   0x05 HELLO_REQ      (Engine -> Script)
//   0x06 PROJECT_LOAD   (Script -> Engine)
//   0x07 DIAG_STATE     (Script -> Engine)
//   0x10 TRANSPORT_STATE / 0x11 TRANSPORT_APPLY / 0x12 TEMPO_APPLY / 0x13 NAV_JUMP
//   0x20 MIXER_APPLY     / 0x21 MIXER_SEL       / 0x22 MIXER_ROUTE
//   0x30 CHAN_APPLY      / 0x31 CHAN_SEL        / 0x32 PLUG_APPLY  / 0x33 META_APPLY
#include "flim_midi_bridge.h"
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include "flim_midi_script_gen.h"

#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "advapi32.lib")

#define FLCOOP_MIDI_IN_HANDLE   ((HMIDIIN)(uintptr_t)0x464C4349ULL)
#define FLCOOP_MIDI_OUT_HANDLE  ((HMIDIOUT)(uintptr_t)0x464C434FULL)

#define FLCOOP_HDR_Q_CAP        32
#define FLCOOP_TX_Q_CAP         64
#define FLCOOP_TX_MAX_BYTES     512

static flcoop_bridge_log_t            g_mbLog = NULL;
static flcoop_bridge_transport_cb_t   g_mbTransportCb = NULL;
static flcoop_bridge_projload_cb_t    g_mbProjLoadCb = NULL;
static flcoop_bridge_jam_cb_t         g_mbJamCb = NULL;
static flcoop_bridge_param_label_cb_t g_mbParamLabelCb = NULL;

static void mb_log(const char *fmt, ...) {
    if (!g_mbLog) return;
    char buf[384];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    g_mbLog(buf);
}

void flim_midi_bridge_set_logger(flcoop_bridge_log_t fn) {
    g_mbLog = fn;
}

void flim_midi_bridge_set_transport_cb(flcoop_bridge_transport_cb_t fn) {
    g_mbTransportCb = fn;
}

void flim_midi_bridge_set_projload_cb(flcoop_bridge_projload_cb_t fn) {
    g_mbProjLoadCb = fn;
}

void flim_midi_bridge_set_jam_cb(flcoop_bridge_jam_cb_t fn) {
    g_mbJamCb = fn;
}

void flim_midi_bridge_set_param_label_cb(flcoop_bridge_param_label_cb_t fn) {
    g_mbParamLabelCb = fn;
}

// WinMM function pointer types
typedef UINT     (WINAPI *pfn_midiInGetNumDevs)(void);
typedef MMRESULT (WINAPI *pfn_midiInGetDevCapsW)(UINT_PTR, LPMIDIINCAPSW, UINT);
typedef MMRESULT (WINAPI *pfn_midiInGetDevCapsA)(UINT_PTR, LPMIDIINCAPSA, UINT);
typedef MMRESULT (WINAPI *pfn_midiInOpen)(LPHMIDIIN, UINT, DWORD_PTR, DWORD_PTR, DWORD);
typedef MMRESULT (WINAPI *pfn_midiInClose)(HMIDIIN);
typedef MMRESULT (WINAPI *pfn_midiInStart)(HMIDIIN);
typedef MMRESULT (WINAPI *pfn_midiInStop)(HMIDIIN);
typedef MMRESULT (WINAPI *pfn_midiInReset)(HMIDIIN);
typedef MMRESULT (WINAPI *pfn_midiInPrepareHeader)(HMIDIIN, LPMIDIHDR, UINT);
typedef MMRESULT (WINAPI *pfn_midiInUnprepareHeader)(HMIDIIN, LPMIDIHDR, UINT);
typedef MMRESULT (WINAPI *pfn_midiInAddBuffer)(HMIDIIN, LPMIDIHDR, UINT);
typedef MMRESULT (WINAPI *pfn_midiInGetID)(HMIDIIN, LPUINT);
typedef MMRESULT (WINAPI *pfn_midiInMessage)(HMIDIIN, UINT, DWORD_PTR, DWORD_PTR);

typedef UINT     (WINAPI *pfn_midiOutGetNumDevs)(void);
typedef MMRESULT (WINAPI *pfn_midiOutGetDevCapsW)(UINT_PTR, LPMIDIOUTCAPSW, UINT);
typedef MMRESULT (WINAPI *pfn_midiOutGetDevCapsA)(UINT_PTR, LPMIDIOUTCAPSA, UINT);
typedef MMRESULT (WINAPI *pfn_midiOutOpen)(LPHMIDIOUT, UINT, DWORD_PTR, DWORD_PTR, DWORD);
typedef MMRESULT (WINAPI *pfn_midiOutClose)(HMIDIOUT);
typedef MMRESULT (WINAPI *pfn_midiOutShortMsg)(HMIDIOUT, DWORD);
typedef MMRESULT (WINAPI *pfn_midiOutLongMsg)(HMIDIOUT, LPMIDIHDR, UINT);
typedef MMRESULT (WINAPI *pfn_midiOutPrepareHeader)(HMIDIOUT, LPMIDIHDR, UINT);
typedef MMRESULT (WINAPI *pfn_midiOutUnprepareHeader)(HMIDIOUT, LPMIDIHDR, UINT);
typedef MMRESULT (WINAPI *pfn_midiOutReset)(HMIDIOUT);
typedef MMRESULT (WINAPI *pfn_midiOutGetID)(HMIDIOUT, LPUINT);
typedef MMRESULT (WINAPI *pfn_midiOutMessage)(HMIDIOUT, UINT, DWORD_PTR, DWORD_PTR);

static pfn_midiInGetNumDevs       g_real_midiInGetNumDevs       = NULL;
static pfn_midiInGetDevCapsW      g_real_midiInGetDevCapsW      = NULL;
static pfn_midiInGetDevCapsA      g_real_midiInGetDevCapsA      = NULL;
static pfn_midiInOpen             g_real_midiInOpen             = NULL;
static pfn_midiInClose            g_real_midiInClose            = NULL;
static pfn_midiInStart            g_real_midiInStart            = NULL;
static pfn_midiInStop             g_real_midiInStop             = NULL;
static pfn_midiInReset            g_real_midiInReset            = NULL;
static pfn_midiInPrepareHeader    g_real_midiInPrepareHeader    = NULL;
static pfn_midiInUnprepareHeader  g_real_midiInUnprepareHeader  = NULL;
static pfn_midiInAddBuffer        g_real_midiInAddBuffer        = NULL;
static pfn_midiInGetID            g_real_midiInGetID            = NULL;
static pfn_midiInMessage          g_real_midiInMessage          = NULL;

static pfn_midiOutGetNumDevs      g_real_midiOutGetNumDevs      = NULL;
static pfn_midiOutGetDevCapsW     g_real_midiOutGetDevCapsW     = NULL;
static pfn_midiOutGetDevCapsA     g_real_midiOutGetDevCapsA     = NULL;
static pfn_midiOutOpen            g_real_midiOutOpen            = NULL;
static pfn_midiOutClose           g_real_midiOutClose           = NULL;
static pfn_midiOutShortMsg        g_real_midiOutShortMsg        = NULL;
static pfn_midiOutLongMsg         g_real_midiOutLongMsg         = NULL;
static pfn_midiOutPrepareHeader   g_real_midiOutPrepareHeader   = NULL;
static pfn_midiOutUnprepareHeader g_real_midiOutUnprepareHeader = NULL;
static pfn_midiOutReset           g_real_midiOutReset           = NULL;
static pfn_midiOutGetID           g_real_midiOutGetID           = NULL;
static pfn_midiOutMessage         g_real_midiOutMessage         = NULL;

typedef struct {
    DWORD_PTR cb;
    DWORD_PTR inst;
    DWORD     flags;
    int       open;
} MbEndpoint;

typedef struct {
    unsigned char data[FLCOOP_TX_MAX_BYTES];
    DWORD         len;
    uint32_t      coalesceKey;
} MbTxMsg;

static CRITICAL_SECTION g_mbLock;
static volatile LONG    g_mbLockInit = 0;
static volatile LONG    g_mbHooksOk = 0;
static volatile LONG    g_mbHooksTotal = 0;
static HANDLE           g_mbTxEvt = NULL;
static volatile LONG    g_mbStop = 0;

static MbEndpoint g_mbIn  = {0};
static MbEndpoint g_mbOut = {0};
static int        g_mbInStarted = 0;
static volatile LONG g_mbInOpenedEver = 0;
static volatile LONG g_mbOutOpenedEver = 0;

static LPMIDIHDR  g_mbHdrQ[FLCOOP_HDR_Q_CAP];
static int        g_mbHdrHead = 0, g_mbHdrTail = 0, g_mbHdrCount = 0;

static MbTxMsg    g_mbTxQ[FLCOOP_TX_Q_CAP];
static int        g_mbTxHead = 0, g_mbTxTail = 0, g_mbTxCount = 0;

// Bridge handshake & live telemetry
static volatile LONG g_mbReady = 0;
static volatile LONG g_mbHelloCount = 0;
static volatile LONG g_mbPongCount = 0;
static volatile LONG g_mbScriptStale = 0;
static volatile LONG g_mbTxDropped = 0;
static volatile LONG g_mbTxCoalesced = 0;
static volatile LONG g_mbScriptDeferred = 0;
static volatile LONG g_mbScriptExpired = 0;
static volatile LONG g_mbScriptErrs = 0;
static volatile DWORD g_mbLastPingTick = 0;
static volatile DWORD g_mbLastRttMs = 0;
static volatile LONG g_mbSelectedMixerTrack = -1;
static volatile LONG g_mbSelectedChannel = -1;
static volatile LONG g_mbSnapMode = -1;
static char g_mbSelectedMixerName[128] = "";
static char g_mbSelectedChannelName[128] = "";
static char g_mbFlVer[64] = "";
static char g_mbScriptBuild[24] = "";

int flim_midi_bridge_is_ready(void) { return (int)g_mbReady; }
int flim_midi_bridge_hooks_installed(void) { return (int)g_mbHooksOk; }
int flim_midi_bridge_hooks_total(void) { return (int)g_mbHooksTotal; }
int flim_midi_bridge_script_stale(void) { return (int)g_mbScriptStale; }
int flim_midi_bridge_last_rtt_ms(void) { return (int)g_mbLastRttMs; }
int flim_midi_bridge_tx_dropped(void) { return (int)g_mbTxDropped; }
int flim_midi_bridge_selected_mixer_track(void) { return (int)g_mbSelectedMixerTrack; }
int flim_midi_bridge_selected_channel(void) { return (int)g_mbSelectedChannel; }
int flim_midi_bridge_snap_mode(void) { return (int)g_mbSnapMode; }

void flim_midi_bridge_shutdown(void) {
    InterlockedExchange(&g_mbStop, 1);
    if (g_mbTxEvt) SetEvent(g_mbTxEvt);
}

void flim_midi_bridge_selected_mixer_name(char *out, int cap) {
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!g_mbLockInit) return;
    EnterCriticalSection(&g_mbLock);
    strncpy_s(out, (size_t)cap, g_mbSelectedMixerName, _TRUNCATE);
    LeaveCriticalSection(&g_mbLock);
}

void flim_midi_bridge_selected_channel_name(char *out, int cap) {
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!g_mbLockInit) return;
    EnterCriticalSection(&g_mbLock);
    strncpy_s(out, (size_t)cap, g_mbSelectedChannelName, _TRUNCATE);
    LeaveCriticalSection(&g_mbLock);
}

static int mb_hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static void mb_pct_decode_utf8(const char *in, char *out, int cap) {
    if (!out || cap <= 0) return;
    int o = 0;
    if (!in) { out[0] = 0; return; }
    for (int i = 0; in[i] && o < cap - 1; i++) {
        if (in[i] == '%' && in[i + 1] && in[i + 2]) {
            int hi = mb_hex_val(in[i + 1]);
            int lo = mb_hex_val(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out[o++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        out[o++] = in[i];
    }
    out[o] = 0;
}

static void mb_pct_encode_utf8(const char *in, char *out, int cap) {
    static const char hex[] = "0123456789ABCDEF";
    if (!out || cap <= 0) return;
    int o = 0;
    if (!in) { out[0] = 0; return; }
    for (int i = 0; in[i]; i++) {
        unsigned char b = (unsigned char)in[i];
        int safe = (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || (b >= '0' && b <= '9') ||
                   b == '-' || b == '_' || b == '.' || b == '~' || b == '(' || b == ')' ||
                   b == '[' || b == ']' || b == '+' || b == ':' || b == '=' || b == '@' ||
                   b == '#' || b == '/' || b == ';' || b == '!' || b == '?';
        if (safe) {
            if (o + 1 >= cap) break;
            out[o++] = (char)b;
        } else {
            if (o + 3 >= cap) break;
            out[o++] = '%';
            out[o++] = hex[(b >> 4) & 0xF];
            out[o++] = hex[b & 0xF];
        }
    }
    out[o] = 0;
}

static int mb_reg_midi_output_enabled(int flMajor) {
    wchar_t keyPath[128], val[16];
    HKEY hKey = NULL;
    DWORD cb = sizeof(val), type = 0;
    if (flMajor <= 0) flMajor = 25;
    swprintf_s(keyPath, 128, L"Software\\Image-Line\\FL Studio %d\\General", flMajor);
    if (RegOpenKeyExW(HKEY_CURRENT_USER, keyPath, 0, KEY_READ, &hKey) != ERROR_SUCCESS)
        return -1;
    LONG rc = RegQueryValueExW(hKey, L"Enable MIDI output", NULL, &type, (LPBYTE)val, &cb);
    RegCloseKey(hKey);
    if (rc != ERROR_SUCCESS || type != REG_SZ || cb < sizeof(wchar_t)) return -1;
    val[(cb / sizeof(wchar_t)) - 1] = 0;
    return (_wtoi(val) != 0) ? 1 : 0;
}

void flim_midi_bridge_get_diag(char *out, int cap, int flMajor) {
    if (!out || cap <= 0) return;
    if (g_mbHooksOk < 20) {
        sprintf_s(out, (size_t)cap, "Hooks WinMM incompletos (%ld/%ld) - reinicie pelo flcoop.exe",
                  (long)g_mbHooksOk, (long)g_mbHooksTotal);
        return;
    }
    if (g_mbReady) {
        if (g_mbScriptStale) {
            sprintf_s(out, (size_t)cap,
                      "Script desatualizado em memoria - em MIDI Settings, desative e reative 'flcoop Bridge'");
            return;
        }
        sprintf_s(out, (size_t)cap, "Ponte oficial ativa (RTT %lu ms, deferred %ld, drops %ld)",
                  (unsigned long)g_mbLastRttMs, (long)g_mbScriptDeferred, (long)g_mbTxDropped);
        return;
    }
    int midiOut = mb_reg_midi_output_enabled(flMajor);
    if (midiOut == 0) {
        sprintf_s(out, (size_t)cap,
                  "MIDI output desativado no FL - ative Options > Enable MIDI output e reabra o FL");
        return;
    }
    if (!g_mbInOpenedEver) {
        sprintf_s(out, (size_t)cap,
                  "Porta 'flcoop Bridge' nao aberta pelo FL - verifique MIDI Settings (Enable)");
        return;
    }
    sprintf_s(out, (size_t)cap,
              "Aguardando HELLO do script (se ha dialogo aberto no FL, feche-o)");
}

static void mb_invoke_in_cb(const MbEndpoint *ep, UINT fnMsg, UINT wndMsg, DWORD_PTR p1, DWORD_PTR p2) {
    if (!ep->open) return;
    switch (ep->flags & CALLBACK_TYPEMASK) {
    case CALLBACK_FUNCTION:
        if (ep->cb) ((void (CALLBACK *)(HMIDIIN, UINT, DWORD_PTR, DWORD_PTR, DWORD_PTR))ep->cb)(
            FLCOOP_MIDI_IN_HANDLE, fnMsg, ep->inst, p1, p2);
        break;
    case CALLBACK_WINDOW:
        if (ep->cb) PostMessageW((HWND)ep->cb, wndMsg, (WPARAM)FLCOOP_MIDI_IN_HANDLE, (LPARAM)p1);
        break;
    case CALLBACK_THREAD:
        if (ep->cb) PostThreadMessageW((DWORD)ep->cb, wndMsg, (WPARAM)FLCOOP_MIDI_IN_HANDLE, (LPARAM)p1);
        break;
    case CALLBACK_EVENT:
        if (ep->cb) SetEvent((HANDLE)ep->cb);
        break;
    default:
        break;
    }
}

static void mb_invoke_out_cb(const MbEndpoint *ep, UINT fnMsg, UINT wndMsg, DWORD_PTR p1, DWORD_PTR p2) {
    if (!ep->open) return;
    switch (ep->flags & CALLBACK_TYPEMASK) {
    case CALLBACK_FUNCTION:
        if (ep->cb) ((void (CALLBACK *)(HMIDIOUT, UINT, DWORD_PTR, DWORD_PTR, DWORD_PTR))ep->cb)(
            FLCOOP_MIDI_OUT_HANDLE, fnMsg, ep->inst, p1, p2);
        break;
    case CALLBACK_WINDOW:
        if (ep->cb) PostMessageW((HWND)ep->cb, wndMsg, (WPARAM)FLCOOP_MIDI_OUT_HANDLE, (LPARAM)p1);
        break;
    case CALLBACK_THREAD:
        if (ep->cb) PostThreadMessageW((DWORD)ep->cb, wndMsg, (WPARAM)FLCOOP_MIDI_OUT_HANDLE, (LPARAM)p1);
        break;
    case CALLBACK_EVENT:
        if (ep->cb) SetEvent((HANDLE)ep->cb);
        break;
    default:
        break;
    }
}

int flim_midi_bridge_send_sysex_ex(unsigned char msgType, const char *payload, uint32_t coalesceKey) {
    if (!g_mbLockInit) return 0;
    size_t plen = payload ? strlen(payload) : 0;
    size_t total = 8 + plen; // F0 7D 46 4C 43 01 <type> <payload> F7
    if (total > FLCOOP_TX_MAX_BYTES) {
        InterlockedIncrement(&g_mbTxDropped);
        return 0;
    }

    EnterCriticalSection(&g_mbLock);
    MbTxMsg *target = NULL;
    if (coalesceKey != 0 && g_mbTxCount > 0) {
        for (int i = 0; i < g_mbTxCount; i++) {
            int idx = (g_mbTxHead + i) % FLCOOP_TX_Q_CAP;
            if (g_mbTxQ[idx].coalesceKey == coalesceKey) {
                target = &g_mbTxQ[idx];
                InterlockedIncrement(&g_mbTxCoalesced);
                break;
            }
        }
    }
    if (!target) {
        if (g_mbTxCount >= FLCOOP_TX_Q_CAP) {
            LeaveCriticalSection(&g_mbLock);
            InterlockedIncrement(&g_mbTxDropped);
            return 0;
        }
        target = &g_mbTxQ[g_mbTxTail];
        g_mbTxTail = (g_mbTxTail + 1) % FLCOOP_TX_Q_CAP;
        g_mbTxCount++;
    }
    target->data[0] = 0xF0;
    target->data[1] = 0x7D;
    target->data[2] = 0x46; // 'F'
    target->data[3] = 0x4C; // 'L'
    target->data[4] = 0x43; // 'C'
    target->data[5] = 0x01; // proto v1
    target->data[6] = (unsigned char)(msgType & 0x7F);
    for (size_t i = 0; i < plen; i++)
        target->data[7 + i] = (unsigned char)(payload[i] & 0x7F);
    target->data[7 + plen] = 0xF7;
    target->len = (DWORD)total;
    target->coalesceKey = coalesceKey;
    LeaveCriticalSection(&g_mbLock);

    if (g_mbTxEvt) SetEvent(g_mbTxEvt);
    return 1;
}

int flim_midi_bridge_send_sysex(unsigned char msgType, const char *payload) {
    return flim_midi_bridge_send_sysex_ex(msgType, payload, 0);
}

static DWORD WINAPI mb_tx_thread(LPVOID unused) {
    (void)unused;
    DWORD lastHelloReqTick = 0;
    while (!g_mbStop) {
        if (g_mbTxEvt) WaitForSingleObject(g_mbTxEvt, 250);
        else Sleep(50);
        if (g_mbStop) break;

        // Pull-style HELLO fallback if FL finished OnInit before the port settled.
        if (!g_mbReady && g_mbIn.open && g_mbInStarted) {
            DWORD now = GetTickCount();
            if (lastHelloReqTick == 0 || (now - lastHelloReqTick) >= 2500) {
                lastHelloReqTick = now;
                flim_midi_bridge_send_sysex_ex(FLCOOP_SYSEX_HELLO_REQ, "1", 0x05000001u);
            }
        }

        for (;;) {
            LPMIDIHDR hdr = NULL;
            MbTxMsg msg;
            MbEndpoint ep;
            DWORD ts = 0;

            EnterCriticalSection(&g_mbLock);
            if (!g_mbIn.open || !g_mbInStarted || g_mbHdrCount == 0 || g_mbTxCount == 0) {
                LeaveCriticalSection(&g_mbLock);
                break;
            }
            hdr = g_mbHdrQ[g_mbHdrHead];
            g_mbHdrHead = (g_mbHdrHead + 1) % FLCOOP_HDR_Q_CAP;
            g_mbHdrCount--;

            msg = g_mbTxQ[g_mbTxHead];
            g_mbTxHead = (g_mbTxHead + 1) % FLCOOP_TX_Q_CAP;
            g_mbTxCount--;

            ep = g_mbIn;
            ts = GetTickCount();
            LeaveCriticalSection(&g_mbLock);

            if (hdr && hdr->lpData && hdr->dwBufferLength >= msg.len) {
                memcpy(hdr->lpData, msg.data, msg.len);
                hdr->dwBytesRecorded = msg.len;
            } else if (hdr) {
                hdr->dwBytesRecorded = 0;
            }
            if (hdr) {
                hdr->dwFlags = (hdr->dwFlags & ~MHDR_INQUEUE) | MHDR_DONE;
                mb_invoke_in_cb(&ep, MIM_LONGDATA, MM_MIM_LONGDATA, (DWORD_PTR)hdr, (DWORD_PTR)ts);
            }
        }
    }
    return 0;
}

static void mb_parse_kv(const char *payload, const char *key, char *out, int cap) {
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!payload || !key) return;
    size_t klen = strlen(key);
    const char *p = payload;
    while (*p) {
        const char *semi = strchr(p, ';');
        size_t segLen = semi ? (size_t)(semi - p) : strlen(p);
        if (segLen > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            size_t vlen = segLen - klen - 1;
            if ((int)vlen >= cap) vlen = (size_t)(cap - 1);
            memcpy(out, p + klen + 1, vlen);
            out[vlen] = 0;
            return;
        }
        if (!semi) break;
        p = semi + 1;
    }
}

static void mb_handle_rx_sysex(const unsigned char *buf, DWORD len) {
    if (!buf || len < 8) return;
    if (buf[0] != 0xF0 || buf[1] != 0x7D || buf[2] != 0x46 || buf[3] != 0x4C || buf[4] != 0x43 || buf[5] != 0x01)
        return;
    if (buf[len - 1] != 0xF7) return;

    unsigned char msgType = buf[6];
    char payload[512];
    DWORD plen = len - 8;
    if (plen >= sizeof(payload)) plen = sizeof(payload) - 1;
    memcpy(payload, buf + 7, plen);
    payload[plen] = 0;

    if (msgType == FLCOOP_SYSEX_HELLO) {
        char verBuf[64], buildBuf[24], apiBuf[16], ppqBuf[16];
        mb_parse_kv(payload, "fl", verBuf, sizeof(verBuf));
        mb_parse_kv(payload, "b", buildBuf, sizeof(buildBuf));
        mb_parse_kv(payload, "api", apiBuf, sizeof(apiBuf));
        mb_parse_kv(payload, "ppq", ppqBuf, sizeof(ppqBuf));

        int stale = (buildBuf[0] == 0 || strcmp(buildBuf, FLCOOP_MIDI_SCRIPT_BUILD) != 0) ? 1 : 0;
        EnterCriticalSection(&g_mbLock);
        if (verBuf[0]) strncpy_s(g_mbFlVer, sizeof(g_mbFlVer), verBuf, _TRUNCATE);
        strncpy_s(g_mbScriptBuild, sizeof(g_mbScriptBuild), buildBuf, _TRUNCATE);
        LeaveCriticalSection(&g_mbLock);

        InterlockedExchange(&g_mbScriptStale, stale);
        LONG hcnt = InterlockedIncrement(&g_mbHelloCount);
        InterlockedExchange(&g_mbReady, 1);

        mb_log("MIDI_BRIDGE: HELLO #%ld (%s)%s", hcnt, payload,
               stale ? " [STALE SCRIPT: expected " FLCOOP_MIDI_SCRIPT_BUILD "]" : "");
        flim_midi_bridge_send_sysex(FLCOOP_SYSEX_HELLO_ACK, "v=1;ok=1");
        g_mbLastPingTick = GetTickCount();
        flim_midi_bridge_send_sysex(FLCOOP_SYSEX_PING, "1");
    } else if (msgType == FLCOOP_SYSEX_PONG) {
        DWORD rtt = GetTickCount() - g_mbLastPingTick;
        g_mbLastRttMs = rtt;
        LONG cnt = InterlockedIncrement(&g_mbPongCount);
        InterlockedExchange(&g_mbReady, 1);
        mb_log("MIDI_BRIDGE: PONG #%ld seq=%s (RTT=%lums) - official Python API bridge active!", cnt, payload, rtt);
    } else if (msgType == FLCOOP_SYSEX_PROJECT_LOAD) {
        int st = -1;
        if (sscanf_s(payload, "%d", &st) == 1) {
            InterlockedExchange(&g_mbSelectedMixerTrack, -1);
            InterlockedExchange(&g_mbSelectedChannel, -1);
            EnterCriticalSection(&g_mbLock);
            g_mbSelectedMixerName[0] = 0;
            g_mbSelectedChannelName[0] = 0;
            LeaveCriticalSection(&g_mbLock);
            mb_log("MIDI_BRIDGE: OnProjectLoad status=%d", st);
            flcoop_bridge_projload_cb_t cb = g_mbProjLoadCb;
            if (cb) cb(st);
        }
    } else if (msgType == FLCOOP_SYSEX_DIAG_STATE) {
        int def = 0, exp = 0, err = 0, chg = -1, upos = -1, ucnt = -1, ulast = -1;
        if (sscanf_s(payload, "%d,%d,%d,%d,%d,%d,%d", &def, &exp, &err, &chg, &upos, &ucnt, &ulast) >= 4) {
            InterlockedExchange(&g_mbScriptDeferred, def);
            InterlockedExchange(&g_mbScriptExpired, exp);
            InterlockedExchange(&g_mbScriptErrs, err);
        }
    } else if (msgType == FLCOOP_SYSEX_TRANSPORT_STATE) {
        int playing = 0, mode = -1, ticks = -1;
        if (sscanf_s(payload, "%d,%d,%d", &playing, &mode, &ticks) >= 1) {
            flcoop_bridge_transport_cb_t cb = g_mbTransportCb;
            if (cb) cb(playing ? 1 : 0, mode, ticks);
        }
    } else if (msgType == FLCOOP_SYSEX_SNAP_STATE) {
        int sm = -1;
        if (sscanf_s(payload, "%d", &sm) == 1 && sm >= 0 && sm <= 32) {
            LONG prev = InterlockedExchange(&g_mbSnapMode, sm);
            if (prev != sm) mb_log("MIDI_BRIDGE: global snap mode=%d", sm);
        }
    } else if (msgType == FLCOOP_SYSEX_MIXER_SEL) {
        int tr = -1;
        if (sscanf_s(payload, "%d", &tr) == 1 && tr >= 0) {
            InterlockedExchange(&g_mbSelectedMixerTrack, tr);
            const char *sep = strchr(payload, '|');
            EnterCriticalSection(&g_mbLock);
            if (sep) mb_pct_decode_utf8(sep + 1, g_mbSelectedMixerName, sizeof(g_mbSelectedMixerName));
            else g_mbSelectedMixerName[0] = 0;
            LeaveCriticalSection(&g_mbLock);
        }
    } else if (msgType == FLCOOP_SYSEX_CHAN_SEL) {
        int ch = -1;
        if (sscanf_s(payload, "%d", &ch) == 1 && ch >= 0) {
            InterlockedExchange(&g_mbSelectedChannel, ch);
            const char *sep = strchr(payload, '|');
            EnterCriticalSection(&g_mbLock);
            if (sep) mb_pct_decode_utf8(sep + 1, g_mbSelectedChannelName, sizeof(g_mbSelectedChannelName));
            else g_mbSelectedChannelName[0] = 0;
            LeaveCriticalSection(&g_mbLock);
        }
    } else if (msgType == FLCOOP_SYSEX_PARAM_LABEL_RES) {
        const char *p1 = strchr(payload, '|');
        const char *p2 = p1 ? strchr(p1 + 1, '|') : NULL;
        if (p1 && p2) {
            uint32_t recId = (uint32_t)strtoul(payload, NULL, 16);
            char encN[160] = "", decN[128] = "", decV[96] = "";
            size_t ln = (size_t)(p2 - (p1 + 1));
            if (ln >= sizeof(encN)) ln = sizeof(encN) - 1;
            memcpy(encN, p1 + 1, ln); encN[ln] = 0;
            mb_pct_decode_utf8(encN, decN, sizeof(decN));
            mb_pct_decode_utf8(p2 + 1, decV, sizeof(decV));
            flcoop_bridge_param_label_cb_t cb = g_mbParamLabelCb;
            if (cb) cb(recId, decN, decV);
        }
    } else if (msgType == FLCOOP_SYSEX_JAM_NOTE_OUT) {
        int ch = 0, note = -1, vel = 0;
        if (sscanf_s(payload, "%d,%d,%d", &ch, &note, &vel) == 3 && note >= 0 && note <= 127) {
            flcoop_bridge_jam_cb_t cb = g_mbJamCb;
            if (cb) cb(ch, note, vel);
        }
    }
}

int flim_midi_bridge_apply_transport(int playing, int loopMode, int songTicks) {
    if (!g_mbReady) return 0;
    char buf[64];
    sprintf_s(buf, sizeof(buf), "%d,%d,%d", playing ? 1 : 0, loopMode, songTicks);
    return flim_midi_bridge_send_sysex_ex(FLCOOP_SYSEX_TRANSPORT_APPLY, buf, 0x11000001u);
}

int flim_midi_bridge_apply_tempo(int32_t bpmMilli) {
    if (!g_mbReady || bpmMilli < 10000 || bpmMilli > 999000) return 0;
    char buf[32];
    sprintf_s(buf, sizeof(buf), "%d", (int)bpmMilli);
    return flim_midi_bridge_send_sysex_ex(FLCOOP_SYSEX_TEMPO_APPLY, buf, 0x12000001u);
}

int flim_midi_bridge_jump_pattern(int pat) {
    if (!g_mbReady || pat < 1) return 0;
    char buf[32];
    sprintf_s(buf, sizeof(buf), "p,%d", pat);
    return flim_midi_bridge_send_sysex_ex(FLCOOP_SYSEX_NAV_JUMP, buf, 0x13000001u);
}

int flim_midi_bridge_focus_window(int wid) {
    if (!g_mbReady || wid < 0) return 0;
    char buf[32];
    sprintf_s(buf, sizeof(buf), "w,%d", wid);
    return flim_midi_bridge_send_sysex_ex(FLCOOP_SYSEX_NAV_JUMP, buf, 0x13000002u);
}

int flim_midi_bridge_focus_channel(int ch, int openEditor) {
    if (!g_mbReady || ch < 0) return 0;
    char buf[32];
    sprintf_s(buf, sizeof(buf), "c,%d,%d", ch, openEditor ? 1 : 0);
    return flim_midi_bridge_send_sysex_ex(FLCOOP_SYSEX_NAV_JUMP, buf, 0x13000003u);
}

int flim_midi_bridge_focus_mixer(int track, int slot) {
    if (!g_mbReady || track < 0) return 0;
    char buf[32];
    sprintf_s(buf, sizeof(buf), "m,%d,%d", track, slot);
    return flim_midi_bridge_send_sysex_ex(FLCOOP_SYSEX_NAV_JUMP, buf, 0x13000004u);
}

int flim_midi_bridge_scroll_playlist(int plTrack) {
    if (!g_mbReady || plTrack < 1) return 0;
    char buf[32];
    sprintf_s(buf, sizeof(buf), "s,%d", plTrack);
    return flim_midi_bridge_send_sysex_ex(FLCOOP_SYSEX_NAV_JUMP, buf, 0x13000005u);
}

int flim_midi_bridge_set_snap_mode(int mode) {
    if (!g_mbReady || mode < 0 || mode > 32) return 0;
    char buf[16];
    sprintf_s(buf, sizeof(buf), "%d", mode);
    InterlockedExchange(&g_mbSnapMode, mode);
    return flim_midi_bridge_send_sysex_ex(FLCOOP_SYSEX_SNAP_APPLY, buf, 0x1A000001u);
}

int flim_midi_bridge_zoom(int horDelta, int verDelta) {
    if (!g_mbReady || (horDelta == 0 && verDelta == 0)) return 0;
    if (horDelta > 8) horDelta = 8; if (horDelta < -8) horDelta = -8;
    if (verDelta > 8) verDelta = 8; if (verDelta < -8) verDelta = -8;
    char buf[32];
    sprintf_s(buf, sizeof(buf), "%d,%d", horDelta, verDelta);
    return flim_midi_bridge_send_sysex_ex(FLCOOP_SYSEX_ZOOM_APPLY, buf, 0x1B000001u);
}

int flim_midi_bridge_request_param_label(uint32_t recId, uint32_t rawVal) {
    if (!g_mbReady) return 0;
    char buf[48];
    sprintf_s(buf, sizeof(buf), "%x,%u", recId, rawVal);
    return flim_midi_bridge_send_sysex_ex(FLCOOP_SYSEX_PARAM_LABEL_REQ, buf, 0x15000000u | (recId & 0xFFFFFFu));
}

int flim_midi_bridge_hint(const char *utf8Msg) {
    if (!g_mbReady || !utf8Msg) return 0;
    char enc[240];
    mb_pct_encode_utf8(utf8Msg, enc, sizeof(enc));
    return flim_midi_bridge_send_sysex_ex(FLCOOP_SYSEX_HINT, enc, 0x18000001u);
}

int flim_midi_bridge_apply_pl_track(char op, int track, const char *valStr) {
    if (!g_mbReady || track < 1 || !valStr) return 0;
    char enc[220], buf[280];
    if (op == 'n') {
        mb_pct_encode_utf8(valStr, enc, sizeof(enc));
        sprintf_s(buf, sizeof(buf), "n,%d,%s", track, enc);
    } else {
        sprintf_s(buf, sizeof(buf), "%c,%d,%s", op, track, valStr);
    }
    uint32_t key = 0x23000000u | (((uint32_t)(unsigned char)op) << 16) | ((uint32_t)track & 0xFFFFu);
    return flim_midi_bridge_send_sysex_ex(FLCOOP_SYSEX_PL_TRACK_APPLY, buf, key);
}

int flim_midi_bridge_jam_note(int ch, int note, int vel) {
    if (!g_mbReady) return 0;
    char buf[32];
    sprintf_s(buf, sizeof(buf), "%d,%d,%d", ch, note, vel);
    return flim_midi_bridge_send_sysex(FLCOOP_SYSEX_JAM_NOTE_IN, buf);
}

int flim_midi_bridge_apply_mixer(char op, int track, int32_t rawVal) {
    if (!g_mbReady || track < 0) return 0;
    char buf[64];
    uint32_t key = 0x20000000u | (((uint32_t)(unsigned char)op) << 16) | ((uint32_t)track & 0xFFFFu);
    sprintf_s(buf, sizeof(buf), "%c,%d,%d", op, track, (int)rawVal);
    return flim_midi_bridge_send_sysex_ex(FLCOOP_SYSEX_MIXER_APPLY, buf, key);
}

int flim_midi_bridge_apply_mixer_route(int src, int dst, int on, int32_t levelMilli) {
    if (!g_mbReady || src < 0 || dst < 0) return 0;
    char buf[64];
    uint32_t key = 0x22000000u | (((uint32_t)src & 0xFFu) << 8) | ((uint32_t)dst & 0xFFu);
    sprintf_s(buf, sizeof(buf), "%d,%d,%d,%d", src, dst, on ? 1 : 0, (int)levelMilli);
    return flim_midi_bridge_send_sysex_ex(FLCOOP_SYSEX_MIXER_ROUTE, buf, key);
}

int flim_midi_bridge_apply_channel(char op, int ch, int32_t rawVal) {
    if (!g_mbReady || ch < 0) return 0;
    char buf[64];
    uint32_t key = 0x30000000u | (((uint32_t)(unsigned char)op) << 16) | ((uint32_t)ch & 0xFFFFu);
    sprintf_s(buf, sizeof(buf), "%c,%d,%d", op, ch, (int)rawVal);
    return flim_midi_bridge_send_sysex_ex(FLCOOP_SYSEX_CHAN_APPLY, buf, key);
}

int flim_midi_bridge_apply_plugin(uint32_t recId, int idx, int slot, int paramIdx, int32_t rawVal) {
    if (!g_mbReady || idx < 0 || paramIdx < 0) return 0;
    char buf[96];
    uint32_t key = 0x32000000u | (((uint32_t)idx & 0xFFu) << 16) | (((uint32_t)(slot + 1) & 0xFu) << 12) | ((uint32_t)paramIdx & 0xFFFu);
    sprintf_s(buf, sizeof(buf), "%x,%d,%d,%d,%d", recId, idx, slot, paramIdx, (int)rawVal);
    return flim_midi_bridge_send_sysex_ex(FLCOOP_SYSEX_PLUG_APPLY, buf, key);
}

int flim_midi_bridge_apply_meta_name(char kind, int idx, const char *utf8Name) {
    if (!g_mbReady || idx < 0 || !utf8Name) return 0;
    char enc[240], buf[300];
    mb_pct_encode_utf8(utf8Name, enc, sizeof(enc));
    uint32_t key = 0x33000000u | (((uint32_t)(unsigned char)kind) << 16) | ((uint32_t)idx & 0x7FFFu);
    sprintf_s(buf, sizeof(buf), "%c,%d,n,%s", kind, idx, enc);
    return flim_midi_bridge_send_sysex_ex(FLCOOP_SYSEX_META_APPLY, buf, key);
}

int flim_midi_bridge_apply_meta_color(char kind, int idx, uint32_t color) {
    if (!g_mbReady || idx < 0) return 0;
    char buf[64];
    uint32_t key = 0x33008000u | (((uint32_t)(unsigned char)kind) << 16) | ((uint32_t)idx & 0x7FFFu);
    sprintf_s(buf, sizeof(buf), "%c,%d,c,%06x", kind, idx, color & 0xFFFFFFu);
    return flim_midi_bridge_send_sysex_ex(FLCOOP_SYSEX_META_APPLY, buf, key);
}

// ---------------- MIDI IN hooks ----------------
static UINT WINAPI hook_midiInGetNumDevs(void) {
    return g_real_midiInGetNumDevs() + (g_mbHooksOk >= 20 ? 1 : 0);
}

static MMRESULT WINAPI hook_midiInGetDevCapsW(UINT_PTR uDeviceID, LPMIDIINCAPSW pmic, UINT cbmic) {
    UINT realN = g_real_midiInGetNumDevs();
    if (uDeviceID == (UINT_PTR)FLCOOP_MIDI_IN_HANDLE || (g_mbHooksOk >= 20 && uDeviceID == (UINT_PTR)realN)) {
        if (!pmic || cbmic < sizeof(MIDIINCAPSW)) return MMSYSERR_INVALPARAM;
        ZeroMemory(pmic, sizeof(MIDIINCAPSW));
        pmic->wMid = 0xFFFF;
        pmic->wPid = 0xFFFF;
        pmic->vDriverVersion = 0x0100;
        wcscpy_s(pmic->szPname, MAXPNAMELEN, FLCOOP_BRIDGE_NAME_W);
        return MMSYSERR_NOERROR;
    }
    return g_real_midiInGetDevCapsW(uDeviceID, pmic, cbmic);
}

static MMRESULT WINAPI hook_midiInGetDevCapsA(UINT_PTR uDeviceID, LPMIDIINCAPSA pmic, UINT cbmic) {
    UINT realN = g_real_midiInGetNumDevs();
    if (uDeviceID == (UINT_PTR)FLCOOP_MIDI_IN_HANDLE || (g_mbHooksOk >= 20 && uDeviceID == (UINT_PTR)realN)) {
        if (!pmic || cbmic < sizeof(MIDIINCAPSA)) return MMSYSERR_INVALPARAM;
        ZeroMemory(pmic, sizeof(MIDIINCAPSA));
        pmic->wMid = 0xFFFF;
        pmic->wPid = 0xFFFF;
        pmic->vDriverVersion = 0x0100;
        strcpy_s(pmic->szPname, MAXPNAMELEN, FLCOOP_BRIDGE_NAME_A);
        return MMSYSERR_NOERROR;
    }
    return g_real_midiInGetDevCapsA(uDeviceID, pmic, cbmic);
}

#define MB_REAL_IN_MAX 64
typedef struct {
    int       used;
    HMIDIIN   hmi;
    DWORD_PTR cb;
    DWORD_PTR inst;
} MbRealIn;
static MbRealIn g_mbRealIn[MB_REAL_IN_MAX];

static void CALLBACK mb_real_midi_in_cb(HMIDIIN hmi, UINT wMsg, DWORD_PTR dwInstance, DWORD_PTR dwParam1, DWORD_PTR dwParam2) {
    DWORD_PTR realCb = 0, realInst = 0;
    int slot = (int)dwInstance;
    if (g_mbLockInit) {
        EnterCriticalSection(&g_mbLock);
        if (slot >= 0 && slot < MB_REAL_IN_MAX && g_mbRealIn[slot].used) {
            realCb = g_mbRealIn[slot].cb;
            realInst = g_mbRealIn[slot].inst;
        } else {
            for (int i = 0; i < MB_REAL_IN_MAX; i++) {
                if (g_mbRealIn[i].used && g_mbRealIn[i].hmi == hmi) {
                    realCb = g_mbRealIn[i].cb;
                    realInst = g_mbRealIn[i].inst;
                    break;
                }
            }
        }
        LeaveCriticalSection(&g_mbLock);
    }
    if (wMsg == MIM_DATA && g_mbJamCb && g_mbReady) {
        unsigned char st = (unsigned char)(dwParam1 & 0xF0u);
        if (st == 0x90u || st == 0x80u) {
            int note = (int)((dwParam1 >> 8) & 0x7Fu);
            int vel  = (st == 0x90u) ? (int)((dwParam1 >> 16) & 0x7Fu) : 0;
            int ch   = (int)g_mbSelectedChannel;
            if (ch < 0) ch = 0;
            g_mbJamCb(ch, note, vel);
        }
    }
    if (realCb) {
        ((void (CALLBACK *)(HMIDIIN, UINT, DWORD_PTR, DWORD_PTR, DWORD_PTR))realCb)(hmi, wMsg, realInst, dwParam1, dwParam2);
    }
}

static MMRESULT WINAPI hook_midiInOpen(LPHMIDIIN lphmi, UINT uDeviceID, DWORD_PTR dwCallback, DWORD_PTR dwInstance, DWORD fdwOpen) {
    UINT realN = g_real_midiInGetNumDevs();
    if (g_mbHooksOk >= 20 && uDeviceID == realN) {
        if (!lphmi) return MMSYSERR_INVALPARAM;
        MbEndpoint ep;
        EnterCriticalSection(&g_mbLock);
        g_mbIn.cb = dwCallback;
        g_mbIn.inst = dwInstance;
        g_mbIn.flags = fdwOpen;
        g_mbIn.open = 1;
        g_mbInStarted = 0;
        g_mbHdrHead = g_mbHdrTail = g_mbHdrCount = 0;
        ep = g_mbIn;
        LeaveCriticalSection(&g_mbLock);
        InterlockedExchange(&g_mbInOpenedEver, 1);
        *lphmi = FLCOOP_MIDI_IN_HANDLE;
        mb_log("MIDI_BRIDGE: midiInOpen(flcoop Bridge) flags=0x%lx", (unsigned long)fdwOpen);
        mb_invoke_in_cb(&ep, MIM_OPEN, MM_MIM_OPEN, 0, 0);
        return MMSYSERR_NOERROR;
    }
    // Passively tap real hardware MIDI input callbacks (CALLBACK_FUNCTION) for Live Jam.
    if ((fdwOpen & CALLBACK_TYPEMASK) == CALLBACK_FUNCTION && dwCallback != 0) {
        int slot = -1;
        EnterCriticalSection(&g_mbLock);
        for (int i = 0; i < MB_REAL_IN_MAX; i++) {
            if (!g_mbRealIn[i].used) {
                slot = i;
                g_mbRealIn[i].used = 1;
                g_mbRealIn[i].hmi = NULL;
                g_mbRealIn[i].cb = dwCallback;
                g_mbRealIn[i].inst = dwInstance;
                break;
            }
        }
        LeaveCriticalSection(&g_mbLock);
        if (slot < 0) {
            return g_real_midiInOpen(lphmi, uDeviceID, dwCallback, dwInstance, fdwOpen);
        }
        HMIDIIN hReal = NULL;
        MMRESULT res = g_real_midiInOpen(&hReal, uDeviceID, (DWORD_PTR)mb_real_midi_in_cb, (DWORD_PTR)slot, fdwOpen);
        EnterCriticalSection(&g_mbLock);
        if (res == MMSYSERR_NOERROR && hReal) {
            g_mbRealIn[slot].hmi = hReal;
        } else {
            g_mbRealIn[slot].used = 0;
            g_mbRealIn[slot].hmi = NULL;
            g_mbRealIn[slot].cb = 0;
            g_mbRealIn[slot].inst = 0;
        }
        LeaveCriticalSection(&g_mbLock);
        if (res == MMSYSERR_NOERROR && lphmi) *lphmi = hReal;
        return res;
    }
    return g_real_midiInOpen(lphmi, uDeviceID, dwCallback, dwInstance, fdwOpen);
}

static MMRESULT WINAPI hook_midiInClose(HMIDIIN hmi) {
    if (hmi == FLCOOP_MIDI_IN_HANDLE) {
        MbEndpoint ep;
        EnterCriticalSection(&g_mbLock);
        ep = g_mbIn;
        g_mbIn.open = 0;
        g_mbInStarted = 0;
        g_mbHdrHead = g_mbHdrTail = g_mbHdrCount = 0;
        LeaveCriticalSection(&g_mbLock);
        mb_invoke_in_cb(&ep, MIM_CLOSE, MM_MIM_CLOSE, 0, 0);
        return MMSYSERR_NOERROR;
    }
    MMRESULT res = g_real_midiInClose(hmi);
    EnterCriticalSection(&g_mbLock);
    for (int i = 0; i < MB_REAL_IN_MAX; i++) {
        if (g_mbRealIn[i].used && g_mbRealIn[i].hmi == hmi) {
            g_mbRealIn[i].used = 0;
            g_mbRealIn[i].hmi = NULL;
            g_mbRealIn[i].cb = 0;
            g_mbRealIn[i].inst = 0;
            break;
        }
    }
    LeaveCriticalSection(&g_mbLock);
    return res;
}

static MMRESULT WINAPI hook_midiInStart(HMIDIIN hmi) {
    if (hmi == FLCOOP_MIDI_IN_HANDLE) {
        EnterCriticalSection(&g_mbLock);
        g_mbInStarted = 1;
        LeaveCriticalSection(&g_mbLock);
        if (g_mbTxEvt) SetEvent(g_mbTxEvt);
        return MMSYSERR_NOERROR;
    }
    return g_real_midiInStart(hmi);
}

static MMRESULT WINAPI hook_midiInStop(HMIDIIN hmi) {
    if (hmi == FLCOOP_MIDI_IN_HANDLE) {
        EnterCriticalSection(&g_mbLock);
        g_mbInStarted = 0;
        LeaveCriticalSection(&g_mbLock);
        return MMSYSERR_NOERROR;
    }
    return g_real_midiInStop(hmi);
}

static MMRESULT WINAPI hook_midiInReset(HMIDIIN hmi) {
    if (hmi == FLCOOP_MIDI_IN_HANDLE) {
        LPMIDIHDR pending[FLCOOP_HDR_Q_CAP];
        int n = 0;
        MbEndpoint ep;
        EnterCriticalSection(&g_mbLock);
        g_mbInStarted = 0;
        ep = g_mbIn;
        while (g_mbHdrCount > 0 && n < FLCOOP_HDR_Q_CAP) {
            pending[n++] = g_mbHdrQ[g_mbHdrHead];
            g_mbHdrHead = (g_mbHdrHead + 1) % FLCOOP_HDR_Q_CAP;
            g_mbHdrCount--;
        }
        LeaveCriticalSection(&g_mbLock);
        for (int i = 0; i < n; i++) {
            pending[i]->dwBytesRecorded = 0;
            pending[i]->dwFlags = (pending[i]->dwFlags & ~MHDR_INQUEUE) | MHDR_DONE;
            mb_invoke_in_cb(&ep, MIM_LONGDATA, MM_MIM_LONGDATA, (DWORD_PTR)pending[i], (DWORD_PTR)GetTickCount());
        }
        return MMSYSERR_NOERROR;
    }
    return g_real_midiInReset(hmi);
}

static MMRESULT WINAPI hook_midiInPrepareHeader(HMIDIIN hmi, LPMIDIHDR pmh, UINT cbmh) {
    if (hmi == FLCOOP_MIDI_IN_HANDLE) {
        if (!pmh || cbmh < sizeof(MIDIHDR)) return MMSYSERR_INVALPARAM;
        pmh->dwFlags |= MHDR_PREPARED;
        return MMSYSERR_NOERROR;
    }
    return g_real_midiInPrepareHeader(hmi, pmh, cbmh);
}

static MMRESULT WINAPI hook_midiInUnprepareHeader(HMIDIIN hmi, LPMIDIHDR pmh, UINT cbmh) {
    if (hmi == FLCOOP_MIDI_IN_HANDLE) {
        if (!pmh || cbmh < sizeof(MIDIHDR)) return MMSYSERR_INVALPARAM;
        pmh->dwFlags &= ~MHDR_PREPARED;
        return MMSYSERR_NOERROR;
    }
    return g_real_midiInUnprepareHeader(hmi, pmh, cbmh);
}

static MMRESULT WINAPI hook_midiInAddBuffer(HMIDIIN hmi, LPMIDIHDR pmh, UINT cbmh) {
    if (hmi == FLCOOP_MIDI_IN_HANDLE) {
        if (!pmh || cbmh < sizeof(MIDIHDR)) return MMSYSERR_INVALPARAM;
        EnterCriticalSection(&g_mbLock);
        if (g_mbHdrCount < FLCOOP_HDR_Q_CAP) {
            pmh->dwFlags = (pmh->dwFlags & ~MHDR_DONE) | MHDR_INQUEUE;
            g_mbHdrQ[g_mbHdrTail] = pmh;
            g_mbHdrTail = (g_mbHdrTail + 1) % FLCOOP_HDR_Q_CAP;
            g_mbHdrCount++;
        }
        LeaveCriticalSection(&g_mbLock);
        if (g_mbTxEvt) SetEvent(g_mbTxEvt);
        return MMSYSERR_NOERROR;
    }
    return g_real_midiInAddBuffer(hmi, pmh, cbmh);
}

static MMRESULT WINAPI hook_midiInGetID(HMIDIIN hmi, LPUINT puDeviceID) {
    if (hmi == FLCOOP_MIDI_IN_HANDLE) {
        if (!puDeviceID) return MMSYSERR_INVALPARAM;
        *puDeviceID = g_real_midiInGetNumDevs();
        return MMSYSERR_NOERROR;
    }
    return g_real_midiInGetID(hmi, puDeviceID);
}

static MMRESULT WINAPI hook_midiInMessage(HMIDIIN hmi, UINT msg, DWORD_PTR dw1, DWORD_PTR dw2) {
    if (hmi == FLCOOP_MIDI_IN_HANDLE) return MMSYSERR_NOTSUPPORTED;
    return g_real_midiInMessage(hmi, msg, dw1, dw2);
}

// ---------------- MIDI OUT hooks ----------------
static UINT WINAPI hook_midiOutGetNumDevs(void) {
    return g_real_midiOutGetNumDevs() + (g_mbHooksOk >= 20 ? 1 : 0);
}

static MMRESULT WINAPI hook_midiOutGetDevCapsW(UINT_PTR uDeviceID, LPMIDIOUTCAPSW pmoc, UINT cbmoc) {
    UINT realN = g_real_midiOutGetNumDevs();
    if (uDeviceID == (UINT_PTR)FLCOOP_MIDI_OUT_HANDLE || (g_mbHooksOk >= 20 && uDeviceID == (UINT_PTR)realN)) {
        if (!pmoc || cbmoc < sizeof(MIDIOUTCAPSW)) return MMSYSERR_INVALPARAM;
        ZeroMemory(pmoc, sizeof(MIDIOUTCAPSW));
        pmoc->wMid = 0xFFFF;
        pmoc->wPid = 0xFFFF;
        pmoc->vDriverVersion = 0x0100;
        pmoc->wTechnology = MOD_MIDIPORT;
        wcscpy_s(pmoc->szPname, MAXPNAMELEN, FLCOOP_BRIDGE_NAME_W);
        return MMSYSERR_NOERROR;
    }
    return g_real_midiOutGetDevCapsW(uDeviceID, pmoc, cbmoc);
}

static MMRESULT WINAPI hook_midiOutGetDevCapsA(UINT_PTR uDeviceID, LPMIDIOUTCAPSA pmoc, UINT cbmoc) {
    UINT realN = g_real_midiOutGetNumDevs();
    if (uDeviceID == (UINT_PTR)FLCOOP_MIDI_OUT_HANDLE || (g_mbHooksOk >= 20 && uDeviceID == (UINT_PTR)realN)) {
        if (!pmoc || cbmoc < sizeof(MIDIOUTCAPSA)) return MMSYSERR_INVALPARAM;
        ZeroMemory(pmoc, sizeof(MIDIOUTCAPSA));
        pmoc->wMid = 0xFFFF;
        pmoc->wPid = 0xFFFF;
        pmoc->vDriverVersion = 0x0100;
        pmoc->wTechnology = MOD_MIDIPORT;
        strcpy_s(pmoc->szPname, MAXPNAMELEN, FLCOOP_BRIDGE_NAME_A);
        return MMSYSERR_NOERROR;
    }
    return g_real_midiOutGetDevCapsA(uDeviceID, pmoc, cbmoc);
}

static MMRESULT WINAPI hook_midiOutOpen(LPHMIDIOUT lphmo, UINT uDeviceID, DWORD_PTR dwCallback, DWORD_PTR dwInstance, DWORD fdwOpen) {
    UINT realN = g_real_midiOutGetNumDevs();
    if (g_mbHooksOk >= 20 && uDeviceID == realN) {
        if (!lphmo) return MMSYSERR_INVALPARAM;
        MbEndpoint ep;
        EnterCriticalSection(&g_mbLock);
        g_mbOut.cb = dwCallback;
        g_mbOut.inst = dwInstance;
        g_mbOut.flags = fdwOpen;
        g_mbOut.open = 1;
        ep = g_mbOut;
        LeaveCriticalSection(&g_mbLock);
        InterlockedExchange(&g_mbOutOpenedEver, 1);
        *lphmo = FLCOOP_MIDI_OUT_HANDLE;
        mb_log("MIDI_BRIDGE: midiOutOpen(flcoop Bridge) flags=0x%lx", (unsigned long)fdwOpen);
        mb_invoke_out_cb(&ep, MOM_OPEN, MM_MOM_OPEN, 0, 0);
        return MMSYSERR_NOERROR;
    }
    return g_real_midiOutOpen(lphmo, uDeviceID, dwCallback, dwInstance, fdwOpen);
}

static MMRESULT WINAPI hook_midiOutClose(HMIDIOUT hmo) {
    if (hmo == FLCOOP_MIDI_OUT_HANDLE) {
        MbEndpoint ep;
        EnterCriticalSection(&g_mbLock);
        ep = g_mbOut;
        g_mbOut.open = 0;
        LeaveCriticalSection(&g_mbLock);
        mb_invoke_out_cb(&ep, MOM_CLOSE, MM_MOM_CLOSE, 0, 0);
        return MMSYSERR_NOERROR;
    }
    return g_real_midiOutClose(hmo);
}

static MMRESULT WINAPI hook_midiOutShortMsg(HMIDIOUT hmo, DWORD dwMsg) {
    if (hmo == FLCOOP_MIDI_OUT_HANDLE) return MMSYSERR_NOERROR;
    return g_real_midiOutShortMsg(hmo, dwMsg);
}

static MMRESULT WINAPI hook_midiOutLongMsg(HMIDIOUT hmo, LPMIDIHDR pmh, UINT cbmh) {
    if (hmo == FLCOOP_MIDI_OUT_HANDLE) {
        if (!pmh || cbmh < sizeof(MIDIHDR)) return MMSYSERR_INVALPARAM;
        if (pmh->lpData && pmh->dwBufferLength > 0) {
            mb_handle_rx_sysex((const unsigned char *)pmh->lpData, pmh->dwBufferLength);
        }
        pmh->dwFlags = (pmh->dwFlags & ~MHDR_INQUEUE) | MHDR_DONE;
        MbEndpoint ep;
        EnterCriticalSection(&g_mbLock);
        ep = g_mbOut;
        LeaveCriticalSection(&g_mbLock);
        mb_invoke_out_cb(&ep, MOM_DONE, MM_MOM_DONE, (DWORD_PTR)pmh, 0);
        return MMSYSERR_NOERROR;
    }
    return g_real_midiOutLongMsg(hmo, pmh, cbmh);
}

static MMRESULT WINAPI hook_midiOutPrepareHeader(HMIDIOUT hmo, LPMIDIHDR pmh, UINT cbmh) {
    if (hmo == FLCOOP_MIDI_OUT_HANDLE) {
        if (!pmh || cbmh < sizeof(MIDIHDR)) return MMSYSERR_INVALPARAM;
        pmh->dwFlags |= MHDR_PREPARED;
        return MMSYSERR_NOERROR;
    }
    return g_real_midiOutPrepareHeader(hmo, pmh, cbmh);
}

static MMRESULT WINAPI hook_midiOutUnprepareHeader(HMIDIOUT hmo, LPMIDIHDR pmh, UINT cbmh) {
    if (hmo == FLCOOP_MIDI_OUT_HANDLE) {
        if (!pmh || cbmh < sizeof(MIDIHDR)) return MMSYSERR_INVALPARAM;
        pmh->dwFlags &= ~MHDR_PREPARED;
        return MMSYSERR_NOERROR;
    }
    return g_real_midiOutUnprepareHeader(hmo, pmh, cbmh);
}

static MMRESULT WINAPI hook_midiOutReset(HMIDIOUT hmo) {
    if (hmo == FLCOOP_MIDI_OUT_HANDLE) return MMSYSERR_NOERROR;
    return g_real_midiOutReset(hmo);
}

static MMRESULT WINAPI hook_midiOutGetID(HMIDIOUT hmo, LPUINT puDeviceID) {
    if (hmo == FLCOOP_MIDI_OUT_HANDLE) {
        if (!puDeviceID) return MMSYSERR_INVALPARAM;
        *puDeviceID = g_real_midiOutGetNumDevs();
        return MMSYSERR_NOERROR;
    }
    return g_real_midiOutGetID(hmo, puDeviceID);
}

static MMRESULT WINAPI hook_midiOutMessage(HMIDIOUT hmo, UINT msg, DWORD_PTR dw1, DWORD_PTR dw2) {
    if (hmo == FLCOOP_MIDI_OUT_HANDLE) return MMSYSERR_NOTSUPPORTED;
    return g_real_midiOutMessage(hmo, msg, dw1, dw2);
}

// Atomic slot-swap hook for winmm.dll's `48 FF 25 <disp32>` (or `FF 25 <disp32>`) delay-load stub.
// Always resolves the real implementation directly from winmmbase.dll so we never save winmm's
// delay-load __tailMerge helper (which would jump back through the hooked slot and overflow the stack).
static int mb_hook_stub(HMODULE winmm, HMODULE winmmbase, const char *name, void *hookFn, void **origOut) {
    unsigned char *stub = (unsigned char *)GetProcAddress(winmm, name);
    void *realFn = winmmbase ? (void *)GetProcAddress(winmmbase, name) : NULL;
    void **slot;
    DWORD old;
    if (!stub || !realFn) return 0;
    if (stub[0] == 0x48) stub++;
    if (stub[0] != 0xFF || stub[1] != 0x25) return 0;
    slot = (void **)(stub + 6 + *(int32_t *)(stub + 2));
    if (!VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old)) return 0;
    *origOut = realFn;
    InterlockedExchangePointer(slot, hookFn);
    VirtualProtect(slot, sizeof(void *), old, &old);
    return 1;
}

// Call from engineMain() (outside DllMain Loader Lock) before FLEngine_x64.dll enumerates MIDI.
void flim_midi_bridge_install(void) {
    HMODULE winmm = LoadLibraryW(L"winmm.dll");
    HMODULE winmmbase = LoadLibraryW(L"winmmbase.dll");
    if (!winmm || !winmmbase) return;
    if (!InterlockedExchange(&g_mbLockInit, 1)) {
        InitializeCriticalSection(&g_mbLock);
    }

    int ok = 0, total = 0;
#define MB_HOOK(fn) do { total++; ok += mb_hook_stub(winmm, winmmbase, #fn, (void *)hook_##fn, (void **)&g_real_##fn); } while (0)
    MB_HOOK(midiInGetNumDevs);
    MB_HOOK(midiInGetDevCapsW);
    MB_HOOK(midiInGetDevCapsA);
    MB_HOOK(midiInOpen);
    MB_HOOK(midiInClose);
    MB_HOOK(midiInStart);
    MB_HOOK(midiInStop);
    MB_HOOK(midiInReset);
    MB_HOOK(midiInPrepareHeader);
    MB_HOOK(midiInUnprepareHeader);
    MB_HOOK(midiInAddBuffer);
    MB_HOOK(midiInGetID);
    MB_HOOK(midiInMessage);

    MB_HOOK(midiOutGetNumDevs);
    MB_HOOK(midiOutGetDevCapsW);
    MB_HOOK(midiOutGetDevCapsA);
    MB_HOOK(midiOutOpen);
    MB_HOOK(midiOutClose);
    MB_HOOK(midiOutShortMsg);
    MB_HOOK(midiOutLongMsg);
    MB_HOOK(midiOutPrepareHeader);
    MB_HOOK(midiOutUnprepareHeader);
    MB_HOOK(midiOutReset);
    MB_HOOK(midiOutGetID);
    MB_HOOK(midiOutMessage);
#undef MB_HOOK

    InterlockedExchange(&g_mbHooksOk, ok);
    InterlockedExchange(&g_mbHooksTotal, total);
}

void flim_midi_bridge_start_tx_thread(void) {
    if (!g_mbTxEvt) g_mbTxEvt = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE th = CreateThread(NULL, 0, mb_tx_thread, NULL, 0, NULL);
    if (th) CloseHandle(th);
}
