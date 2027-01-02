// flim engine (native, injected into FL). v3: params + plugin state + channels.
//  - joins a named room on flim-server (first in = leader)
//  - DETECT: polls params through FL's ProcessRECEvent (f4e910, REC_GetValue)
//            and sends param.set ops keyed by REC event id. Watched: channel
//            vol/pan/on-off/route, channel plugin params, mixer vol/pan/stereo/mute,
//            mixer effect params; rescanned every few seconds for new channels/plugins
//  - PLUGINS: each channel / mixer FX slot is a "unit"; its full state (FL .fst via
//            FL's own preset saver) is sent on plugin add/replace, preset-sized param
//            bursts, or hash changes found by a slow sweep (e.g. Serum wavetables), and
//            applied with FL's preset loader. Channel add/delete are replayed too.
//  - JOIN: a member sends state.req; the leader answers with plug.full + state.full
//  - APPLY: inbound param.set is queued and executed on FL's main thread
//           (WH_GETMESSAGE hook) via ProcessRECEvent(REC_UpdateValue|REC_UpdateControl)
//  - LOCKS: a param is locked while we tweak it, released after a short idle;
//           params locked by a peer are snapped back if tweaked locally
//  - PATTERNS: insert / clone / delete / split are hooked (TFLProject vmt) and replayed as calls
//  - FOCUS: which FL window each person last used, shown next to the status
//  - NET: WinHTTP WebSocket (ws:// or wss://). Not connected at start: in FL's toolbar, Host
//         opens a session on a server (first free slot 01..08; Ctrl+click + owner key = slot 00)
//         with a password the host picks, Connect joins one by its link (https://server/NN) +
//         password (remembered in %APPDATA%\flim\flim.ini, see common/flim_config.h), with a
//         status text beside them.
// Config: user name from flim.ini (set by flim.exe). Env overrides for dev/tests:
//         FLIM_NAME, FLIM_AUTOCONNECT=<session link> (+ FLIM_PASSWORD) joins at startup;
//         with FLIM_HOST=1 it is a server address to host on instead (+ FLIM_OWNER_KEY = slot 00);
//         legacy FLIM_SERVER=host:port means FLIM_AUTOCONNECT=ws://host:port.
//         Tests only: FLIM_SAMPLE_NOLOCAL=1 (always download samples), FLIM_CURSOR_NOCOVER=1 (show
//         other people's arrows even where another window covers FL).
// Logs to %TEMP%\flim_engine.log.

#include <windows.h>
#include <winhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <ctype.h>
#include <share.h>
#include <shlobj.h>
#include "../common/flim_config.h"
#include "../common/flim_res.h"
#include "../common/flim_dark.h"
#include "flim_local_host.h"
#include "flim_midi_bridge.h"
#include "flim_fl_builds.h"
#include "flim_net_ws.h"
#include "flim_overlay.h"
#include "flim_imgui.h"
#include "../common/flim_version.h"
#include "../common/flim_notes_crdt.h"
#include <bcrypt.h>
#include <commctrl.h>
#include <objidl.h>
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "ole32.lib")

static FlBuild g_fl;       // the row in use (engineMain)
static volatile LONG g_bridgeOnlyMode = 0; // resilient fallback when FL build is newer than k_flBuilds
static volatile LONG g_flMajorVer = FLIM_FL_MAJOR;
#define REC_RVA      (g_fl.REC - IMG_BASE)   // ProcessRECEvent(eventId, value, flags)
#define MUTE_RVA (g_fl.MUTE - IMG_BASE) // setTrackEnabled(track, enabled: 1/0, -1 toggle)
#define MIXARR_VA (g_fl.MIXARR)     // global: pointer to mixer track array (stride 0x1474)
#define MIXCNT_VA (g_fl.MIXCNT)     // global: pointer to mixer track count (int)
#define MAINFORM_VA (g_fl.MAINFORM)     // global: pointer to FL main form pointer
#define MIX_STRIDE   0x1474
#define MIX_ENABLED  0x18          // byte: 1 = enabled (unmuted)

#define REC_UpdateValue   0x01
#define REC_GetValue      0x02
#define REC_UpdateControl 0x10
#define REC_NONE          0xffffffffu  // returned for a nonexistent target

#define MAX_CH       256
#define NSUB         4             // channel params: 0=vol 1=pan 7=on/off 8=mixer route
#define MAX_SLOTS    65536
#define HASH_SIZE    (MAX_SLOTS * 2)
#define MAX_PLUG_PARAMS 4096
#define MAX_MIX      512
#define MAX_FX_SLOTS 10
#define RESCAN_MS    2000

// REC id layout (FL ProcessRECEvent):
//   channel param        (ch << 16) | sub              sub: 0 vol, 1 pan, 7 on/off, 8 route
//   channel plugin param (ch << 16) | (0x8000 + p)
//   mixer track param    0x70000000 + (t << 22) + sub  sub: 0x1fc0 vol, 0x1fc1 pan, 0x1fc2 stereo
//   mixer effect param   0x70000000 + (((t << 6) | slot) << 16) + 0x8000 + p
// Mixer mute is not a REC param; it gets a pseudo id MUTE_ID(t) handled separately.
#define REC_PLUG_FIRST 0x8000
#define MIX_ID(t, sub)        (0x70000000u + ((uint32_t)(t) << 22) + (sub))
#define FX_ID(t, slot, p)     (0x70000000u + ((((uint32_t)(t) << 6) | (slot)) << 16) + REC_PLUG_FIRST + (p))
#define MUTE_ID(t)            (0xF0000000u | (uint32_t)(t))
#define IS_MUTE_ID(id)        (((id) & 0xFFF00000u) == 0xF0000000u)
#define POLL_MS      16
#define LOCK_IDLE_MS 350           // release a param lock after this much idle
#define PARAM_SEND_MS 25           // one param.set per value per this interval; the newest value always goes out

typedef uint32_t (*rec_t)(uint32_t id, uint64_t value, uint32_t flags);

static const uint32_t SUBS[NSUB] = { 0, 1, 7, 8 };
// project-wide REC values (FL's midi.py: REC_Global_First = 0x4000 << 16): main volume, shuffle,
// main pitch, tempo (BPM x 1000)
#define REC_GLOBAL_FIRST 0x40000000u
static const uint32_t GLOBAL_IDS[] = { REC_GLOBAL_FIRST + 0, REC_GLOBAL_FIRST + 1, REC_GLOBAL_FIRST + 2, REC_GLOBAL_FIRST + 5 };
static const uint32_t MIX_SUBS[] = { 0x1fc0, 0x1fc1, 0x1fc2 };

typedef void (*setenabled_t)(int track, int enabled);
static void retry_pending(void);
static void send_full_state(void);
static void send_notes_full(void);
static void notes_rebaseline(void);
static void notes_only_rebaseline(void);
static void proj_begin(const char *why);
static int fl_loading(void);
static void clips_rebaseline(void);
static int  jget_u32(const char *m, const char *k, uint32_t *out);
static void unit_agreed(int isPat, int idx, const unsigned char *d, unsigned n);
static void unit_revert(const char *key);
static void units_capture_all(void);
static void hint_if_held(const char *key);
static int  closing_now(void);
static int b64val(char c);
static int  plug_lock_send(int unit, int a, int b, char *key, int cap);
static void plug_agreed_set(int unit, int a, int b, const unsigned char *d, size_t n);
static int  plug_agreed_copy(int unit, int a, int b, unsigned char **out, size_t *outLen);
static void plug_agreed_reset(int channels, int fx);
static void plug_revert_state(int unit, int a, int b);
static void plug_undo(const char *key, int apply);
typedef int (*flpev_t)(void *ctx, int id, const unsigned char *p, size_t n, size_t at, size_t end);
static int flp_walk(const unsigned char *d, size_t n, flpev_t cb, void *ctx);
static void meta_rebaseline(void);
static wchar_t *dstr_keep(const wchar_t *s);
static int int_after(const char *p, const char *end, const char *key, int *out);
static void ws_send(const char *msg);
static void struct_lock_pulse(const char *key, int acquire);
static void net_alert(const char *fmt, ...);
static volatile LONG g_projBusy;
static void ws_send_samples(char *msg, const unsigned char *blob, size_t n);
static void samples_rewrite(unsigned char **d, size_t *n);
static int flp_other_build(const unsigned char *d, size_t n, char *theirs, char *mine);
static void state_diff_log(const char *what, const unsigned char *a, size_t an, const unsigned char *b, size_t bn);
static void plug_diff_log(int unit, int a, int b, const unsigned char *d, size_t n);
static unsigned grp_of(const unsigned char *r, int isPat);
static int rec_cmp(const void *x, const void *y, size_t sz);
static void glow_update(void);
static void glow_param(uint32_t id, COLORREF c);
static volatile LONG g_notesMerge = 0;       // this session merges simultaneous note edits (welcome: notes)
static volatile LONG g_hostMerge = 0;        // we host with merge (host dialog / FLIM_NOTES_MODE)
static void notes_merge_local(int p);
static void notes_merge_remote(int p, const unsigned char *wire, unsigned bytes, int full);
static void notes_merge_send_full(int p, int reseed);
static void notes_merge_send_all(void);
static void notes_merge_reseed_all(void);
static void glow_note_sender(const char *m);
static void grp_local_change(int isPat, int idx, const unsigned char *cur, unsigned n, int fixup);
static void grp_remote_apply(int isPat, int idx, unsigned g, const unsigned char *recs, unsigned n);

typedef struct {
    uint32_t id;
    uint32_t last;          // last value seen/applied (REC_NONE = unknown/absent)
    volatile LONG gen;      // bumped on every apply; poller discards racing reads
    int  lockedByMe;
    DWORD lastTouch;        // tick of our last local change
    int  lockedByPeer;
    int  hasUndo;           // plugin param changed while its plugin lock was still requested:
    uint32_t undo;          //   value to restore if the lock is denied
    DWORD lastSent;         // tick of our last param.set for it (poll thread)
    int  sendPending;       // changed again within PARAM_SEND_MS: the newest value is still to go out
    DWORD suppressUntil;    // suppress poll reads briefly after async MIDI bridge apply
    int  bridgeResync;      // re-sync s->last silently once suppressUntil expires (anti-echo)
    DWORD lastApplyAt;      // tick of last remote T_PARAM apply (for bounce/rejection detection)
    uint32_t lastAppliedVal;// value last written by remote T_PARAM apply
    DWORD oscWinStart;      // bounce detection window start
    int  oscCount;          // bounces detected within window
    int  volatileParam;     // 1 = quarantined read-only/volatile VST param (never send or apply)
} Slot;

static Slot   g_slots[MAX_SLOTS];
static volatile LONG g_nslot = 0;
static int    g_hash[HASH_SIZE];   // slot index + 1; 0 = empty
static setenabled_t g_setEnabled = NULL;
static char  *g_flBase = NULL;
static int    g_chanPlugN[MAX_CH];
static int    g_fxN[MAX_MIX][MAX_FX_SLOTS];
static volatile LONG g_isLeader = 0;
static volatile LONG g_patDepth = 0;   // a pattern op is running (main thread; its dialogs pump messages): scans wait
static rec_t  g_rec = NULL;
static HINTERNET g_ws = NULL;    // the open WebSocket (NULL = not connected); guarded by g_sendLock
static CRITICAL_SECTION g_sendLock, g_slotLock, g_qLock;
static char   g_myId[64];
static HWND   g_mainWnd = NULL;
static HHOOK  g_hook = NULL;
static HINSTANCE g_hinst = NULL;

// ---- plugin / structure sync (FL functions, Ghidra VAs) ----
#define SAVEPRESET_VA (g_fl.SAVEPRESET)     // SavePresetFile(UnicodeString file, mask, obj, flags) -> 0 ok
#define LOADPRESET_VA (g_fl.LOADPRESET)     // LoadPresetFile(UnicodeString file, mask, obj, 0) -> 0 ok (replaces plugin)
#define HASPLUGIN_VA (g_fl.HASPLUGIN)    // HasPlugin(obj) -> bool
#define GETPLUGIN_VA (g_fl.GETPLUGIN)    // GetPlugin(obj, &intf) -> plugin type; intf is AddRef'd (must release!)
#define INTFCLEAR_VA (g_fl.INTFCLEAR)     // Delphi _IntfClear(&intf): nil it and Release
#define ADDCHAN_VA (g_fl.ADDCHAN)     // AddChannel(-1, 0, 1) -> new channel obj (appended)
#define DELCHAN_VA (g_fl.DELCHAN)     // DeleteChannel(index, 0, flags); flags 1|2 = no confirmation dialog
#define DELCHAN_FLAGS 3            // bit 2 = "already confirmed" (FL's menu sets it after its own dialog)
#define RESOLVER_VA (g_fl.RESOLVER)     // ResolveChannel(index, global, &obj): global 0 = index in the rack's filter group
#define CHANLIST_VA (g_fl.CHANLIST)    // global: pointer to channel list (items +8, count +0x10)
#define MIX_SLOTS_OFF 0x1324       // mixer track: 10 effect slot object pointers
#define MOVECHAN_VA (g_fl.MOVECHAN)     // ReorderChannels(**MOVEOBJ, mode, **MOVEARG, flags): FL's Alt+Up/Down + sorts
#define MOVEOBJ_VA (g_fl.MOVEOBJ)    //   first arg (pointer global, deref twice)
#define MOVEARG_VA (g_fl.MOVEARG)    //   third arg (int, deref twice; -1 seen)
#define MOVE_UP       4            //   mode 4 = move selected up, 5 = down, 1..3 = sorts
#define MOVE_FLAGS    1            //   bit 1 = close undo group; bit 2 = take selection from the rack UI (not wanted)
#define CHANFILT_VA (g_fl.CHANFILT)    // global: channel list of the rack's current filter group (same layout)
#define CH_SELECTED   (g_fl.CH_SELECTED)        // channel object: selected byte (what ReorderChannels moves)
// ---- notes (per pattern: a flat array of 24-byte records, same layout as FLP event 224) ----
#define PATARR_VA (g_fl.PATARR)    // global: pointer to the static pattern table (stride 0xC0)
#define PAT_STRIDE    (g_fl.PAT_STRIDE)
#define PAT_NOTES     0x28         // pattern record: note array object (NULL until the pattern has had notes)
#define MAX_PAT       1000         // FL caps pattern numbers at 999
#define NOTES_DATA    0x08         // note array: record pointer
#define NOTES_COUNT   0x14         //             record count (u32); element size (0x18) at +0x10
#define NOTE_SIZE     24
#define NOTE_SEL_OFS  0x13         // byte: low bits = note color, bit 0x80 = SELECTED (client-only, never synced)
#define NOTE_SEL_BIT  0x80
#define NOTEARR_VA (g_fl.NOTEARR)    // NoteArray(pattern, create) -> note array object
#define NOTEDEL_VA (g_fl.NOTEDEL)     // DeleteNote(arr, index, 0)
#define NOTEADD_VSLOT 1            // arr->vmt[1](arr, &rec): add a note (vmt[2] fills a default record)
#define NOTELOCK_VA (g_fl.NOTELOCK)    // global: CRITICAL_SECTION* FL holds while editing notes (audio thread reads them)
#define GRIDREFRESH_VA (g_fl.GRIDREFRESH)   // RefreshGrid(channel->grid at +0x7bc)
#define CH_GRID       (g_fl.CH_GRID)
#define MASK_CHAN     32           // preset mask for channels (what FL's undo uses)
#define MASK_FX       48           // preset mask for mixer slots (32 faults on a slot)

// ---- project files (FL functions / globals, Ghidra VAs) ----
#define FLPROJ_VA (g_fl.FLPROJ)    // global -> holder; *(holder + 0x10) = TFLProject object
#define FLPROJ_LOAD_SLOT (0x38 / 8) // TFLProject vmt +0x38: LoadFile(self, path, flags) -> bool; flags bit 0 = "save changes?" prompt
#define MAINOBJ_VA (g_fl.MAINOBJ)    // global -> var -> main form object (what FL's own open/save code passes)
#define FORM_BUSY     (g_fl.FORM_BUSY)       // main form: busy object, non-NULL while an .flp load runs
#define SETPROJ_VA (g_fl.SETPROJ)    // SetProjectFile(form, path, path, addRecent): title, Ctrl+S target, recent list
#define SAVEPROJ_VA (g_fl.SAVEPROJ)    // SaveProjectTo(path, 0) -> bool: FL's project writer; current name unchanged
#define BUSYBEGIN_VA (g_fl.BUSYBEGIN)    // FL's open handler wraps an .flp load in these two
#define BUSYEND_VA (g_fl.BUSYEND)
#define PROJNAME_VA (g_fl.PROJNAME)    // UnicodeString global: current project file ('' = untitled)
#define WM_FL_OPENPROJ 0x566       // FL posts this to its main form to open a project (dialog, browser, drop)
// ---- playlist clips (current arrangement) ----
#define ARRS_VA (g_fl.ARRS)    // global -> arrangement pointer array (count as int64 at -8)
#define ARRCUR_VA (g_fl.ARRCUR)    // int global: current arrangement index
#define ARR_CLIPS     0x14         // arrangement: clip array object (same array family as notes)
#define CLIPS_DATA    0x08
#define CLIPS_COUNT   0x14
#define CLIP_SIZE     0x50         // first 32 bytes = FLP event 233 record
#define CLIP_DEL_OFS  0x04         // -1 = deleted (then purge)
#define CLIP_SEL_OFS  0x13         // bit 0x80 = SELECTED (client-only)
#define CLIP_SEL_BIT  0x80
#define CLIP_ID_OFS   0x20         // per-instance clip id (FL renumbers on add)
#define NOTE_GRP_OFS  6            // note record: rack channel (u16); clip record: playlist track field (u16, 499 - index)
#define CLIP_GRP_OFS  12
#define CLIPADD_VSLOT   1          // arr->vmt[1](arr, &rec) -> index (kept sorted by position)
#define CLIPPURGE_VSLOT 3          // arr->vmt[3](arr): drop records marked deleted, free their resources
#define PLFORM_VA (g_fl.PLFORM)    // global -> var -> playlist form
#define PLREFRESH_VA (g_fl.PLREFRESH)     // RefreshPlaylist(form): what FL's clip-properties dialog calls after an edit
#define HINT_VA (g_fl.HINT)    // ShowHint(form, UnicodeString text, 0): FL's hint bar (top left)
#define PROJ_FX_MASS  3            // this many effects gone in one scan = project close, not a delete

typedef int   (*presetfile_t)(const wchar_t *file, int mask, void *obj, int flags);
typedef char  (*hasplugin_t)(void *obj);
typedef void *(*getplugin_t)(void *obj, void **inst);
typedef void  (*intfclear_t)(void **intf);
typedef void *(*addchan_t)(int a, int b, int c);
typedef void  (*delchan_t)(unsigned idx, char force, uint64_t flags);
typedef int   (*resolver_t)(int idx, char useGlobal, void **out);
typedef void  (*movechan_t)(void *obj, uint8_t mode, int arg, uint64_t flags);
typedef void *(*notearr_t)(int pattern, char create);
typedef void  (*notedel_t)(void *arr, int index, char flag);
typedef void  (*noteadd_t)(void *arr, const void *rec);
typedef void  (*gridrefresh_t)(void *grid);
typedef char  (*projload_t)(void *self, const wchar_t *path, uint8_t flags);
typedef void  (*setproj_t)(void *form, const wchar_t *p1, const wchar_t *p2, uint8_t addRecent);
typedef char  (*saveproj_t)(const wchar_t *path, uint8_t flag);
typedef void  (*formfn_t)(void *form);
typedef int   (*clipadd_t)(void *arr, const void *rec);
typedef void  (*clippurge_t)(void *arr);
typedef void  (*hint_t)(void *form, const wchar_t *text, uint8_t flag);

static presetfile_t g_savePreset, g_loadPreset;
static hasplugin_t  g_hasPlugin;
static getplugin_t  g_getPlugin;
static intfclear_t g_intfClear;
static addchan_t    g_addChannel;
static delchan_t    g_delChannel;
static resolver_t   g_resolve;
static movechan_t   g_moveChans;
static notearr_t    g_noteArr;
static notedel_t    g_noteDel;
static gridrefresh_t g_gridRefresh;

// ---- main-thread task queue ----
// Param writes are cheap and run back to back; anything that calls into FL's
// preset/channel code is "heavy" and runs one per message-loop tick (a plugin
// often needs the message loop to run between load and the next call).
enum { T_PARAM, T_SNAP, T_LOAD, T_ADDCH, T_DELCH, T_STRUCT, T_FULL, T_ORDER, T_FXCLEAR, T_FXSYNC,
       T_NOTESNAP, T_NOTES, T_NOTESYNC, T_PROJLOAD, T_PROJDONE, T_PROJSNAP,
       T_CLIPSNAP, T_CLIPS, T_UNITREVERT, T_HINT, T_METASNAP, T_META, T_PATOP };
enum { M_MIX, M_ROUTE, M_CHAN, M_PAT, M_PLT, M_MARK, M_TSIG, M_PMARK, M_NTYPES };
enum { U_CH, U_FX };
enum { SNAP_BASELINE, SNAP_IF_DIFF, SNAP_FORCE, SNAP_ADD, SNAP_COLLECT, SNAP_FOCUSED_FAST };
#define QCAP 16384
typedef struct {
    int type;
    uint32_t id, v;          // T_PARAM
    int unit, a, b;          // unit kind + (channel) or (track, slot)
    int mode;                // T_SNAP mode / T_LOAD: 1 = skip if identical
    char *path;              // T_LOAD / T_ADDCH: inbound .fst file (owned; deleted after use)
    int *order;              // T_ORDER: [n, from0..from(n-1)]; T_FXSYNC/T_NOTESYNC: bitmap;
                             // T_NOTES: note records, it->mode = count (owned)
} QItem;
static void run_task_inner(const QItem *it);
static QItem g_q[QCAP];
static int g_qh = 0, g_qt = 0;

static void logmsg(const char *fmt, ...) {
    char path[MAX_PATH];
    GetTempPathA(MAX_PATH, path);
    strcat_s(path, MAX_PATH, "flcoop_engine.log");
    // shared: several FLs (and log readers) use the same file; fopen_s opens it exclusively and lines get lost
    FILE *f = _fsopen(path, "a", _SH_DENYNO);
    if (f) {
        SYSTEMTIME t; GetLocalTime(&t);
        fprintf(f, "%02d:%02d:%02d.%03d [%lu] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentProcessId());
        va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
        fputc('\n', f); fclose(f);
    }
}

static unsigned hash_id(uint32_t id) { return (id * 2654435761u) % HASH_SIZE; }

static Slot *slot_by_id(uint32_t id) {
    Slot *r = NULL;
    unsigned h = hash_id(id);
    EnterCriticalSection(&g_slotLock);
    while (g_hash[h]) {
        if (g_slots[g_hash[h] - 1].id == id) { r = &g_slots[g_hash[h] - 1]; break; }
        h = (h + 1) % HASH_SIZE;
    }
    LeaveCriticalSection(&g_slotLock);
    return r;
}

static int mix_count(void) {
    int n;
    __try { n = **(int **)(g_flBase + (MIXCNT_VA - IMG_BASE)); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    return n < 0 ? 0 : (n > MAX_MIX ? MAX_MIX : n);
}

// ProcessRECEvent dereferences FL's main form (*(*0x1497368) + 0xf30) first thing;
// it is null until FL has finished creating its UI. Calling REC before that crashes FL.
static int fl_ready(void) {
    __try {
        char **pl = *(char ***)(g_flBase + (MAINFORM_VA - IMG_BASE));
        if (!pl || !*pl) return 0;
        return *(void **)(*pl + 0xf30) != NULL;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

// Current value of any synced id (REC param or pseudo id). REC_NONE if absent.
// SEH-guarded so a bad moment inside FL (e.g. mid project load) can't take FL down.
static uint32_t read_value(uint32_t id) {
    if (g_bridgeOnlyMode || !g_rec) return REC_NONE;
    __try {
        if (IS_MUTE_ID(id)) {
            int t = (int)(id & 0xFFFFF);
            if (t >= mix_count()) return REC_NONE;
            char *arr = *(char **)(g_flBase + (MIXARR_VA - IMG_BASE));
            return arr[(size_t)t * MIX_STRIDE + MIX_ENABLED] ? 1u : 0u;
        }
        return g_rec(id, 0, REC_GetValue);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return REC_NONE;
    }
}

// Route Mixer (Mute/Vol/Pan/Stereo), Channel Rack (Vol/Pan/Mute/Route) and Plugin params
// through the official Python MIDI bridge when active.
static int bridge_apply_param(uint32_t id, uint32_t v) {
    if (!flim_midi_bridge_is_ready()) return 0;
    if (IS_MUTE_ID(id)) {
        return flim_midi_bridge_apply_mixer('m', (int)(id & 0xFFFFF), v ? 1 : 0);
    }
    if (id == REC_GLOBAL_FIRST + 5) {
        return flim_midi_bridge_apply_tempo((int32_t)v);
    }
    if (id >= 0x70000000u) {
        uint32_t rel = id - 0x70000000u;
        uint32_t sub = rel & 0x3FFFFFu;
        int track = (int)(rel >> 22);
        if (sub == 0x1fc0) return flim_midi_bridge_apply_mixer('v', track, (int32_t)v);
        if (sub == 0x1fc1) return flim_midi_bridge_apply_mixer('p', track, (int32_t)v);
        if (sub == 0x1fc2) return flim_midi_bridge_apply_mixer('s', track, (int32_t)v);
        if ((id & 0xFFFFu) >= REC_PLUG_FIRST) {
            if (!g_bridgeOnlyMode && g_rec) return 0; // native g_rec preserves raw IEEE-754 float bits (e.g. VST3)
            int slot = (int)((rel >> 16) & 0x3Fu);
            int pidx = (int)((id & 0xFFFFu) - REC_PLUG_FIRST);
            return flim_midi_bridge_apply_plugin(id, track, slot, pidx, (int32_t)v);
        }
        return 0;
    }
    if (id < REC_GLOBAL_FIRST) {
        int ch = (int)(id >> 16);
        uint32_t sub = id & 0xFFFFu;
        if (sub == 0) return flim_midi_bridge_apply_channel('v', ch, (int32_t)v);
        if (sub == 1) return flim_midi_bridge_apply_channel('p', ch, (int32_t)v);
        if (sub == 7) return flim_midi_bridge_apply_channel('m', ch, v ? 1 : 0);
        if (sub == 8) return flim_midi_bridge_apply_channel('r', ch, (int32_t)v);
        if (sub >= REC_PLUG_FIRST) {
            if (!g_bridgeOnlyMode && g_rec) return 0; // native g_rec preserves raw IEEE-754 float bits (e.g. VST3)
            int pidx = (int)(sub - REC_PLUG_FIRST);
            return flim_midi_bridge_apply_plugin(id, ch, -1, pidx, (int32_t)v);
        }
    }
    return 0;
}

// Must run on FL's main thread.
static uint32_t write_value(uint32_t id, uint32_t v) {
    if (bridge_apply_param(id, v)) {
        Slot *s = slot_by_id(id);
        if (s) {
            s->suppressUntil = GetTickCount() + 300;
            s->bridgeResync = 1;
        }
        return v;
    }
    if (g_bridgeOnlyMode || !g_rec) return REC_NONE;
    __try {
        if (IS_MUTE_ID(id)) {
            g_setEnabled((int)(id & 0xFFFFF), v ? 1 : 0);
            return read_value(id);
        }
        return g_rec(id, v, REC_UpdateValue | REC_UpdateControl);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        logmsg("APPLY faulted id=0x%08x", id);
        return REC_NONE;
    }
}

// Register an id for syncing; returns 1 if it exists in FL (value != REC_NONE).
static int add_slot(uint32_t id) {
    if (slot_by_id(id)) return 1;
    uint32_t v = read_value(id);
    if (v == REC_NONE) return 0;
    EnterCriticalSection(&g_slotLock);
    {
        unsigned h = hash_id(id);
        while (g_hash[h]) {
            if (g_slots[g_hash[h] - 1].id == id) {
                LeaveCriticalSection(&g_slotLock);
                return 1;
            }
            h = (h + 1) % HASH_SIZE;
        }
        if (g_nslot < MAX_SLOTS) {
            Slot *s = &g_slots[g_nslot];
            memset(s, 0, sizeof(*s));
            s->id = id;
            s->last = v;
            g_hash[h] = g_nslot + 1;
            InterlockedIncrement(&g_nslot);   // publish after the slot is filled
        }
    }
    LeaveCriticalSection(&g_slotLock);
    return 1;
}

// Discover channels, plugins and mixer slots; extend param ranges that grew.
// Cheap enough to run every few seconds (only probes past known ranges).
static void rescan(void) {
    if (g_bridgeOnlyMode) return;
    LONG before = g_nslot;
    int c, k, t, sl;
    for (k = 0; k < (int)(sizeof(GLOBAL_IDS) / sizeof(GLOBAL_IDS[0])); k++) add_slot(GLOBAL_IDS[k]);
    for (c = 0; c < MAX_CH; c++) {
        if (read_value((uint32_t)c << 16) == REC_NONE) continue;   // no such channel
        for (k = 0; k < NSUB; k++) add_slot(((uint32_t)c << 16) | SUBS[k]);
        while (g_chanPlugN[c] < MAX_PLUG_PARAMS &&
               add_slot(((uint32_t)c << 16) | (REC_PLUG_FIRST + g_chanPlugN[c])))
            g_chanPlugN[c]++;
    }
    int nm = mix_count();
    for (t = 0; t < nm; t++) {
        for (k = 0; k < (int)(sizeof(MIX_SUBS) / sizeof(MIX_SUBS[0])); k++) add_slot(MIX_ID(t, MIX_SUBS[k]));
        add_slot(MUTE_ID(t));
        for (sl = 0; sl < MAX_FX_SLOTS; sl++)
            while (g_fxN[t][sl] < MAX_PLUG_PARAMS && add_slot(FX_ID(t, sl, g_fxN[t][sl])))
                g_fxN[t][sl]++;
    }
    if (g_nslot != before)
        logmsg("rescan: watching %ld params (+%ld), mixer tracks=%d", g_nslot, g_nslot - before, nm);
}

// ---------------- websocket ----------------
static void b64enc(const unsigned char *in, int n, char *out) {
    static const char *T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int i, o = 0;
    for (i = 0; i < n; i += 3) {
        int a = in[i], b = (i + 1 < n) ? in[i + 1] : 0, c = (i + 2 < n) ? in[i + 2] : 0;
        out[o++] = T[a >> 2];
        out[o++] = T[((a & 3) << 4) | (b >> 4)];
        out[o++] = (i + 1 < n) ? T[((b & 15) << 2) | (c >> 6)] : '=';
        out[o++] = (i + 2 < n) ? T[c & 63] : '=';
    }
    out[o] = 0;
}

// One text message, now. WinHTTP allows one send at a time per socket: g_sendLock serializes.
// Everything else calls ws_send (samples section), which keeps ops behind ones waiting for samples.
static void ws_send_now(const char *msg) {
    DWORD e = 0;
    EnterCriticalSection(&g_sendLock);
    if (g_ws) e = WinHttpWebSocketSend(g_ws, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE, (PVOID)msg, (DWORD)strlen(msg));
    LeaveCriticalSection(&g_sendLock);
    if (e) logmsg("send failed (%lu)", e);
}

static int q_is_struct_barrier(int type) {
    return type == T_ADDCH || type == T_DELCH || type == T_ORDER ||
           type == T_FXCLEAR || type == T_FXSYNC || type == T_PROJLOAD ||
           type == T_PROJDONE || type == T_FULL || type == T_PATOP;
}

static void q_free_item(const QItem *it) {
    if (!it) return;
    if (it->type == T_LOAD || it->type == T_ADDCH) {
        if (it->path) { DeleteFileA(it->path); free(it->path); }
    } else if (it->type == T_UNITREVERT || it->type == T_PROJLOAD || it->type == T_HINT ||
               it->type == T_META || it->type == T_PATOP) {
        free(it->path);
    } else if (it->type == T_ORDER || it->type == T_FXSYNC || it->type == T_NOTES ||
               it->type == T_NOTESYNC || it->type == T_CLIPS) {
        free(it->order);
    }
}

// ---------------- main-thread task queue ----------------
static void enqueue_front(const QItem *it) {
    EnterCriticalSection(&g_qLock);
    int nh = (g_qh - 1 + QCAP) % QCAP;
    if (nh != g_qt) { g_qh = nh; g_q[g_qh] = *it; }
    else { logmsg("queue full (front), dropped task type %d", it->type); q_free_item(it); }
    LeaveCriticalSection(&g_qLock);
    if (g_mainWnd) PostMessageW(g_mainWnd, WM_NULL, 0, 0);
}

static void enqueue(const QItem *it) {
    EnterCriticalSection(&g_qLock);
    if (it->type == T_LOAD) {
        // Scan backward and stop at any structural barrier so T_LOAD never jumps across FXCLEAR/DELCH/ORDER/PROJLOAD.
        int i = g_qt;
        while (i != g_qh) {
            i = (i - 1 + QCAP) % QCAP;
            QItem *q = &g_q[i];
            if (q_is_struct_barrier(q->type)) break;
            if (q->type == T_LOAD && q->unit == it->unit && q->a == it->a && q->b == it->b) {
                DeleteFileA(q->path); free(q->path);
                q->path = it->path; q->mode = it->mode;
                LeaveCriticalSection(&g_qLock);
                logmsg("LOAD coalesced unit=%d %d/%d", it->unit, it->a, it->b);
                return;
            }
        }
    }
    if (it->type == T_PARAM) {
        // a value still waiting to be applied, with only param writes queued after it: the newer
        // value replaces it (no point applying 131, 132 ... when 140 is already here)
        int i = g_qt, k;
        for (k = 0; k < 512 && i != g_qh; k++) {
            i = (i - 1 + QCAP) % QCAP;
            if (g_q[i].type != T_PARAM) break;
            if (g_q[i].id == it->id) { g_q[i].v = it->v; LeaveCriticalSection(&g_qLock); return; }
        }
    }
    int nt = (g_qt + 1) % QCAP;
    if (nt != g_qh) { g_q[g_qt] = *it; g_qt = nt; }
    else { logmsg("queue full, dropped task type %d", it->type); q_free_item(it); }
    LeaveCriticalSection(&g_qLock);
    if (g_mainWnd) PostMessageW(g_mainWnd, WM_NULL, 0, 0); // wake the main thread
}

// glow: 0, or 0x80000000 | the sender's color (their change glows here once applied)
static void enqueue_apply_glow(uint32_t id, uint32_t v, int glow) {
    QItem it; memset(&it, 0, sizeof(it));
    it.type = T_PARAM; it.id = id; it.v = v; it.mode = glow;
    enqueue(&it);
}
static void enqueue_apply(uint32_t id, uint32_t v) { enqueue_apply_glow(id, v, 0); }

static void unit_load_pending(int unit, int a, int b);
static void unit_reset_volatile_params(int unit, int a, int b);
static void drop_queued_unit_params(int unit, int a, int b);

static void enqueue_unit(int type, int unit, int a, int b, int mode, char *path) {
    QItem it; memset(&it, 0, sizeof(it));
    if (type == T_LOAD) unit_load_pending(unit, a, b);
    it.type = type; it.unit = unit; it.a = a; it.b = b; it.mode = mode; it.path = path;
    enqueue(&it);
}

// ---------------- plugin / structure sync ----------------
// A "unit" is one channel or one mixer effect slot. Its full plugin state
// (identity + preset/chunk) travels as an .fst produced by FL's own preset
// saver and is applied with FL's preset loader on the other side.
typedef struct {
    void *inst;              // plugin instance seen last (identity; NULL = none)
    uint64_t hash;           // baseline state hash (0 = unknown)
    DWORD lastAct;           // last local param activity (0 = idle)
    int burst;               // a preset-sized param burst happened in this activity
    DWORD identAt;           // identity changed locally at (send after settle)
    DWORD addAt;             // channel appended/inserted locally at (send chan.add after settle)
    int   addPend;           // 1 until chan.add is actually sent (holds clips + computes peer indices)
    DWORD suppressUntil;     // remote state being applied: ignore local param changes
    DWORD absorbUntil;       // identity changes until then come from our own apply
    DWORD baselineAt;        // take a silent baseline at this tick
    DWORD baseAt;            // when the current hash baseline was taken
    DWORD lastSaveMs;        // duration of last unit_save() in ms (adaptive backoff for heavy VSTs)
    DWORD lastSweepAt;       // last tick this unit was snapped/swept (prevents periodic freeze loops)
    DWORD dropRemoteUntil;   // discard incoming remote T_PARAM for this unit while replacing plugin
    uint64_t wrapIdHash;     // cached Fruity Wrapper VST/CLAP identity hash (0 = unknown / non-wrapper)
    uint64_t plugStateHash;  // cached audio-only plugin state hash (chunk 0x35 for Wrapper, ev213 for native)
} Unit;

#define BURST_PARAMS     8       // params of one unit changing in one poll tick = preset load
#define SETTLE_BURST_MS  150     // fast settle for preset switches (u->burst)
#define SETTLE_ACT_MS    1000    // quiet time after native channel param activity before re-hashing
#define SETTLE_IDENT_MS  1500    // let a new/replaced plugin finish loading before saving it
#define SUPPRESS_MS      600     // after applying remote state: late async param updates from the plugin
#define ABSORB_MS        2000    // identity changes this soon after our own apply are ours
#define REBASE_MS        1000    // silent in-memory re-baseline of a unit after a remote apply
#define INPUT_RECENT_MS  5000    // "someone is using FL": gate for sweeps and state sends
#define SWEEP_MS         1200    // round-robin check interval (edge-triggered per interaction)
#define STRUCT_MS        500     // channel list / plugin identity scan interval

static Unit g_chU[MAX_CH];
static Unit g_fxU[MAX_MIX][MAX_FX_SLOTS];
static void *g_chKnown[MAX_CH];
static int   g_nChKnown = -1;
static volatile LONG g_structGen = 0;     // bumped when channel indices shift
static volatile DWORD g_lastInput = 0;     // last local mouse/keyboard input (main thread queue)
static volatile DWORD g_lastPlugInput = 0; // last input outside Playlist / Piano roll (gates VST/FX sweep)
static volatile DWORD g_lastPlugUp = 0;    // last mouse-up / key-up / wheel in plugin UI (120ms fast preset check)
static volatile HWND  g_lastPlugHwnd = NULL;
static HWND           g_mainForm;
static volatile HWND  g_focusHwnd;
static volatile LONG  g_focusedUnit, g_focusedA, g_focusedB;
static volatile DWORD g_lastPlInput = 0;   // last input inside Playlist (gates fast automation-clip check)
static char  g_tmpDir[MAX_PATH];
static char  g_fxDeletePreset[MAX_PATH];  // <FL>\Data\System\(delete) effect.fst: what FL's own Delete loads into a slot
static volatile LONG g_tmpSeq = 0;

static Unit *unit_ptr(int unit, int a, int b) {
    if (unit == U_CH) return (a >= 0 && a < MAX_CH) ? &g_chU[a] : NULL;
    return (a >= 0 && a < MAX_MIX && b >= 0 && b < MAX_FX_SLOTS) ? &g_fxU[a][b] : NULL;
}

// A remote change moved this unit's saved state (param apply, channel name / color): take the
// result as its new baseline shortly, without sending. Otherwise the next sweep sees the change,
// takes it for a local edit (anyone using FL counts as input) and sends the whole unit back: a
// full reload on the peer that can undo knob moves made there in the meantime.
#define REBASE_REMOTE_MS 400
static void unit_rebase_soon(int unit, int a, int b) {
    Unit *u = unit_ptr(unit, a, b);
    if (u) u->baselineAt = (GetTickCount() + REBASE_REMOTE_MS) | 1;
}

// A state load for this unit was queued. The poll thread must not take the params it moves for
// local tweaks: they change while the (slow) load runs, before do_load opens its after-load
// window (seen with Serum: hundreds of params "snapped back" against the incoming state).
#define LOAD_PENDING_MS 15000
static void unit_load_pending(int unit, int a, int b) {
    Unit *u = unit_ptr(unit, a, b);
    if (u) u->suppressUntil = GetTickCount() + LOAD_PENDING_MS;
    drop_queued_unit_params(unit, a, b);
}

// Unit a REC id belongs to (for activity tracking); returns 0 if none.
static int unit_of_id(uint32_t id, int *unit, int *a, int *b) {
    if (IS_MUTE_ID(id)) return 0;
    if (id < 0x70000000u) { *unit = U_CH; *a = (int)(id >> 16); *b = 0; return *a < MAX_CH; }
    if ((id & 0xFFFF) < REC_PLUG_FIRST) return 0;            // mixer track vol/pan/stereo
    uint32_t ts = (id - 0x70000000u) >> 16;
    *unit = U_FX; *a = (int)(ts >> 6); *b = (int)(ts & 63);
    return *a < MAX_MIX && *b < MAX_FX_SLOTS;
}

// Delphi x64 UnicodeString with refcount -1 (a "literal"): FL copies rather than
// references it, so we can free it after the call.
static wchar_t *dstr_new(const char *s) {
    int n = (int)strlen(s), i;
    unsigned char *m = (unsigned char *)calloc(1, 16 + (n + 1) * 2);
    *(uint16_t *)(m + 4) = 1200; *(uint16_t *)(m + 6) = 2;
    *(int32_t *)(m + 8) = -1;    *(int32_t *)(m + 12) = n;
    wchar_t *w = (wchar_t *)(m + 16);
    for (i = 0; i < n; i++) w[i] = (unsigned char)s[i];
    return w;
}
static void dstr_free(wchar_t *w) { if (w) free((unsigned char *)w - 16); }

static void *chan_obj(int i) {
    void *o = NULL;
    __try { if (!g_resolve(i, 1, &o)) o = NULL; } __except (EXCEPTION_EXECUTE_HANDLER) { o = NULL; }   // i: full channel list
    return o;
}
static void *fx_obj(int t, int s) {
    __try {
        char *arr = *(char **)(g_flBase + (MIXARR_VA - IMG_BASE));
        return *(void **)(arr + (size_t)t * MIX_STRIDE + MIX_SLOTS_OFF + (size_t)s * 8);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return NULL; }
}
static void *unit_obj(int unit, int a, int b) { return unit == U_CH ? chan_obj(a) : fx_obj(a, b); }
static int   unit_mask(int unit) { return unit == U_CH ? MASK_CHAN : MASK_FX; }

// Identity token of the plugin in obj (NULL = none). GetPlugin hands out an
// AddRef'd interface; it must be released or the plugin can never be destroyed
// (deleting its channel then hangs inside the plugin's teardown).
static void *plugin_inst(void *obj) {
    void *intf = NULL, *id = NULL;
    if (!obj) return NULL;
    __try {
        if (g_hasPlugin(obj)) g_getPlugin(obj, &intf);
        id = intf;
        if (intf) g_intfClear(&intf);
    } __except (EXCEPTION_EXECUTE_HANDLER) { id = NULL; }
    return id;
}

static int chan_list(void ***items) {
    __try {
        char *list = **(char ***)(g_flBase + (CHANLIST_VA - IMG_BASE));
        *items = *(void ***)(list + 8);
        int n = *(int *)(list + 0x10);
        return n < 0 ? 0 : (n > MAX_CH ? MAX_CH : n);
    } __except (EXCEPTION_EXECUTE_HANDLER) { *items = NULL; return 0; }
}

static int chan_list_filtered(void ***items) {
    __try {
        char *list = **(char ***)(g_flBase + (CHANFILT_VA - IMG_BASE));
        *items = *(void ***)(list + 8);
        int n = *(int *)(list + 0x10);
        return n < 0 ? 0 : (n > MAX_CH ? MAX_CH : n);
    } __except (EXCEPTION_EXECUTE_HANDLER) { *items = NULL; return 0; }
}

static uint64_t fnv64_update(uint64_t h, const unsigned char *p, size_t n) {
    size_t i;
    for (i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

static uint64_t fnv64(const unsigned char *p, size_t n) {
    uint64_t h = fnv64_update(1469598103934665603ull, p, n);
    return h ? h : 1;
}

// ---- TFruityPlug in-memory state helpers (main thread only) ----
// Verified on FL Studio 25.2.3 (FLEngine_x64.dll + Fruity Wrapper_x64.dll Generators & Effects):
//   g_getPlugin(obj, &intf) -> intf->vtable[4](intf) (+0x20) -> TFruityPlug*
//   TFruityPlug->Info (+0x10)->LongName (+0x04 unaligned packed) = FL plugin name ("Fruity Wrapper", "FLEX", ...)
//   TFruityPlug->EditorHandle (+0x18) = HWND of the plugin editor window
//   TFruityPlug->vtable[3] (+0x18) = SaveRestoreState(IStream *stm, int save):
//     save == 1: save ev213 state to in-memory IStream (no disk, no "Saving..." dialog)
//     save == 0: load ev213 state in-place for native FL plugins (full reload on Wrapper)
//     save == 2: Fruity Wrapper fast-path in-place! Calls fPlugin->SaveRestoreState(TStream, FALSE)
//                directly on sub-chunk 0x35 without destroying/recreating the VST2/VST3/CLAP instance.

typedef void *(*intf_getplug_t)(void *intf);
typedef void  (*plug_saverestore_t)(void *plug, IStream *stm, int saveMode);

static int plug_acquire(void *obj, void **outIntf, void **outPlug) {
    void *intf = NULL, *plug = NULL;
    *outIntf = NULL; *outPlug = NULL;
    if (!obj || !g_hasPlugin || !g_getPlugin) return 0;
    __try {
        if (!g_hasPlugin(obj)) return 0;
        g_getPlugin(obj, &intf);
        if (!intf) return 0;
        void **vt = *(void ***)intf;
        if (!vt || !vt[4]) { g_intfClear(&intf); return 0; }
        plug = ((intf_getplug_t)vt[4])(intf);
        if (!plug || !*(void ***)plug) { g_intfClear(&intf); return 0; }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (intf) { __try { g_intfClear(&intf); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
        return 0;
    }
    *outIntf = intf;
    *outPlug = plug;
    return 1;
}

static void plug_release(void **intf) {
    if (!intf || !*intf) return;
    __try { g_intfClear(intf); } __except (EXCEPTION_EXECUTE_HANDLER) { *intf = NULL; }
}

static int plug_get_name(void *plug, char *out, int cap) {
    out[0] = 0;
    if (!plug || cap < 2) return 0;
    // TFruityPlugInfo on x64: int SDKVersion (+0) + 4B pad + char* LongName (+8) + char* ShortName (+16).
    // Fall back to packed (+4 / +12) just in case.
    static const size_t kNameOfs[4] = { 8, 16, 4, 12 };
    void *info = NULL;
    __try { info = *(void **)((char *)plug + 0x10); } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    if (!info) return 0;
    for (int k = 0; k < 4; k++) {
        const char *name = NULL;
        int i = 0;
        __try {
            memcpy(&name, (char *)info + kNameOfs[k], sizeof(void *));
            if ((uintptr_t)name > 0x10000u) {
                while (i < cap - 1 && name[i] >= 0x20 && name[i] < 0x7f) { out[i] = name[i]; i++; }
                if (i >= 2 && name[i] == 0) { out[i] = 0; return 1; }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        out[0] = 0;
    }
    return 0;
}

static HWND plug_editor_hwnd(void *plug) {
    HWND ed = NULL;
    if (!plug) return NULL;
    __try {
        ed = *(HWND *)((char *)plug + 0x18);
    } __except (EXCEPTION_EXECUTE_HANDLER) { ed = NULL; }
    return (ed && IsWindow(ed)) ? ed : NULL;
}

static int plug_save_mem(void *plug, unsigned char **outBuf, size_t *outLen) {
    IStream *stm = NULL;
    HGLOBAL hg = NULL;
    STATSTG st;
    int ok = 0;
    *outBuf = NULL; *outLen = 0;
    if (!plug) return 0;
    if (FAILED(CreateStreamOnHGlobal(NULL, TRUE, &stm)) || !stm) return 0;
    __try {
        void **vt = *(void ***)plug;
        if (vt && vt[3]) {
            ((plug_saverestore_t)vt[3])(plug, stm, 1);
            ok = 1;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        logmsg("PLUG mem-save faulted");
        ok = 0;
    }
    if (ok) {
        memset(&st, 0, sizeof(st));
        if (SUCCEEDED(stm->lpVtbl->Stat(stm, &st, STATFLAG_NONAME)) &&
            st.cbSize.QuadPart > 0 && st.cbSize.QuadPart < (64ull * 1024ull * 1024ull) &&
            SUCCEEDED(GetHGlobalFromStream(stm, &hg)) && hg) {
            size_t sz = (size_t)st.cbSize.QuadPart;
            void *src = GlobalLock(hg);
            if (src) {
                unsigned char *buf = (unsigned char *)malloc(sz);
                if (buf) {
                    memcpy(buf, src, sz);
                    *outBuf = buf;
                    *outLen = sz;
                } else ok = 0;
                GlobalUnlock(hg);
            } else ok = 0;
        } else ok = 0;
    }
    stm->lpVtbl->Release(stm);
    return ok && *outBuf && *outLen > 0;
}

static int plug_load_mem(void *plug, const unsigned char *buf, size_t len, int saveMode) {
    IStream *stm = NULL;
    LARGE_INTEGER zero;
    ULONG written = 0;
    int ok = 0;
    if (!plug || !buf || len == 0 || len > (64u * 1024u * 1024u)) return 0;
    if (FAILED(CreateStreamOnHGlobal(NULL, TRUE, &stm)) || !stm) return 0;
    if (FAILED(stm->lpVtbl->Write(stm, buf, (ULONG)len, &written)) || written != (ULONG)len) {
        stm->lpVtbl->Release(stm);
        return 0;
    }
    zero.QuadPart = 0;
    if (FAILED(stm->lpVtbl->Seek(stm, zero, STREAM_SEEK_SET, NULL))) {
        stm->lpVtbl->Release(stm);
        return 0;
    }
    __try {
        void **vt = *(void ***)plug;
        if (vt && vt[3]) {
            ((plug_saverestore_t)vt[3])(plug, stm, saveMode);
            ok = 1;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        logmsg("PLUG mem-load faulted (mode=%d, len=%zu)", saveMode, len);
        ok = 0;
    }
    stm->lpVtbl->Release(stm);
    return ok;
}

// Parse Fruity Wrapper ev213 (version 5..12 TLV: [u32 ver] followed by [u32 id][u64 len][payload]).
// - outIdHash: FNV64 of plugin identity chunks (0x32, 0x33, 0x34, 0x36, 0x39, 0x3A; ignores 0x37 path)
// - outAudioHash: FNV64 of identity + audio/processing chunks (0x02, 0x1E, 0x1F, 0x20, 0x35; ignores 0x01 UI & 0x37 path)
// - outChunk35: exact VST/CLAP state payload consumed by SaveRestoreState(stm, 2)
static int wrapper_parse_ev213(const unsigned char *ev, size_t len,
                               uint64_t *outIdHash, uint64_t *outAudioHash,
                               const unsigned char **outChunk35, size_t *outChunk35Len) {
    uint32_t ver;
    size_t pos = 4;
    uint64_t hid = 1469598103934665603ull, haud = 1469598103934665603ull;
    int hasId = 0, chunks = 0;
    if (outIdHash) *outIdHash = 0;
    if (outAudioHash) *outAudioHash = 0;
    if (outChunk35) *outChunk35 = NULL;
    if (outChunk35Len) *outChunk35Len = 0;
    if (!ev || len < 16) return 0;
    memcpy(&ver, ev, 4);
    if (ver < 5 || ver > 12) return 0;
    while (pos + 12 <= len) {
        uint32_t cid;
        uint64_t clen;
        memcpy(&cid, ev + pos, 4);
        memcpy(&clen, ev + pos + 4, 8);
        pos += 12;
        if (clen > (uint64_t)(len - pos)) return 0;
        const unsigned char *cp = ev + pos;
        size_t cn = (size_t)clen;
        chunks++;
        if (cid == 0x32 || cid == 0x33 || cid == 0x34 || cid == 0x36 || cid == 0x39 || cid == 0x3A) {
            hid = fnv64_update(hid, (const unsigned char *)&cid, 4);
            hid = fnv64_update(hid, cp, cn);
            haud = fnv64_update(haud, (const unsigned char *)&cid, 4);
            haud = fnv64_update(haud, cp, cn);
            hasId = 1;
        } else if (cid == 0x35) {
            if (outChunk35) *outChunk35 = cp;
            if (outChunk35Len) *outChunk35Len = cn;
            haud = fnv64_update(haud, (const unsigned char *)&cid, 4);
            haud = fnv64_update(haud, cp, cn);
        } else if (cid == 0x02 || cid == 0x1E || cid == 0x1F || cid == 0x20) {
            haud = fnv64_update(haud, (const unsigned char *)&cid, 4);
            haud = fnv64_update(haud, cp, cn);
        }
        // Intentionally skip 0x01 (Wrapper editor/window UI flags) and 0x37 (machine-specific DLL path)
        pos += cn;
    }
    if (chunks == 0) return 0;
    if (outIdHash) *outIdHash = hasId ? (hid ? hid : 1) : 0;
    if (outAudioHash) *outAudioHash = haud ? haud : 1;
    return 1;
}

typedef struct {
    char ev201[96];
    const unsigned char *ev213;
    size_t ev213Len;
} FstPlugInfo;

static void decode_ev201_ascii(const unsigned char *p, size_t n, char *out, int cap) {
    int o = 0;
    size_t i;
    if (!p || !n || cap < 2) { if (cap > 0) out[0] = 0; return; }
    if (n >= 4 && (n & 1) == 0 && p[1] == 0) {
        for (i = 0; i + 1 < n && o < cap - 1; i += 2) {
            uint16_t ch;
            memcpy(&ch, p + i, 2);
            if (!ch) break;
            if (ch >= 0x20 && ch < 0x7f) out[o++] = (char)ch;
        }
    } else {
        for (i = 0; i < n && o < cap - 1; i++) {
            if (!p[i]) break;
            if (p[i] >= 0x20 && p[i] < 0x7f) out[o++] = (char)p[i];
        }
    }
    out[o] = 0;
}

static int fst_plug_cb(void *ctx, int id, const unsigned char *p, size_t n, size_t at, size_t end) {
    FstPlugInfo *f = (FstPlugInfo *)ctx;
    (void)at; (void)end;
    if (id == 201 && !f->ev201[0]) decode_ev201_ascii(p, n, f->ev201, sizeof(f->ev201));
    else if (id == 213 && !f->ev213) { f->ev213 = p; f->ev213Len = n; }
    return 1;
}

static int fst_extract_plugin(const unsigned char *d, size_t n, FstPlugInfo *out) {
    memset(out, 0, sizeof(*out));
    return flp_walk(d, n, fst_plug_cb, out);
}

typedef struct {
    unsigned char *o;
    size_t n, cap;
    const unsigned char *d;
    const unsigned char *newEv213;
    size_t newEv213Len;
    int replaced;
} FstPatchCtx;

static int fst_patch_put(FstPatchCtx *c, const void *p, size_t n) {
    if (c->n + n > c->cap) {
        size_t nc = (c->n + n) * 2 + 1024;
        unsigned char *no = (unsigned char *)realloc(c->o, nc);
        if (!no) return 0;
        c->o = no; c->cap = nc;
    }
    memcpy(c->o + c->n, p, n);
    c->n += n;
    return 1;
}

static int fst_patch_cb(void *ctx, int id, const unsigned char *p, size_t n, size_t at, size_t end) {
    FstPatchCtx *c = (FstPatchCtx *)ctx;
    (void)p; (void)n;
    if (id == 213 && !c->replaced) {
        unsigned char b = 213;
        size_t v = c->newEv213Len;
        if (!fst_patch_put(c, &b, 1)) return 0;
        do {
            b = (unsigned char)(v & 0x7f);
            v >>= 7;
            if (v) b |= 0x80;
            if (!fst_patch_put(c, &b, 1)) return 0;
        } while (v);
        if (!fst_patch_put(c, c->newEv213, c->newEv213Len)) return 0;
        c->replaced = 1;
        return 1;
    }
    return fst_patch_put(c, c->d + at, end - at);
}

// Build a valid .fst in RAM by replacing ev213 inside a cached baseline .fst (<0.2ms, zero disk I/O).
static int fst_replace_ev213(const unsigned char *baseFst, size_t baseLen,
                             const unsigned char *newEv213, size_t newEv213Len,
                             unsigned char **outFst, size_t *outLen) {
    FstPatchCtx c;
    size_t start;
    *outFst = NULL; *outLen = 0;
    if (!baseFst || baseLen < 22 || memcmp(baseFst, "FLhd", 4) != 0 || !newEv213 || !newEv213Len) return 0;
    start = 8 + (size_t)(*(const uint32_t *)(baseFst + 4)) + 8;
    if (start > baseLen || memcmp(baseFst + start - 8, "FLdt", 4) != 0) return 0;
    memset(&c, 0, sizeof(c));
    c.d = baseFst;
    c.newEv213 = newEv213;
    c.newEv213Len = newEv213Len;
    if (!fst_patch_put(&c, baseFst, start) || !flp_walk(baseFst, baseLen, fst_patch_cb, &c) || !c.replaced) {
        free(c.o);
        return 0;
    }
    *(uint32_t *)(c.o + start - 4) = (uint32_t)(c.n - start);
    *outFst = c.o;
    *outLen = c.n;
    return 1;
}

static void unit_cache_plug_hashes_from_fst(Unit *u, const unsigned char *d, size_t n) {
    FstPlugInfo fi;
    if (!u || !d || !n) return;
    if (!fst_extract_plugin(d, n, &fi) || !fi.ev213 || !fi.ev213Len) {
        u->wrapIdHash = 0; u->plugStateHash = 0;
        return;
    }
    if (_stricmp(fi.ev201, "Fruity Wrapper") == 0) {
        uint64_t wid = 0;
        const unsigned char *c35 = NULL;
        size_t c35n = 0;
        if (wrapper_parse_ev213(fi.ev213, fi.ev213Len, &wid, NULL, &c35, &c35n)) {
            u->wrapIdHash = wid;
            u->plugStateHash = (c35 && c35n) ? fnv64(c35, c35n) : 0;
            return;
        }
    }
    u->wrapIdHash = 0;
    u->plugStateHash = fnv64(fi.ev213, fi.ev213Len);
}

// Hash of a saved .fst ignoring non-audio UI metadata:
// - skips FLhd header (contains project channel count)
// - skips ev212 (channel/plugin window position & open/close flags) and ev199 (FL version)
// - for Fruity Wrapper ev213, skips sub-chunk 0x01 (editor UI flags) and 0x37 (machine DLL path)
typedef struct { uint64_t h; int isWrapper; } StateHashCtx;
static int state_hash_cb(void *ctx, int id, const unsigned char *p, size_t n, size_t at, size_t end) {
    StateHashCtx *c = (StateHashCtx *)ctx;
    (void)at; (void)end;
    if (id == 212 || id == 199 || id == 145) return 1;
    if (id == 201) {
        char nm[64];
        decode_ev201_ascii(p, n, nm, sizeof(nm));
        c->isWrapper = (_stricmp(nm, "Fruity Wrapper") == 0);
    }
    if (id == 213 && c->isWrapper) {
        uint64_t haud = 0;
        if (wrapper_parse_ev213(p, n, NULL, &haud, NULL, NULL) && haud) {
            uint32_t tag = 213;
            c->h = fnv64_update(c->h, (const unsigned char *)&tag, 4);
            c->h = fnv64_update(c->h, (const unsigned char *)&haud, 8);
            return 1;
        }
    }
    {
        uint32_t tag = (uint32_t)id;
        uint32_t ln = (uint32_t)n;
        c->h = fnv64_update(c->h, (const unsigned char *)&tag, 4);
        c->h = fnv64_update(c->h, (const unsigned char *)&ln, 4);
        c->h = fnv64_update(c->h, p, n);
    }
    return 1;
}

static uint64_t state_hash(const unsigned char *d, size_t n) {
    StateHashCtx c;
    c.h = 1469598103934665603ull;
    c.isWrapper = 0;
    if (d && n >= 22 && memcmp(d, "FLhd", 4) == 0 && flp_walk(d, n, state_hash_cb, &c))
        return c.h ? c.h : 1;
    if (n > 14 && memcmp(d, "FLhd", 4) == 0) return fnv64(d + 14, n - 14);
    return fnv64(d, n);
}

// Main thread: resolve which active plugin unit owns HWND h (checking TFruityPlug->EditorHandle +0x18).
static int find_unit_by_hwnd(HWND h, int *outUnit, int *outA, int *outB) {
    void **items = NULL;
    int nch, nm, i, t, s;
    if (!h || !IsWindow(h)) return 0;
    nch = chan_list(&items);
    for (i = 0; items && i < nch; i++) {
        void *intf = NULL, *plug = NULL;
        if (!g_chU[i].inst) continue;
        if (!plug_acquire(items[i], &intf, &plug)) continue;
        HWND ed = plug_editor_hwnd(plug);
        plug_release(&intf);
        if (ed) {
            HWND par = GetParent(ed);
            if (h == ed || IsChild(ed, h) ||
                (par && par != g_mainForm && (h == par || IsChild(par, h)))) {
                *outUnit = U_CH; *outA = i; *outB = 0;
                return 1;
            }
        }
    }
    nm = mix_count();
    for (t = 0; t < nm; t++) {
        for (s = 0; s < MAX_FX_SLOTS; s++) {
            void *intf = NULL, *plug = NULL;
            if (!g_fxU[t][s].inst) continue;
            if (!plug_acquire(fx_obj(t, s), &intf, &plug)) continue;
            HWND ed = plug_editor_hwnd(plug);
            plug_release(&intf);
            if (ed) {
                HWND par = GetParent(ed);
                if (h == ed || IsChild(ed, h) ||
                    (par && par != g_mainForm && (h == par || IsChild(par, h)))) {
                    *outUnit = U_FX; *outA = t; *outB = s;
                    return 1;
                }
            }
        }
    }
    return 0;
}

static int hwnd_is_non_plugin_fl_window(HWND h) {
    char cls[64];
    while (h) {
        if (h == g_mainForm) return 1;
        cls[0] = 0;
        GetClassNameA(h, cls, sizeof(cls));
        if (strcmp(cls, "TStepSeqForm") == 0 || strcmp(cls, "TFXForm") == 0 ||
            strcmp(cls, "TBrowserForm") == 0 || strcmp(cls, "TFruityLoopsMainForm") == 0)
            return 1;
        if (strcmp(cls, "TPluginForm") == 0) return 0;
        h = GetParent(h);
    }
    return 0;
}

static unsigned char *read_file(const char *path, size_t *n) {
    FILE *f = NULL;
    if (n) *n = 0;
    if (fopen_s(&f, path, "rb") != 0 || !f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    unsigned char *buf = (unsigned char *)malloc(sz > 0 ? (size_t)sz : 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = sz > 0 ? fread(buf, 1, (size_t)sz, f) : 0;
    fclose(f);
    if (n) *n = got;
    return buf;
}

static char *tmp_path(const char *tag) {
    char *p = (char *)malloc(MAX_PATH);
    sprintf_s(p, MAX_PATH, "%s\\%s_%ld.fst", g_tmpDir, tag, InterlockedIncrement(&g_tmpSeq));
    return p;
}

// Save a unit's full state with FL's preset saver. Main thread only.
// Returns malloc'd bytes (caller frees) or NULL (empty slot / failure).
static unsigned char *unit_save(int unit, int a, int b, size_t *n) {
    void *obj = unit_obj(unit, a, b);
    if (!obj) return NULL;
    if (unit == U_FX && !plugin_inst(obj)) return NULL;     // never save an empty slot
    char path[MAX_PATH];
    sprintf_s(path, sizeof(path), "%s\\snap.fst", g_tmpDir);
    DeleteFileA(path);
    wchar_t *w = dstr_new(path);
    int r = -1;
    __try { r = g_savePreset(w, unit_mask(unit), obj, 1); }
    __except (EXCEPTION_EXECUTE_HANDLER) { logmsg("SAVE faulted unit=%d %d/%d", unit, a, b); r = -1; }
    dstr_free(w);
    if (r != 0) return NULL;
    return read_file(path, n);
}

static void b64enc(const unsigned char *in, int n, char *out);

// Serialize {"unit":"ch","ch":i | "unit":"fx","trk":t,"slot":s, "data":"<b64>"} fields.
static char *unit_json_fields(int unit, int a, int b, const unsigned char *data, size_t n) {
    size_t cap = 96 + (n + 2) / 3 * 4 + 1;
    char *j = (char *)malloc(cap);
    int o = unit == U_CH ? sprintf_s(j, cap, "\"unit\":\"ch\",\"ch\":%d,\"data\":\"", a)
                         : sprintf_s(j, cap, "\"unit\":\"fx\",\"trk\":%d,\"slot\":%d,\"data\":\"", a, b);
    b64enc(data, (int)n, j + o);
    strcat_s(j, cap, "\"");
    return j;
}

static void send_unit_at(const char *kind, int unit, int a, int b, int at, const unsigned char *data, size_t n, const char *key) {
    char *f = unit_json_fields(unit, a, b, data, n);
    size_t cap = strlen(f) + 160;
    char *m = (char *)malloc(cap);
    if (key) sprintf_s(m, cap, "{\"t\":\"op\",\"op\":{\"kind\":\"%s\",\"key\":\"%s\",%s}}", kind, key, f);
    else if (at >= 0) sprintf_s(m, cap, "{\"t\":\"op\",\"op\":{\"kind\":\"%s\",\"at\":%d,%s}}", kind, at, f);
    else sprintf_s(m, cap, "{\"t\":\"op\",\"op\":{\"kind\":\"%s\",%s}}", kind, f);
    ws_send_samples(m, data, n);         // lists (and uploads) the samples the state uses
    free(f);
    logmsg("PLUG sent %s unit=%s %d/%d at=%d (%zu bytes)", kind, unit == U_CH ? "ch" : "fx", a, b, at, n);
}

// key: the plugin lock the op is sent under (NULL = none); the server drops it if a peer holds it.
static void send_unit(const char *kind, int unit, int a, int b, const unsigned char *data, size_t n, const char *key) {
    send_unit_at(kind, unit, a, b, -1, data, n, key);
}

static void do_snap(const QItem *it) {
    int unit = it->unit, a = it->a, b = it->b, mode = it->mode;
    Unit *u;
    size_t n = 0;
    unsigned char *d = NULL;
    DWORD now = GetTickCount();

    if (mode == SNAP_FOCUSED_FAST) {
        HWND fh = g_lastPlugHwnd ? g_lastPlugHwnd : g_focusHwnd;
        if (find_unit_by_hwnd(fh, &unit, &a, &b)) {
            InterlockedExchange(&g_focusedUnit, unit);
            InterlockedExchange(&g_focusedA, a);
            InterlockedExchange(&g_focusedB, b);
        } else {
            if (fh && hwnd_is_non_plugin_fl_window(fh)) return;
            unit = (int)g_focusedUnit; a = (int)g_focusedA; b = (int)g_focusedB;
            if (unit != U_CH && unit != U_FX) return;
        }
        u = unit_ptr(unit, a, b);
        if (!u || (unit == U_FX && !u->inst)) return;
        if (u->lastAct || u->identAt || u->addAt || u->addPend || u->baselineAt ||
            (u->suppressUntil && (LONG)(now - u->suppressUntil) < 0)) return;
        mode = u->hash ? SNAP_IF_DIFF : SNAP_BASELINE;
    } else {
        u = unit_ptr(unit, a, b);
        if (!u) return;
    }

    // Fast in-memory plugin state path (zero disk I/O, zero "Saving..." dialog):
    // Used for SNAP_IF_DIFF and SNAP_BASELINE when this unit already has a live TFruityPlug.
    if ((mode == SNAP_IF_DIFF || mode == SNAP_BASELINE) && u->inst) {
        void *obj = unit_obj(unit, a, b);
        void *intf = NULL, *plug = NULL;
        if (obj && plug_acquire(obj, &intf, &plug)) {
            char pname[64] = "";
            unsigned char *ev213 = NULL;
            size_t ev213Len = 0;
            DWORD tSave0 = GetTickCount();
            int gotName = plug_get_name(plug, pname, sizeof(pname));
            int isWrap = gotName && (_stricmp(pname, "Fruity Wrapper") == 0);
            int saved = plug_save_mem(plug, &ev213, &ev213Len);
            DWORD saveEnd = GetTickCount();
            plug_release(&intf);
            u->lastSaveMs = saveEnd - tSave0;
            u->lastSweepAt = saveEnd;
            if (saved && ev213 && ev213Len) {
                uint64_t newWrapId = 0, newStateHash = 0;
                int parsed = 1;
                if (isWrap) {
                    const unsigned char *c35 = NULL;
                    size_t c35n = 0;
                    if (wrapper_parse_ev213(ev213, ev213Len, &newWrapId, NULL, &c35, &c35n) && c35 && c35n) {
                        newStateHash = fnv64(c35, c35n);
                    } else parsed = 0;
                } else {
                    newStateHash = fnv64(ev213, ev213Len);
                }
                if (parsed && newStateHash) {
                    if (mode == SNAP_IF_DIFF && u->plugStateHash && newStateHash == u->plugStateHash &&
                        (!isWrap || !u->wrapIdHash || newWrapId == u->wrapIdHash)) {
                        // Nothing changed in the plugin audio state — zero disk I/O, zero network.
                        free(ev213);
                        return;
                    }
                    // Patch the cached agreed .fst in RAM instead of calling g_savePreset!
                    unsigned char *baseFst = NULL, *patched = NULL;
                    size_t baseLen = 0, patchedLen = 0;
                    if (plug_agreed_copy(unit, a, b, &baseFst, &baseLen)) {
                        if (fst_replace_ev213(baseFst, baseLen, ev213, ev213Len, &patched, &patchedLen)) {
                            d = patched;
                            n = patchedLen;
                        }
                        free(baseFst);
                    }
                    free(ev213);
                } else {
                    free(ev213);
                }
            } else {
                free(ev213);
            }
        }
    }

    if (!d) {
        DWORD tSave0 = GetTickCount();
        d = unit_save(unit, a, b, &n);
        DWORD saveEnd = GetTickCount();
        u->lastSaveMs = saveEnd - tSave0;
        u->lastSweepAt = saveEnd;
    }
    if (!d) {
        if (mode == SNAP_ADD && u->addPend) {
            logmsg("PLUG chan.add save failed for ch %d; clearing addPend", a);
            u->addPend = 0;
        }
        return;
    }
    uint64_t h = state_hash(d, n);
    now = GetTickCount();
    // Provenance: a state goes out only if the local user acted in a relevant window since
    // this unit's baseline. Clicking in the Playlist/Piano roll no longer triggers unrelated
    // VST/FX plugin reloads (which spammed popups on analyzers/LFO plugins). Native FL
    // non-plugin channels (Automation Clips, Samplers) get checked after Playlist edits.
    int autoInPl = (unit == U_CH && !u->inst && g_lastPlInput && (LONG)(g_lastPlInput - u->baseAt) > 0);
    int userSince = autoInPl || (g_lastPlugInput && (LONG)(g_lastPlugInput - u->baseAt) > 0);
    int send = 0;
    char key[32];
    switch (mode) {
    case SNAP_IF_DIFF:
        if (u->hash && h != u->hash) {
            plug_diff_log(unit, a, b, d, n);
            if (u->baselineAt) logmsg("PLUG remote change absorbed unit=%s %d/%d", unit == U_CH ? "ch" : "fx", a, b);
            else if (userSince) send = 1;
            else logmsg("PLUG drift absorbed unit=%s %d/%d (no local input)", unit == U_CH ? "ch" : "fx", a, b);
        }
        break;
    case SNAP_FORCE:   send = 1; break;   // identity changed: always
    case SNAP_ADD: {
        void **items; int nch = chan_list(&items), j, pend = 0, targetAt = 0;
        if (!items || a < 0 || a >= nch) { u->addPend = 0; free(d); return; }
        for (j = 0; j < nch; j++) {
            if (g_chU[j].addPend) pend++;
            else if (j < a) targetAt++;
        }
        int peerCh = nch - pend;
        if (peerCh < 0) peerCh = 0;
        if (targetAt > peerCh) targetAt = peerCh;
        u->addPend = 0;
        u->inst = plugin_inst(items[a]);
        send_unit_at("chan.add", U_CH, peerCh, 0, targetAt == peerCh ? -1 : targetAt, d, n, NULL);
        // Ensure exact channel name (e.g. Make unique "#2") & color reach peers after chan.add.
        enqueue_unit(T_METASNAP, M_CHAN, a, 0, 1, NULL);
        break;
    }
    default: break;
    }
    if (send) {
        if (!plug_lock_send(unit, a, b, key, sizeof(key))) {
            // someone else is editing this plugin: put back the state everyone agreed on
            free(d);
            plug_revert_state(unit, a, b);
            return;
        }
        send_unit("plug.state", unit, a, b, d, n, key);
    }
    plug_agreed_set(unit, a, b, d, n);
    unit_cache_plug_hashes_from_fst(u, d, n);
    u->hash = h;
    u->baseAt = now;
    free(d);
}

static void do_load(const QItem *it) {
    Unit *u = unit_ptr(it->unit, it->a, it->b);
    void *obj = unit_obj(it->unit, it->a, it->b);
    if (!u || !obj) { if (u) u->suppressUntil = GetTickCount(); logmsg("LOAD: no target unit=%d %d/%d", it->unit, it->a, it->b); return; }
    size_t n = 0;
    unsigned char *in = read_file(it->path, &n);
    uint64_t hin = in ? state_hash(in, n) : 0;
    if (in) plug_agreed_set(it->unit, it->a, it->b, in, n);   // what a plugin-lock revert restores
    if (it->mode == 1) {                         // join: skip units that are already identical
        size_t m = 0;
        unsigned char *own = unit_save(it->unit, it->a, it->b, &m);
        uint64_t hown = own ? state_hash(own, m) : 0;
        free(own);
        if (hown && hown == hin) {
            u->hash = hown;
            unit_cache_plug_hashes_from_fst(u, in, n);
            u->suppressUntil = GetTickCount();
            free(in);
            return;
        }
    }
    u->identAt = 0; u->lastAct = 0; u->burst = 0;

    // Fast-Path In-Place preset load (live updates only, same plugin already open):
    // - Fruity Wrapper (VST2/VST3/CLAP): SaveRestoreState(stm(chunk35), Save=2) -> zero teardown/reopen!
    // - Native FL plugins (FLEX, Sakura, Sytrus, ...): SaveRestoreState(stm(ev213), Save=0) in RAM!
    int fastLoaded = 0;
    int r = -1;
    const char *fastSkip = NULL;
    if (it->mode == 0 && in && n >= 22) {
        FstPlugInfo fi;
        void *intf = NULL, *plug = NULL;
        if (!fst_extract_plugin(in, n, &fi) || !fi.ev213 || fi.ev213Len == 0) {
            fastSkip = "no_fst_plug";
        } else if (!plug_acquire(obj, &intf, &plug)) {
            fastSkip = "no_plug_intf";
        } else {
            char curName[64] = "";
            int gotName = plug_get_name(plug, curName, sizeof(curName));
            uint64_t inWrapId = 0;
            const unsigned char *c35 = NULL;
            size_t c35n = 0;
            int isWrap = (_stricmp(fi.ev201, "Fruity Wrapper") == 0) ||
                         (!fi.ev201[0] && wrapper_parse_ev213(fi.ev213, fi.ev213Len, &inWrapId, NULL, &c35, &c35n) && inWrapId && c35 && c35n > 0);
            if (isWrap) {
                if (!inWrapId && (!wrapper_parse_ev213(fi.ev213, fi.ev213Len, &inWrapId, NULL, &c35, &c35n) || !inWrapId || !c35 || c35n == 0)) {
                    fastSkip = "bad_in_wrapper_tlv";
                } else {
                    uint64_t curWrapId = (u->inst == intf) ? u->wrapIdHash : 0;
                    uint64_t curStateHash = (u->inst == intf) ? u->plugStateHash : 0;
                    if (!curWrapId) {
                        unsigned char *curEv = NULL;
                        size_t curEvLen = 0;
                        if (plug_save_mem(plug, &curEv, &curEvLen)) {
                            const unsigned char *curC35 = NULL;
                            size_t curC35n = 0;
                            wrapper_parse_ev213(curEv, curEvLen, &curWrapId, NULL, &curC35, &curC35n);
                            if (curC35 && curC35n) curStateHash = fnv64(curC35, curC35n);
                            free(curEv);
                        }
                    }
                    if (!curWrapId || curWrapId != inWrapId) {
                        fastSkip = "wrapper_id_diff";
                    } else {
                        uint64_t inC35Hash = fnv64(c35, c35n);
                        DWORD t0 = GetTickCount();
                        if (plug_load_mem(plug, c35, c35n, 2)) {
                            DWORD dt = GetTickCount() - t0;
                            fastLoaded = 1; r = 0;
                            u->wrapIdHash = inWrapId;
                            u->plugStateHash = inC35Hash;
                            u->hash = hin;
                            logmsg("PLUG fast-load (Wrapper Save=2) unit=%s %d/%d [%s] (%zu bytes, %lu ms)",
                                   it->unit == U_CH ? "ch" : "fx", it->a, it->b, curName[0] ? curName : "VST", c35n, dt);
                        } else {
                            fastSkip = "mem_load_failed";
                        }
                    }
                }
            } else if (fi.ev201[0] && gotName && _stricmp(fi.ev201, curName) == 0) {
                uint64_t inStateHash = fnv64(fi.ev213, fi.ev213Len);
                DWORD t0 = GetTickCount();
                if (plug_load_mem(plug, fi.ev213, fi.ev213Len, 0)) {
                    DWORD dt = GetTickCount() - t0;
                    fastLoaded = 1; r = 0;
                    u->wrapIdHash = 0;
                    u->plugStateHash = inStateHash;
                    u->hash = hin;
                    logmsg("PLUG fast-load (Native Save=0) unit=%s %d/%d [%s] (%zu bytes, %lu ms)",
                           it->unit == U_CH ? "ch" : "fx", it->a, it->b, curName, fi.ev213Len, dt);
                } else {
                    fastSkip = "native_load_failed";
                }
            } else {
                fastSkip = gotName ? "native_name_diff" : "no_cur_name";
            }
            if (!fastLoaded && fastSkip) {
                logmsg("PLUG fast-load skip unit=%s %d/%d reason=%s (ev201=%s cur=%s)",
                       it->unit == U_CH ? "ch" : "fx", it->a, it->b, fastSkip, fi.ev201, curName);
                fastSkip = NULL;
            }
            plug_release(&intf);
        }
        if (!fastLoaded && fastSkip) {
            logmsg("PLUG fast-load skip unit=%s %d/%d reason=%s",
                   it->unit == U_CH ? "ch" : "fx", it->a, it->b, fastSkip);
        }
    }

    if (!fastLoaded) {
        wchar_t *w = dstr_new(it->path);
        __try { r = g_loadPreset(w, unit_mask(it->unit), obj, 0); }
        __except (EXCEPTION_EXECUTE_HANDLER) { logmsg("LOAD faulted unit=%d %d/%d", it->unit, it->a, it->b); }
        dstr_free(w);
        if (in && n) unit_cache_plug_hashes_from_fst(u, in, n);
        else { u->wrapIdHash = 0; u->plugStateHash = 0; }
    }
    free(in);

    u->inst = plugin_inst(obj);                 // ours: the structure scan must not report it back
    unit_reset_volatile_params(it->unit, it->a, it->b);
    drop_queued_unit_params(it->unit, it->a, it->b);
    // The load moved this unit's params; take them as the new truth right away
    // (instead of ignoring local edits for seconds), plus a short window for
    // plugins that update params asynchronously after a state load.
    {
        int i, k = 0, un, ua, ub;
        for (i = 0; i < g_nslot; i++) {
            Slot *s = &g_slots[i];
            if (!unit_of_id(s->id, &un, &ua, &ub) || un != it->unit || ua != it->a || ub != it->b) continue;
            EnterCriticalSection(&g_slotLock);
            s->last = read_value(s->id);
            InterlockedIncrement(&s->gen);
            LeaveCriticalSection(&g_slotLock);
            k++;
        }
        DWORD now = GetTickCount();
        u->suppressUntil = now + SUPPRESS_MS;
        u->absorbUntil = now + ABSORB_MS;
        u->baseAt = now + REBASE_MS;
        u->baselineAt = now + REBASE_MS;
        u->lastSweepAt = now + 1200;
        (void)k;
    }
    if (!fastLoaded)
        logmsg("PLUG applied unit=%s %d/%d ret=%d", it->unit == U_CH ? "ch" : "fx", it->a, it->b, r);
}

static void units_shift_after_delete(int idx, int n) {
    int i;
    for (i = idx; i + 1 < n && i + 1 < MAX_CH; i++) g_chU[i] = g_chU[i + 1];
    if (n - 1 >= 0 && n - 1 < MAX_CH) memset(&g_chU[n - 1], 0, sizeof(Unit));
    for (i = idx; i < MAX_CH; i++) {
        g_chanPlugN[i] = 0;          // param ranges re-probed by rescan
        g_chU[i].hash = 0;           // saved state is index-dependent: re-baseline, don't send
    }
    plug_agreed_reset(1, 0);
    InterlockedIncrement(&g_structGen);
}

static void known_from_list(void) {
    void **items; int n = chan_list(&items), i;
    for (i = 0; i < n; i++) g_chKnown[i] = items[i];
    g_nChKnown = n;
}

static int index_of(void **list, int n, void *o);

static volatile DWORD g_lastStructOpAt = 0;

static int struct_sync_busy(DWORD now) {
    int i;
    if (g_lastStructOpAt && now - g_lastStructOpAt < 5000) return 1;
    for (i = 0; i < MAX_CH; i++) {
        if (g_chU[i].addPend) return 1;
    }
    EnterCriticalSection(&g_qLock);
    for (i = g_qh; i != g_qt; i = (i + 1) % QCAP) {
        if (g_q[i].type == T_ADDCH || g_q[i].type == T_DELCH || g_q[i].type == T_LOAD) {
            LeaveCriticalSection(&g_qLock);
            return 1;
        }
    }
    LeaveCriticalSection(&g_qLock);
    return 0;
}

static void do_addch(const QItem *it) {
    g_lastStructOpAt = GetTickCount();
    void **items; int n = chan_list(&items), i;
    int target = it->b;   // -1 or >= n = append at end; 0..n-1 = insert at position (Make unique / Clone / Insert)
    if (n != it->a || n >= MAX_CH) {
        logmsg("chan.add: expected index %d but have %d channels (max %d); skipped", it->a, n, MAX_CH);
        if (it->path) { DeleteFileA(it->path); free(it->path); }
        return;
    }
    void *obj = NULL;
    __try { obj = g_addChannel(-1, 0, 1); } __except (EXCEPTION_EXECUTE_HANDLER) { obj = NULL; }
    if (!obj) {
        logmsg("chan.add: AddChannel failed");
        if (it->path) { DeleteFileA(it->path); free(it->path); }
        return;
    }
    if (target >= 0 && target < n) {
        void **filt = NULL;
        int nf = 0, j, moved = 0, nm;
        static unsigned char sel[MAX_CH];
        nm = chan_list(&items);
        if (items && nm == n + 1 && items[n] == obj) {
            void *moveObj = NULL; int arg = -1;
            __try {
                moveObj = **(void ***)(g_flBase + (MOVEOBJ_VA - IMG_BASE));
                arg = **(int **)(g_flBase + (MOVEARG_VA - IMG_BASE));
                for (i = 0; i < nm; i++) sel[i] = *((unsigned char *)items[i] + CH_SELECTED);
                nf = chan_list_filtered(&filt);
                j = filt ? index_of(filt, nf, obj) : -1;
                if (j >= 0) {
                    int goal = 0;
                    for (i = 0; i < target; i++) if (index_of(filt, nf, items[i]) >= 0) goal++;
                    while (j > goal) {
                        int k, j2;
                        for (k = 0; k < nf; k++) *((unsigned char *)filt[k] + CH_SELECTED) = (unsigned char)(k == j);
                        g_moveChans(moveObj, MOVE_UP, arg, MOVE_FLAGS);
                        moved++;
                        nf = chan_list_filtered(&filt);
                        j2 = filt ? index_of(filt, nf, obj) : -1;
                        if (j2 != j - 1) { logmsg("chan.add: move did not take (%d -> %d); stopping", j, j2); break; }
                        j = j2;
                    }
                } else {
                    logmsg("chan.add: new channel not in current filter group; kept at index %d", n);
                }
                nm = chan_list(&items);
                for (i = 0; i < nm && i < n + 1; i++) *((unsigned char *)items[i] + CH_SELECTED) = sel[i];
            } __except (EXCEPTION_EXECUTE_HANDLER) { logmsg("chan.add: move faulted after %d moves", moved); }
        }
        nm = chan_list(&items);
        int actual = items ? index_of(items, nm, obj) : -1;
        if (actual < 0 || actual > n) actual = n;
        for (i = n; i > actual; i--) {
            g_chU[i] = g_chU[i - 1];
            g_chU[i].hash = 0; g_chU[i].identAt = 0; g_chU[i].lastAct = 0; g_chU[i].burst = 0;
            g_chanPlugN[i] = 0;
        }
        memset(&g_chU[actual], 0, sizeof(Unit));
        g_chU[actual].absorbUntil = GetTickCount() + SUPPRESS_MS + SETTLE_IDENT_MS;
        known_from_list();
        plug_agreed_reset(1, 0);
        notes_rebaseline();
        InterlockedIncrement(&g_structGen);
        logmsg("CHAN inserted index %d (remote, requested %d, moved %d)", actual, target, moved);
        {
            QItem lq; memset(&lq, 0, sizeof(lq));
            unit_load_pending(U_CH, actual, 0);
            lq.type = T_LOAD; lq.unit = U_CH; lq.a = actual; lq.b = 0; lq.mode = 0; lq.path = it->path;
            enqueue_front(&lq);
        }
        return;
    }
    known_from_list();
    memset(&g_chU[it->a], 0, sizeof(Unit));
    g_chU[it->a].absorbUntil = GetTickCount() + SUPPRESS_MS + SETTLE_IDENT_MS;
    logmsg("CHAN added index %d (remote)", it->a);
    {
        QItem lq; memset(&lq, 0, sizeof(lq));
        unit_load_pending(U_CH, it->a, 0);
        lq.type = T_LOAD; lq.unit = U_CH; lq.a = it->a; lq.b = 0; lq.mode = 0; lq.path = it->path;
        enqueue_front(&lq);    // run before any subsequent queued clip/order/meta op
    }
}

static void do_delch(const QItem *it) {
    g_lastStructOpAt = GetTickCount();
    void **items; int n = chan_list(&items);
    if (it->a < 0 || it->a >= n) { logmsg("chan.del: index %d out of range (%d)", it->a, n); return; }
    __try { g_delChannel((unsigned)it->a, 0, DELCHAN_FLAGS); } __except (EXCEPTION_EXECUTE_HANDLER) { logmsg("chan.del faulted"); }
    units_shift_after_delete(it->a, n);
    known_from_list();
    notes_rebaseline();
    logmsg("CHAN deleted index %d (remote)", it->a);
}

// Channels changed places: carry each channel's unit bookkeeping (plugin identity etc.)
// along to its new index. Saved channel state embeds the index, so moved channels
// re-baseline their hash silently; their param ranges are re-probed and every param
// is re-read without being sent (g_structGen) -- the values moved with the channels.
static void units_permute(const int *from, int n) {
    static Unit old[MAX_CH];
    int i;
    memcpy(old, g_chU, sizeof(Unit) * (size_t)n);
    for (i = 0; i < n; i++) {
        g_chU[i] = old[from[i]];
        if (from[i] != i) {
            g_chU[i].hash = 0; g_chU[i].identAt = 0; g_chU[i].lastAct = 0; g_chU[i].burst = 0;
            g_chanPlugN[i] = 0;
        }
    }
    plug_agreed_reset(1, 0);
    InterlockedIncrement(&g_structGen);
}

// Remove the effect from a mixer slot the way FL's slot menu "Delete" does: load the
// "(delete) effect" preset into it. Main thread.
static void do_fxclear(const QItem *it) {
    Unit *u = unit_ptr(U_FX, it->a, it->b);
    void *obj = fx_obj(it->a, it->b);
    if (!u || !obj || !plugin_inst(obj)) return;              // already empty
    wchar_t *w = dstr_new(g_fxDeletePreset);
    int r = -1;
    __try { r = g_loadPreset(w, MASK_FX, obj, 0); }
    __except (EXCEPTION_EXECUTE_HANDLER) { logmsg("FX clear faulted %d/%d", it->a, it->b); }
    dstr_free(w);
    memset(u, 0, sizeof(Unit));
    plug_agreed_set(U_FX, it->a, it->b, NULL, 0);
    u->inst = plugin_inst(obj);
    u->absorbUntil = GetTickCount() + ABSORB_MS;
    logmsg("PLUG cleared fx %d/%d (remote) ret=%d%s", it->a, it->b, r, u->inst ? " BUT SLOT STILL OCCUPIED" : "");
}

// Join: slots the leader has empty (absent from plug.full) must be empty here too.
static void do_fxsync(const QItem *it) {
    const unsigned char *keep = (const unsigned char *)it->order;
    int t, s, n = 0, nm = mix_count();
    for (t = 0; t < nm; t++)
        for (s = 0; s < MAX_FX_SLOTS; s++) {
            if (keep[t * MAX_FX_SLOTS + s] || !plugin_inst(fx_obj(t, s))) continue;
            enqueue_unit(T_FXCLEAR, U_FX, t, s, 0, NULL);
            n++;
        }
    if (n) logmsg("PLUG join: clearing %d effect slots the leader has empty", n);
}

static int index_of(void **list, int n, void *o) {
    int i;
    for (i = 0; i < n; i++) if (list[i] == o) return i;
    return -1;
}

// Remote reorder: rebuild the peer's order with FL's own "move selected up", one
// channel at a time (select only it, move, repeat), then restore our selection.
// Works on the rack's filter-group list like FL does; channels outside the group
// must stay where they are.
static void do_order(const QItem *it) {
    int n = it->order[0], i, j, steps = 0;
    const int *from = it->order + 1;
    void **items, **filt;
    static void *M[MAX_CH], *T[MAX_CH], *D[MAX_CH];
    static unsigned char sel[MAX_CH];
    int nm = chan_list(&items);
    if (!items || nm != n || g_nChKnown != n) { logmsg("chan.order: have %d channels (known %d), peer %d; skipped", nm, g_nChKnown, n); return; }
    {
        unsigned char seen[MAX_CH] = { 0 };
        for (i = 0; i < n; i++) {
            if (from[i] < 0 || from[i] >= n || seen[from[i]]) { logmsg("chan.order: not a permutation; skipped"); return; }
            seen[from[i]] = 1;
        }
    }
    for (i = 0; i < n; i++) { M[i] = items[i]; T[i] = items[from[i]]; }
    int nf = chan_list_filtered(&filt), nd = 0;
    if (!filt) return;
    for (i = 0; i < n; i++) {
        int inF = index_of(filt, nf, M[i]) >= 0;
        if (!inF && T[i] != M[i]) { logmsg("chan.order: channel %d is outside the rack's filter group; skipped", i); return; }
        if (index_of(filt, nf, T[i]) >= 0) D[nd++] = T[i];
    }
    if (nd != nf) { logmsg("chan.order: filter list mismatch (%d vs %d); skipped", nd, nf); return; }
    void *obj = NULL; int arg = -1;
    __try {
        obj = **(void ***)(g_flBase + (MOVEOBJ_VA - IMG_BASE));
        arg = **(int **)(g_flBase + (MOVEARG_VA - IMG_BASE));
        for (i = 0; i < n; i++) sel[i] = *((unsigned char *)M[i] + CH_SELECTED);
        for (i = 0; i < nd; i++) {
            nf = chan_list_filtered(&filt);
            j = index_of(filt, nf, D[i]);
            while (j > i) {
                int k, j2;
                for (k = 0; k < nf; k++) *((unsigned char *)filt[k] + CH_SELECTED) = (unsigned char)(k == j);
                g_moveChans(obj, MOVE_UP, arg, MOVE_FLAGS);
                steps++;
                nf = chan_list_filtered(&filt);
                j2 = index_of(filt, nf, D[i]);
                if (j2 != j - 1) { logmsg("chan.order: move did not take (%d -> %d); stopping", j, j2); i = nd; break; }
                j = j2;
            }
        }
        for (i = 0; i < n; i++) *((unsigned char *)M[i] + CH_SELECTED) = sel[i];
    } __except (EXCEPTION_EXECUTE_HANDLER) { logmsg("chan.order faulted after %d moves", steps); }
    nm = chan_list(&items);
    int ok = nm == n;
    for (i = 0; ok && i < n; i++) ok = items[i] == T[i];
    if (ok) units_permute(from, n);
    else {
        // out of step with the peer's order: keep our bookkeeping consistent with what FL has
        for (i = 0; i < nm; i++) { g_chU[i].hash = 0; g_chU[i].inst = plugin_inst(items[i]); g_chanPlugN[i] = 0; }
        plug_agreed_reset(1, 0);
        InterlockedIncrement(&g_structGen);
    }
    known_from_list();
    notes_rebaseline();
    logmsg("CHAN reordered (remote): %d moves, %s", steps, ok ? "order matches" : "ORDER MISMATCH");
}

// Compare FL's channel list and plugin instances with what we knew.
static void do_struct(void) {
    void **items; int n = chan_list(&items), i, t, s;
    DWORD now = GetTickCount();
    if (!items) return;
    if (g_nChKnown < 0) {
        known_from_list();
        for (i = 0; i < n; i++) g_chU[i].inst = plugin_inst(items[i]);
        for (t = 0; t < mix_count(); t++)
            for (s = 0; s < MAX_FX_SLOTS; s++) g_fxU[t][s].inst = plugin_inst(fx_obj(t, s));
        return;
    }
    if (g_nChKnown > 0) {
        // Every known channel gone (project load/new/close): not a series of deletes.
        int k, j, common = 0;
        for (k = 0; k < g_nChKnown && !common; k++)
            for (j = 0; j < n; j++) if (items[j] == g_chKnown[k]) { common = 1; break; }
        if (!common) { proj_begin("channel list replaced"); return; }
    }
    if (closing_now()) return;
    int prefixSame = 1;
    for (i = 0; i < n && i < g_nChKnown; i++) if (items[i] != g_chKnown[i]) { prefixSame = 0; break; }
    if (n > g_nChKnown && prefixSame) {
        for (i = g_nChKnown; i < n; i++) {
            memset(&g_chU[i], 0, sizeof(Unit));
            g_chU[i].addAt = now;
            g_chU[i].addPend = 1;
            logmsg("CHAN appended locally: index %d", i);
        }
        known_from_list();
    } else if (n != g_nChKnown || !prefixSame) {
        // Collect surviving known channels and delete removed ones (highest index first).
        static void *kept[MAX_CH];
        static Unit  keptU[MAX_CH];
        int k, j, nKept = 0, deleted = 0, nAdded = 0, anyPend = 0;
        for (k = 0; k < g_nChKnown; k++) {
            for (j = 0; j < n && items[j] != g_chKnown[k]; j++) {}
            if (j < n) { kept[nKept] = g_chKnown[k]; keptU[nKept] = g_chU[k]; nKept++; }
        }
        for (k = g_nChKnown - 1; k >= 0; k--) {
            for (j = 0; j < n && items[j] != g_chKnown[k]; j++) {}
            if (j == n) {
                if (g_chU[k].addPend) {
                    logmsg("CHAN deleted locally before chan.add sent: index %d (local only)", k);
                } else {
                    int peerIdx = 0;
                    for (j = 0; j < k; j++) if (!g_chU[j].addPend) peerIdx++;
                    char m[96];
                    struct_lock_pulse("struct:chans", 1);
                    sprintf_s(m, sizeof(m), "{\"t\":\"op\",\"op\":{\"kind\":\"chan.del\",\"ch\":%d}}", peerIdx);
                    ws_send(m);
                    struct_lock_pulse("struct:chans", 0);
                    logmsg("CHAN deleted locally: index %d (peer %d, sent)", k, peerIdx);
                }
                deleted++;
            }
        }
        for (i = 0; i < n; i++) {
            int oldIdx = index_of(kept, nKept, items[i]);
            if (oldIdx < 0) nAdded++;
            else if (keptU[oldIdx].addPend) anyPend = 1;
        }
        if (nAdded > 0) {
            // One or more channels inserted (mid-list or appended), possibly alongside deletes.
            // Keep each surviving channel's Unit/inst at its new index so we never cascade plug.state.
            static Unit newU[MAX_CH];
            for (i = 0; i < n; i++) {
                int oldIdx = index_of(kept, nKept, items[i]);
                if (oldIdx >= 0) {
                    newU[i] = keptU[oldIdx];
                    if (deleted || oldIdx != i) {
                        newU[i].hash = 0; newU[i].identAt = 0; newU[i].lastAct = 0; newU[i].burst = 0;
                        g_chanPlugN[i] = 0;
                    }
                } else {
                    memset(&newU[i], 0, sizeof(Unit));
                    newU[i].addAt = now;
                    newU[i].addPend = 1;
                    logmsg("CHAN inserted locally: index %d (count %d -> %d)", i, g_nChKnown, n);
                }
            }
            memcpy(g_chU, newU, sizeof(Unit) * (size_t)n);
            for (i = n; i < MAX_CH; i++) memset(&g_chU[i], 0, sizeof(Unit));
            if (deleted) plug_agreed_reset(1, 0);
        } else if (n == nKept) {
            // Pure reorder (or delete + reorder, with no newly added channels).
            int from[MAX_CH], moved = 0;
            for (i = 0; i < n; i++) {
                int oldIdx = index_of(kept, nKept, items[i]);
                from[i] = oldIdx;
                if (oldIdx != i) moved++;
            }
            memcpy(g_chU, keptU, sizeof(Unit) * (size_t)n);
            for (i = n; i < MAX_CH; i++) memset(&g_chU[i], 0, sizeof(Unit));
            if (deleted) {
                for (i = 0; i < n; i++) { g_chU[i].hash = 0; g_chanPlugN[i] = 0; }
                plug_agreed_reset(1, 0);
            }
            if (moved && !anyPend) {
                char m[64 + MAX_CH * 5];
                int len = sprintf_s(m, sizeof(m), "{\"t\":\"op\",\"op\":{\"kind\":\"chan.order\",\"n\":%d,\"from\":[", n);
                for (i = 0; i < n; i++) len += sprintf_s(m + len, sizeof(m) - len, "%s%d", i ? "," : "", from[i]);
                strcat_s(m, sizeof(m), "]}}");
                struct_lock_pulse("struct:chans", 1);
                ws_send(m);
                struct_lock_pulse("struct:chans", 0);
                units_permute(from, n);
                logmsg("CHAN list reordered locally: %d channels moved (sent chan.order)", moved);
            } else if (moved) {
                units_permute(from, n);
                logmsg("CHAN list reordered locally while chan.add pending (%d moved)", moved);
            }
        } else {
            // Safety net: realign bookkeeping silently rather than cascading stale plug.state.
            logmsg("CHAN list changed unexpectedly (count %d -> %d, kept %d); realigning silently", g_nChKnown, n, nKept);
            for (i = 0; i < n; i++) {
                g_chU[i].inst = plugin_inst(items[i]);
                g_chU[i].hash = 0; g_chU[i].identAt = 0; g_chU[i].lastAct = 0; g_chU[i].burst = 0;
                g_chanPlugN[i] = 0;
            }
            plug_agreed_reset(1, 0);
        }
        known_from_list();
        // Do NOT wipe clips baseline on chan.del/insert (preserves Ctrl+Z after Make unique restoring clips to original channel!)
        if (nAdded == 0) notes_only_rebaseline();
        InterlockedIncrement(&g_structGen);
    }
    // plugin identity (add/replace) per channel and mixer slot, with anti-cascade guard
    {
        int chChanged = 0;
        for (i = 0; i < n; i++) {
            void *inst = plugin_inst(items[i]);
            Unit *u = &g_chU[i];
            if (inst != u->inst && now >= u->absorbUntil && !u->addAt && !u->addPend && inst) chChanged++;
        }
        if (chChanged >= 4) {
            logmsg("PLUG anti-cascade guard: %d channels changed inst at once; realigning silently", chChanged);
            for (i = 0; i < n; i++) {
                Unit *u = &g_chU[i];
                u->inst = plugin_inst(items[i]);
                u->hash = 0; u->wrapIdHash = 0; u->plugStateHash = 0; u->identAt = 0; u->lastAct = 0; u->burst = 0;
                g_chanPlugN[i] = 0;
                unit_reset_volatile_params(U_CH, i, 0);
                drop_queued_unit_params(U_CH, i, 0);
            }
            plug_agreed_reset(1, 0);
        } else {
            for (i = 0; i < n; i++) {
                void *inst = plugin_inst(items[i]);
                Unit *u = &g_chU[i];
                if (inst != u->inst) {
                    u->inst = inst;
                    u->wrapIdHash = 0; u->plugStateHash = 0;
                    unit_reset_volatile_params(U_CH, i, 0);
                    drop_queued_unit_params(U_CH, i, 0);
                    if (now < u->absorbUntil || u->addAt || u->addPend) continue;
                    if (inst) { u->identAt = now; u->dropRemoteUntil = now + 3000; logmsg("PLUG identity changed: ch %d", i); }
                }
            }
        }
    }
    int nm = mix_count(), gone = 0, goneTracks = 0;
    for (t = 0; t < nm; t++) {
        int trkGone = 0;
        for (s = 0; s < MAX_FX_SLOTS; s++)
            if (g_fxU[t][s].inst && !plugin_inst(fx_obj(t, s)) && now >= g_fxU[t][s].absorbUntil) { gone++; trkGone++; }
        if (trkGone) goneTracks++;
    }
    if (gone >= PROJ_FX_MASS && (fl_loading() || goneTracks >= 2)) { proj_begin("many effects removed at once"); return; }
    for (t = 0; t < nm; t++)
        for (s = 0; s < MAX_FX_SLOTS; s++) {
            Unit *u = &g_fxU[t][s];
            void *inst = plugin_inst(fx_obj(t, s));
            if (inst == u->inst) continue;
            void *was = u->inst;
            u->inst = inst;
            u->wrapIdHash = 0; u->plugStateHash = 0;
            unit_reset_volatile_params(U_FX, t, s);
            drop_queued_unit_params(U_FX, t, s);
            if (now < u->absorbUntil) continue;
            if (inst) { u->identAt = now; u->dropRemoteUntil = now + 3000; logmsg("PLUG identity changed: fx %d/%d", t, s); }
            else if (was) {
                char m[112];
                sprintf_s(m, sizeof(m), "{\"t\":\"op\",\"op\":{\"kind\":\"fx.clear\",\"trk\":%d,\"slot\":%d}}", t, s);
                ws_send(m);
                u->identAt = 0; u->lastAct = 0; u->hash = 0; u->wrapIdHash = 0; u->plugStateHash = 0;
                plug_agreed_set(U_FX, t, s, NULL, 0);
                logmsg("PLUG removed from fx %d/%d (sent fx.clear)", t, s);
            }
        }
}

// Leader: every unit's state, then the param values (join / project load).
static void do_full(void) {
    void **items; int n = chan_list(&items), i, t, s, cnt = 0;
    size_t cap = 256, len;
    char *m = (char *)malloc(cap);
    len = sprintf_s(m, cap, "{\"t\":\"op\",\"op\":{\"kind\":\"plug.full\",\"nch\":%d,\"items\":[", n);
    for (i = 0; i < n + mix_count() * MAX_FX_SLOTS; i++) {
        int unit = i < n ? U_CH : U_FX;
        int a = i < n ? i : (i - n) / MAX_FX_SLOTS, b = i < n ? 0 : (i - n) % MAX_FX_SLOTS;
        size_t dn = 0;
        unsigned char *d = unit_save(unit, a, b, &dn);
        if (!d) continue;
        Unit *u = unit_ptr(unit, a, b);
        if (u) {
            u->hash = state_hash(d, dn);
            unit_cache_plug_hashes_from_fst(u, d, dn);
            plug_agreed_set(unit, a, b, d, dn);
        }
        char *f = unit_json_fields(unit, a, b, d, dn);
        free(d);
        size_t fl = strlen(f);
        if (len + fl + 8 > cap) { cap = (len + fl + 8) * 2; m = (char *)realloc(m, cap); }
        len += sprintf_s(m + len, cap - len, "%s{%s}", cnt ? "," : "", f);
        free(f);
        cnt++;
    }
    if (len + 8 > cap) { cap = len + 8; m = (char *)realloc(m, cap); }
    strcat_s(m, cap, "]}}");
    ws_send(m);
    free(m);
    logmsg("PLUG full state sent: %d channels, %d units", n, cnt);
    (void)t; (void)s;
    send_notes_full();
    send_full_state();
}

// ---------------- notes ----------------
// Unit = one pattern (all channels' notes in it). Detection hashes every pattern's
// note array from the poll thread (SEH-guarded, no lock: a torn read just shows up as
// a change that settles); snapshots and applies run on the main thread under FL's own
// note lock, so the audio thread never sees a half-replaced pattern.
static uint64_t g_patHash[MAX_PAT];       // last state sent or applied (0 = no notes)
static uint64_t g_patSeen[MAX_PAT];       // last state the scanner saw
static DWORD    g_patChangedAt[MAX_PAT];  // when g_patSeen last moved (0 = settled/handled)
static volatile DWORD g_patSuppress[MAX_PAT];
static volatile LONG g_notesReady = 0;    // baseline taken

#define NOTES_SCAN_MS   20
#define NOTES_SETTLE_MS 65      // a drag rewrites notes every frame: send once it stops
#define NOTES_BULK      8       // this many patterns changing at once = project load, not an edit

// Hash of note records with the selection bit masked out: selecting is not an edit.
static uint64_t notes_fnv(const unsigned char *p, unsigned n) {
    uint64_t h = 1469598103934665603ull;
    size_t i, len = (size_t)n * NOTE_SIZE;
    for (i = 0; i < len; i++) {
        unsigned char b = p[i];
        if (i % NOTE_SIZE == NOTE_SEL_OFS) b &= (unsigned char)~NOTE_SEL_BIT;
        h ^= b; h *= 1099511628211ull;
    }
    return h ? h : 1;
}

static void notes_clear_sel(unsigned char *d, unsigned n) {
    unsigned i;
    for (i = 0; i < n; i++) d[(size_t)i * NOTE_SIZE + NOTE_SEL_OFS] &= (unsigned char)~NOTE_SEL_BIT;
}

static char *pat_notes_arr(int p) {
    char *tbl = *(char **)(g_flBase + (PATARR_VA - IMG_BASE));
    return *(char **)(tbl + (size_t)p * PAT_STRIDE + PAT_NOTES);
}

static uint64_t notes_hash(int p) {
    __try {
        char *a = pat_notes_arr(p);
        if (!a) return 0;
        unsigned n = *(unsigned *)(a + NOTES_COUNT);
        if (!n) return 0;
        if (n > 1000000) return 1;
        return notes_fnv(*(unsigned char **)(a + NOTES_DATA), n);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 1; }
}

static CRITICAL_SECTION *note_lock(void) { return *(CRITICAL_SECTION **)(g_flBase + (NOTELOCK_VA - IMG_BASE)); }

// Copy of pattern p's note records (main thread, under FL's note lock). *n = count.
static unsigned char *notes_copy(int p, unsigned *n) {
    unsigned char *buf = NULL;
    *n = 0;
    EnterCriticalSection(note_lock());
    __try {
        char *a = pat_notes_arr(p);
        unsigned c = a ? *(unsigned *)(a + NOTES_COUNT) : 0;
        if (c && c <= 1000000) {
            buf = (unsigned char *)malloc((size_t)c * NOTE_SIZE);
            memcpy(buf, *(unsigned char **)(a + NOTES_DATA), (size_t)c * NOTE_SIZE);
            *n = c;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { free(buf); buf = NULL; *n = 0; }
    LeaveCriticalSection(note_lock());
    return buf;
}

// Take the current note state of every pattern as already known (no sends).
static void notes_only_rebaseline(void) {
    int p;
    for (p = 1; p < MAX_PAT; p++) { g_patSeen[p] = g_patHash[p] = notes_hash(p); g_patChangedAt[p] = 0; }
}

static void notes_rebaseline(void) {
    notes_merge_reseed_all();
    int p;
    for (p = 1; p < MAX_PAT; p++) { g_patSeen[p] = g_patHash[p] = notes_hash(p); g_patChangedAt[p] = 0; }
    clips_rebaseline();          // audio clips reference channels: same structural events
    meta_rebaseline();           // channel names/colors move with their channels
    units_capture_all();         // and it is the state a lock conflict reverts to
}

static void redraw_editors(void);

// Replace pattern p's notes with recs[0..n). Main thread. Selection is local: incoming
// selection bits are dropped, and notes this user had selected stay selected when an
// identical note (ignoring the bit) is still there after the replace.
static void notes_apply(int p, const unsigned char *recs, unsigned n) {
    unsigned i, j, nold = 0;
    int k;
    unsigned char *in = n ? (unsigned char *)malloc((size_t)n * NOTE_SIZE) : NULL;
    unsigned char *old = NULL;
    if (in) { memcpy(in, recs, (size_t)n * NOTE_SIZE); notes_clear_sel(in, n); }
    unit_agreed(1, p, in, n);
    EnterCriticalSection(note_lock());
    __try {
        char *a = (char *)g_noteArr(p, 1);
        if (a) {
            noteadd_t add = (noteadd_t)(*(void ***)a)[NOTEADD_VSLOT];
            unsigned c = *(unsigned *)(a + NOTES_COUNT);
            if (c && c <= 1000000 && in) {
                old = (unsigned char *)malloc((size_t)c * NOTE_SIZE);
                memcpy(old, *(unsigned char **)(a + NOTES_DATA), (size_t)c * NOTE_SIZE);
                nold = c;
            }
            for (j = 0; j < nold; j++) {
                unsigned char *o = old + (size_t)j * NOTE_SIZE;
                if (!(o[NOTE_SEL_OFS] & NOTE_SEL_BIT)) continue;
                o[NOTE_SEL_OFS] &= (unsigned char)~NOTE_SEL_BIT;
                for (i = 0; i < n; i++) {
                    unsigned char *r = in + (size_t)i * NOTE_SIZE;
                    if (!(r[NOTE_SEL_OFS] & NOTE_SEL_BIT) && memcmp(r, o, NOTE_SIZE) == 0) { r[NOTE_SEL_OFS] |= NOTE_SEL_BIT; break; }
                }
            }
            for (k = (int)*(unsigned *)(a + NOTES_COUNT) - 1; k >= 0; k--) g_noteDel(a, k, 0);
            for (i = 0; i < n; i++) add(a, in + (size_t)i * NOTE_SIZE);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { logmsg("NOTES apply faulted pat %d", p); }
    LeaveCriticalSection(note_lock());
    free(old); free(in);
    {
        void **items; int nc = chan_list(&items);
        __try {
            for (k = 0; k < nc; k++) {
                void *grid = *(void **)((char *)items[k] + CH_GRID);
                if (grid) g_gridRefresh(grid);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) { logmsg("NOTES grid refresh faulted"); }
    }
    redraw_editors();
    g_patSeen[p] = g_patHash[p] = notes_hash(p);
    g_patChangedAt[p] = 0;
    g_patSuppress[p] = GetTickCount() + NOTES_SETTLE_MS;
}

static char *notes_json_item(int p, const unsigned char *d, unsigned n) {
    size_t cap = 48 + ((size_t)n * NOTE_SIZE + 2) / 3 * 4 + 1;
    char *j = (char *)malloc(cap);
    int o = sprintf_s(j, cap, "\"pat\":%d,\"data\":\"", p);
    b64enc(d ? d : (const unsigned char *)"", (int)(n * NOTE_SIZE), j + o);
    strcat_s(j, cap, "\"");
    return j;
}

static void do_notesnap(const QItem *it) {
    if (g_notesMerge) { notes_merge_local(it->a); return; }   // merge mode: no locks, a delta
    int p = it->a;
    unsigned n;
    unsigned char *d = notes_copy(p, &n);
    uint64_t h = n ? notes_fnv(d, n) : 0;
    if (d) notes_clear_sel(d, n);
    // per rack channel: lock, send, or put back what someone else is editing
    if (h != g_patHash[p]) grp_local_change(1, p, d, n, 0);
    free(d);
}

static void do_notes(const QItem *it) {
    if (it->unit == 3) { if (g_isLeader && g_notesMerge) notes_merge_send_full(it->a, 0); return; }   // a member asks
    if (it->unit) {                               // merge mode: a delta (1) or the host's full state (2)
        notes_merge_remote(it->a, (const unsigned char *)it->order, (unsigned)it->mode, it->unit == 2);
        return;
    }
    if (it->b) {                                  // one rack channel's notes (notes.part)
        grp_remote_apply(1, it->a, (unsigned)(it->b - 1), (const unsigned char *)it->order, (unsigned)it->mode);
        return;
    }
    if (g_patSeen[it->a] != g_patHash[it->a]) {   // our unsent edit is about to be replaced
        char key[16]; sprintf_s(key, sizeof(key), "pat:%d", it->a); hint_if_held(key);
    }
    notes_apply(it->a, (const unsigned char *)it->order, (unsigned)it->mode);
    logmsg("NOTES applied pattern %d (%d notes)", it->a, it->mode);
}

// Join: patterns the leader has no notes in must be empty here too.
static void do_notesync(const QItem *it) {
    const unsigned char *keep = (const unsigned char *)it->order;
    int p, n = 0;
    for (p = 1; p < MAX_PAT; p++) {
        if (keep[p] || !notes_hash(p)) continue;
        notes_apply(p, NULL, 0);
        n++;
    }
    if (n) logmsg("NOTES join: cleared %d patterns the leader has empty", n);
}

// Leader: every pattern that has notes (join / project load).
static void send_notes_full(void) {
    if (g_notesMerge) { notes_merge_send_all(); return; }
    size_t cap = 256, len;
    char *m = (char *)malloc(cap);
    int p, cnt = 0;
    len = sprintf_s(m, cap, "{\"t\":\"op\",\"op\":{\"kind\":\"notes.full\",\"items\":[");
    for (p = 1; p < MAX_PAT; p++) {
        unsigned n;
        if (!notes_hash(p)) continue;
        unsigned char *d = notes_copy(p, &n);
        g_patSeen[p] = g_patHash[p] = n ? notes_fnv(d, n) : 0;
        if (!n) { free(d); continue; }
        notes_clear_sel(d, n);
        char *f = notes_json_item(p, d, n);
        free(d);
        size_t fl = strlen(f);
        if (len + fl + 8 > cap) { cap = (len + fl + 8) * 2; m = (char *)realloc(m, cap); }
        len += sprintf_s(m + len, cap - len, "%s{%s}", cnt ? "," : "", f);
        free(f);
        cnt++;
    }
    if (len + 8 > cap) { cap = len + 8; m = (char *)realloc(m, cap); }
    strcat_s(m, cap, "]}}");
    ws_send(m);
    free(m);
    logmsg("NOTES full state sent: %d patterns", cnt);
}

// Poll thread: find patterns whose notes changed locally and have settled.
static void scan_notes(DWORD now) {
    static DWORD last = 0;
    static int pend[MAX_PAT];
    int p, np = 0, i;
    if (now - last < NOTES_SCAN_MS || g_patDepth) return;
    last = now;
    if (!g_notesReady) { notes_rebaseline(); g_notesReady = 1; return; }
    for (p = 1; p < MAX_PAT; p++) {
        uint64_t h = notes_hash(p);
        if (h != g_patSeen[p]) { g_patSeen[p] = h; g_patChangedAt[p] = now; }
        if (g_patChangedAt[p] && now - g_patChangedAt[p] >= NOTES_SETTLE_MS) {
            g_patChangedAt[p] = 0;
            if (g_patSeen[p] != g_patHash[p] && (LONG)(now - g_patSuppress[p]) >= 0) pend[np++] = p;
        }
    }
    if (np >= NOTES_BULK && fl_loading()) {
        // FL is inside an .flp load: never broadcast as edits (project sync sends the whole project).
        // Other loads are caught by proj_begin before notes settle; a big edit (transpose across many
        // patterns) must still go out. Fix found by cashflowbeatz (Rooms 0.2.24).
        for (i = 0; i < np; i++) g_patHash[pend[i]] = g_patSeen[pend[i]];
        logmsg("NOTES bulk change in %d patterns during a load: not sent", np);
        return;
    }
    for (i = 0; i < np; i++) enqueue_unit(T_NOTESNAP, 0, pend[i], 0, 0, NULL);
}

static unsigned char *b64dec(const char *s, size_t n, size_t *outn) {
    unsigned char *out = (unsigned char *)malloc(n / 4 * 3 + 3);
    size_t o = 0, i;
    int acc = 0, bits = 0;
    for (i = 0; i < n; i++) {
        int v = b64val(s[i]);
        if (v < 0) continue;
        acc = (acc << 6) | v; bits += 6;
        if (bits >= 8) { bits -= 8; out[o++] = (unsigned char)((acc >> bits) & 0xff); }
    }
    *outn = o;
    return out;
}

// Parse one {"pat":P,"data":"..."} starting at p; queue its apply. Returns the end or NULL.
static const char *parse_notes_item(const char *p, unsigned char *keep) {
    int pat;
    const char *q = strstr(p, "\"pat\":");
    if (!q) return NULL;
    pat = atoi(q + 6);
    const char *d = strstr(q, "\"data\":\"");
    if (!d) return NULL;
    d += 8;
    const char *e = strchr(d, '"');
    if (!e) return NULL;
    if (pat >= 1 && pat < MAX_PAT) {
        size_t n;
        unsigned char *recs = b64dec(d, (size_t)(e - d), &n);
        QItem it; memset(&it, 0, sizeof(it));
        it.type = T_NOTES; it.a = pat; it.mode = (int)(n / NOTE_SIZE); it.order = (int *)recs;
        enqueue(&it);
        if (keep) keep[pat] = 1;
    }
    return e + 1;
}

// ---------------- playlist clips ----------------
// Unit = the clip list of one arrangement (records = FLP event 233 layout + runtime tail).
// Same scheme as notes: hash from the poll thread, copy/replace on the main thread under
// FL's note lock, then FL's own playlist refresh (what its clip-properties dialog calls).
// Hashes ignore the selection bit and the per-instance clip id, and are order-independent
// (FL orders clips at the same position by insertion, which differs between peers).
static uint64_t g_clipHash = 0, g_clipSeen = 0;
static DWORD    g_clipChangedAt = 0;
static volatile DWORD g_clipSuppress = 0;
static int      g_clipArr = -1;                  // arrangement the baseline belongs to

// FL rewrites a clip's length (record +8) about half a second after the clip was added, on the
// side that added it and on the side that received it. Length-only changes this soon after an apply
// are FL finishing it: taken as agreed, never sent (else they echo back or revert real edits); a real
// edit made in that moment still goes out (grp_local_change, fixup = 1).
// Local clip edits settle longer than notes so that fixup travels with the edit (one send, not two).
#define CLIP_REBASE_MS  1200
#define CLIPS_SETTLE_MS 75
static volatile DWORD g_clipRebaseUntil = 0;

static int clip_cmp(const void *a, const void *b) { return memcmp(a, b, CLIP_SIZE); }

static char *arr_clips(int arr) {
    char *arrs = *(char **)(g_flBase + (ARRS_VA - IMG_BASE));
    if (!arrs || arr < 0 || arr >= (int)*(int64_t *)(arrs - 8)) return NULL;
    char *a = *(char **)(arrs + (size_t)arr * 8);
    return a ? *(char **)(a + ARR_CLIPS) : NULL;
}
static int cur_arr(void) {
    __try { return *(int *)(g_flBase + (ARRCUR_VA - IMG_BASE)); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// Masked, sorted copy -> hash. d may be modified (it is a private copy).
static uint64_t clips_fnv(unsigned char *d, unsigned n) {
    unsigned i;
    if (!n) return 0;
    for (i = 0; i < n; i++) {
        unsigned char *r = d + (size_t)i * CLIP_SIZE;
        r[CLIP_SEL_OFS] &= (unsigned char)~CLIP_SEL_BIT;
        memset(r + CLIP_ID_OFS, 0, 4);
    }
    qsort(d, n, CLIP_SIZE, clip_cmp);
    return fnv64(d, (size_t)n * CLIP_SIZE);
}

// Called from the poll thread and the main thread: private buffer per call.
static uint64_t clips_hash(int arr) {
    unsigned char *buf = NULL;
    uint64_t h = 0;
    __try {
        char *ca = arr_clips(arr);
        unsigned n = ca ? *(unsigned *)(ca + CLIPS_COUNT) : 0;
        if (n > 200000) h = 1;
        else if (n) {
            buf = (unsigned char *)malloc((size_t)n * CLIP_SIZE);
            memcpy(buf, *(unsigned char **)(ca + CLIPS_DATA), (size_t)n * CLIP_SIZE);
            h = clips_fnv(buf, n);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { h = 1; }
    free(buf);
    return h;
}

static void clips_rebaseline(void) {
    g_clipArr = cur_arr();
    g_clipSeen = g_clipHash = clips_hash(g_clipArr);
    g_clipChangedAt = 0;
}

// Copy of an arrangement's clips (main thread, under FL's note lock).
static unsigned char *clips_copy(int arr, unsigned *n) {
    unsigned char *buf = NULL;
    *n = 0;
    EnterCriticalSection(note_lock());
    __try {
        char *ca = arr_clips(arr);
        unsigned c = ca ? *(unsigned *)(ca + CLIPS_COUNT) : 0;
        if (c && c <= 200000) {
            buf = (unsigned char *)malloc((size_t)c * CLIP_SIZE);
            memcpy(buf, *(unsigned char **)(ca + CLIPS_DATA), (size_t)c * CLIP_SIZE);
            *n = c;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { free(buf); buf = NULL; *n = 0; }
    LeaveCriticalSection(note_lock());
    return buf;
}

static void playlist_refresh(void) {
    __try {
        void *form = **(void ***)(g_flBase + (PLFORM_VA - IMG_BASE));
        if (form) {
            HWND h = (HWND)(uintptr_t)*(uint32_t *)((char *)form + 0x45c);   // editor form window (ED_HWND)
            ((formfn_t)(g_flBase + (PLREFRESH_VA - IMG_BASE)))(form);
            // the refresh rebuilds FL's clip data but leaves the visible grid as it was: repaint it
            if (h && IsWindow(h)) RedrawWindow(h, NULL, NULL, RDW_INVALIDATE | RDW_ALLCHILDREN);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { logmsg("CLIPS refresh faulted"); }
}

// Replace an arrangement's clips with recs[0..n) (main thread). Selection stays local:
// clips this user had selected stay selected if an identical clip is still there.
static void clips_apply(int arr, const unsigned char *recs, unsigned n) {
    unsigned i, j, nold = 0;
    unsigned char *in = n ? (unsigned char *)malloc((size_t)n * CLIP_SIZE) : NULL;
    unsigned char *old = NULL;
    for (i = 0; i < n; i++) {
        memcpy(in + (size_t)i * CLIP_SIZE, recs + (size_t)i * CLIP_SIZE, CLIP_SIZE);
        in[(size_t)i * CLIP_SIZE + CLIP_SEL_OFS] &= (unsigned char)~CLIP_SEL_BIT;
    }
    unit_agreed(0, arr, in, n);
    EnterCriticalSection(note_lock());
    __try {
        char *ca = arr_clips(arr);
        if (ca) {
            void **vmt = *(void ***)ca;
            clipadd_t add = (clipadd_t)vmt[CLIPADD_VSLOT];
            clippurge_t purge = (clippurge_t)vmt[CLIPPURGE_VSLOT];
            unsigned c = *(unsigned *)(ca + CLIPS_COUNT);
            unsigned char *d = *(unsigned char **)(ca + CLIPS_DATA);
            if (c && c <= 200000) {
                old = (unsigned char *)malloc((size_t)c * CLIP_SIZE);
                memcpy(old, d, (size_t)c * CLIP_SIZE);
                nold = c;
            }
            for (j = 0; j < nold; j++) {
                unsigned char *o = old + (size_t)j * CLIP_SIZE;
                if (!(o[CLIP_SEL_OFS] & CLIP_SEL_BIT)) continue;
                o[CLIP_SEL_OFS] &= (unsigned char)~CLIP_SEL_BIT;
                for (i = 0; i < n; i++) {
                    unsigned char *r = in + (size_t)i * CLIP_SIZE;
                    if (!(r[CLIP_SEL_OFS] & CLIP_SEL_BIT) && memcmp(r, o, CLIP_ID_OFS) == 0 &&
                        memcmp(r + CLIP_ID_OFS + 4, o + CLIP_ID_OFS + 4, CLIP_SIZE - CLIP_ID_OFS - 4) == 0) {
                        r[CLIP_SEL_OFS] |= CLIP_SEL_BIT; break;
                    }
                }
            }
            // FL's own delete: mark every clip deleted, then purge (also frees their resources)
            for (j = 0; j < c && c <= 200000; j++) *(int32_t *)(d + (size_t)j * CLIP_SIZE + CLIP_DEL_OFS) = -1;
            if (c) purge(ca);
            for (i = 0; i < n; i++) add(ca, in + (size_t)i * CLIP_SIZE);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { logmsg("CLIPS apply faulted arr %d", arr); }
    LeaveCriticalSection(note_lock());
    free(old); free(in);
    playlist_refresh();
    if (arr == g_clipArr) { g_clipSeen = g_clipHash = clips_hash(arr); g_clipChangedAt = 0; }
    g_clipSuppress = GetTickCount() + NOTES_SETTLE_MS;
    g_clipRebaseUntil = GetTickCount() + CLIP_REBASE_MS;
}

static void clips_diff_log(const unsigned char *d, unsigned n);

static int chan_add_pending(void);

static void do_clipsnap(const QItem *it) {
    unsigned n;
    unsigned char *d = clips_copy(it->a, &n);
    unsigned char *h = n ? (unsigned char *)malloc((size_t)n * CLIP_SIZE) : NULL;
    uint64_t hv;
    unsigned i;
    if (h) memcpy(h, d, (size_t)n * CLIP_SIZE);
    hv = n ? clips_fnv(h, n) : 0;
    free(h);
    if (it->a == g_clipArr && hv != g_clipHash) {
        if (chan_add_pending()) {
            // Keep clip pending until chan.add has been sent (prevents Invalid data on peer).
            g_clipChangedAt = GetTickCount();
            free(d);
            return;
        }
        // mode 1: FL finishing a remote apply (its length fixup is absorbed, real edits still go out)
        clips_diff_log(d, n);
        grp_local_change(0, it->a, d, n, it->mode == 1);
    }
    (void)i;
    free(d);
}

static void do_clips(const QItem *it) {
    if (it->b) {                                  // one playlist track's clips (clips.part)
        grp_remote_apply(0, it->a, (unsigned)(it->b - 1), (const unsigned char *)it->order, (unsigned)it->mode);
        return;
    }
    if (it->a == g_clipArr && g_clipSeen != g_clipHash) {
        char key[16]; sprintf_s(key, sizeof(key), "clips:%d", it->a); hint_if_held(key);
    }
    clips_apply(it->a, (const unsigned char *)it->order, (unsigned)it->mode);
    logmsg("CLIPS applied arrangement %d (%d clips)", it->a, it->mode);
}

static int chan_list_changed(void);

static volatile LONG g_outChanAddPend = 0;
static volatile LONG g_inChanAddPend = 0;
static volatile DWORD g_metaSuppressUntil = 0;

static int queue_has_meta(void) {
    int i;
    EnterCriticalSection(&g_qLock);
    for (i = g_qh; i != g_qt; i = (i + 1) % QCAP) {
        if (g_q[i].type == T_META) { LeaveCriticalSection(&g_qLock); return 1; }
    }
    LeaveCriticalSection(&g_qLock);
    return 0;
}

// A locally added channel whose chan.add has not been sent yet (poll or main thread).
static int chan_add_pending(void) {
    int i;
    if (g_outChanAddPend > 0) return 1;
    if (chan_list_changed()) return 1;
    for (i = 0; i < g_nChKnown && i < MAX_CH; i++)
        if (g_chU[i].addAt || g_chU[i].addPend) return 1;
    return 0;
}

// Poll thread: the current arrangement's clips changed locally and settled?
static void scan_clips(DWORD now) {
    static DWORD last = 0;
    int arr;
    uint64_t h;
    if (now - last < NOTES_SCAN_MS || g_patDepth) return;
    last = now;
    arr = cur_arr();
    if (arr != g_clipArr) { clips_rebaseline(); return; }       // switched arrangement: new baseline
    h = clips_hash(arr);
    if (h != g_clipSeen) { g_clipSeen = h; g_clipChangedAt = now; }
    if (g_clipChangedAt && (LONG)(now - g_clipRebaseUntil) < 0) {
        g_clipChangedAt = 0;                                    // FL finishing a remote apply
        if (g_clipSeen != g_clipHash) enqueue_unit(T_CLIPSNAP, 0, arr, 0, 1, NULL);
    } else if (g_clipChangedAt && now - g_clipChangedAt >= CLIPS_SETTLE_MS) {
        // a new automation clip / audio clip channel: its chan.add must go out first
        if (chan_add_pending()) return;
        g_clipChangedAt = 0;
        if (g_clipSeen != g_clipHash && (LONG)(now - g_clipSuppress) >= 0) enqueue_unit(T_CLIPSNAP, 0, arr, 0, 0, NULL);
    }
}

// Inbound notes.part / clips.part (recv thread): {"pat"|"arr":i,"grp":g,"data":"<records of that group>"}
static void on_part(const char *m, int isPat) {
    const char *q = strstr(m, isPat ? "\"pat\":" : "\"arr\":"), *g = strstr(m, "\"grp\":"), *d = strstr(m, "\"data\":\""), *e;
    size_t n;
    int idx, grp;
    if (!q || !g || !d) return;
    idx = atoi(q + 6); grp = atoi(g + 6);
    if (grp < 0 || grp > 0xFFFF || (isPat && (idx < 1 || idx >= MAX_PAT))) return;
    d += 8;
    if (!(e = strchr(d, '"'))) return;
    unsigned char *recs = b64dec(d, (size_t)(e - d), &n);
    QItem it; memset(&it, 0, sizeof(it));
    it.type = isPat ? T_NOTES : T_CLIPS; it.a = idx; it.b = grp + 1;
    it.mode = (int)(n / (isPat ? NOTE_SIZE : CLIP_SIZE)); it.order = (int *)recs;
    enqueue(&it);
}

// Inbound notes.merge / notes.mergefull / notes.mergereq (recv thread): {"pat":p[,"data":"<packed>"]}
static void on_notes_merge(const char *m) {
    const char *q = strstr(m, "\"pat\":"), *d = strstr(m, "\"data\":\""), *e;
    int pat;
    size_t n = 0;
    QItem it; memset(&it, 0, sizeof(it));
    if (!q || (pat = atoi(q + 6)) < 1 || pat >= MAX_PAT) return;
    it.type = T_NOTES; it.a = pat;
    if (strstr(m, "\"kind\":\"notes.mergereq\"")) { it.unit = 3; enqueue(&it); return; }
    if (!d || !(e = strchr(d + 8, '"'))) return;
    it.order = (int *)b64dec(d + 8, (size_t)(e - d - 8), &n);
    it.mode = (int)n;
    it.unit = strstr(m, "\"kind\":\"notes.mergefull\"") ? 2 : 1;
    enqueue(&it);
}

// Inbound clips.set (recv thread).
static void on_clips_set(const char *m) {
    int arr = -1;
    const char *q = strstr(m, "\"arr\":"), *d = strstr(m, "\"data\":\"");
    if (!q || !d) return;
    arr = atoi(q + 6);
    d += 8;
    const char *e = strchr(d, '"');
    if (!e) return;
    size_t n;
    unsigned char *recs = b64dec(d, (size_t)(e - d), &n);
    QItem it; memset(&it, 0, sizeof(it));
    it.type = T_CLIPS; it.a = arr; it.mode = (int)(n / CLIP_SIZE); it.order = (int *)recs;
    enqueue(&it);
}

// ---------------- names, colors, mixer routing ("meta") ----------------
// Small per-entity state: mixer track name + color, mixer track routing (sends on/off +
// level), channel name + color, pattern name + color + length, playlist track name + color
// (every arrangement). Same scheme as notes: hashes from the poll thread, sent once settled,
// applied on the main thread with FL's own setters (the ones its Python API calls). Joins and
// project loads carry all of this in the .flp, so only live edits travel. No locks (renames
// are rare); if both sides change the same thing at once, the leader's value wins.
#define MIXNAME_VA (g_fl.MIXNAME)    // SetMixerTrackName(track, name, 1): also renames linked playlist tracks
#define MIXCOLOR_VA (g_fl.MIXCOLOR)    // SetMixerTrackColor(track record, color)
#define UIUPDATE_VA (g_fl.UIUPDATE)     // UIUpdate(what, 0); 0x18 = mixer (what FL calls after a mixer color)
#define MIXOBJ_VA (g_fl.MIXOBJ)    // global -> var -> mixer object (routing calls take it)
#define SETROUTE_VA (g_fl.SETROUTE)    // SetRoute(mixer, src, dst, on, 1) -> int
#define ROUTEUPD_VA (g_fl.ROUTEUPD)    // RoutingChanged(mixer): after route / send level edits
#define MIX_NAME      0x0c         // mixer track: UnicodeString name ('' = "Insert N")
#define MIX_COLOR     0x04
#define MIX_ROUTE     0x2e4        // + dst*8: int send level (12800 = 100%); +4: byte, 1 = routed
#define MIX_ROUTE_MAX 502
#define CH_NAME       0x50         // channel object: UnicodeString name
#define CH_COLOR      0x78
#define CH_SETNAME_VSLOT  (0x70 / 8)   // channel vmt: SetName(self, name)
#define CH_SETCOLOR_VSLOT (0x78 / 8)   //              SetColor(self, color)
#define PAT_NAME      0x00         // pattern record: UnicodeString name ('' = "Pattern N")
#define PAT_COLOR     0x08
#define PAT_LENGTH    0x10         // int, -1 = automatic
#define PATNAME_VA (g_fl.PATNAME)    // SetPatternName(pattern, name)
#define PATCOLOR_VA (g_fl.PATCOLOR)    // SetPatternColor(pattern, color): also sets the "custom color" flag
#define PATREFRESH_VA (g_fl.PATREFRESH)     // what FL calls on (playlist form +0xd00) after a pattern rename
#define PLFORM_PATS   (g_fl.PLFORM_PATS)
#define PL_TRK_STRIDE 0x114        // arrangement object: playlist track t (1..500) at + t*0x114
#define PL_TRK_NAME   0x24
#define PL_TRK_COLOR  0x2c
#define PL_TRK_ICON   0x30         // int32 track header icon index (0 = none, 0x5d = lock)
#define PL_TRK_LOCKCONT 0x3d       // uint8 Lock to content (0/1); NOTE: +0x3c is track mute/solo LED, intentionally NOT synced
#define PL_TRK_GROUPED 0x3e        // uint8 Group with above track (0/1)
#define PL_TRK_MODE   0xd8         // int32 track mode (0 = normal, 1 = Audio track, 3 = Instrument track)
#define PL_TRK_MIX    0xdc         // int32 linked mixer track (-1 = none)
#define PL_TRK_CHAN   0xe0         // int32 linked channel (-1 = none)
#define PL_TRK_MAX    500
#define PLTRACK_VA (g_fl.PLTRACK)    // SetPlaylistTrack(arrangement, track, name, color)
// playlist markers (per arrangement) and the project time signature
#define ARR_MARKERS   0x21c48      // arrangement object: dynamic array of marker records (stride 0x34)
#define MARK_SIZE     0x34         // +0 position, +4 action (8 = time signature), +8 UnicodeString name,
#define MARK_TAIL     0x10         //   +0x10.. plain data (+0x10 numerator, +0x11 denominator)
#define MARK_MAX      4096
#define MARKADD_VA (g_fl.MARKADD)     // MarkerListAdd(&list, pos, name, action, num, den): appends a record
#define MARKTYPE_VA (g_fl.MARKTYPE)     // global -> RTTI of the marker record array (for DynArraySetLength)
#define DYNSETLEN_VA (g_fl.DYNSETLEN)     // Delphi DynArraySetLength(&arr, typeinfo, 1, newLength)
#define MARKREFRESH_VA (g_fl.MARKREFRESH)    // MarkersChanged(playlist form): sort, redraw, time signature from markers
#define PL_MARKSEL    (g_fl.PL_MARKSEL)        // playlist form: index of the marker being edited (-1 = none)
// pattern markers (piano roll): same records, one list per pattern; a pattern's own time signature
// (pattern menu > Time signature) is an action-8 marker at 0 in this list
#define PAT_MARKERS   0x30         // pattern record: dynamic array of marker records
#define MARKSORT_VA (g_fl.MARKSORT)     // MarkerListSort(&list): sort + number them (builds the pattern's +0x38 table)
#define PATLENUPD_VA (g_fl.PATLENUPD)    // UpdatePatternLength(pattern, 0): bar length from the pattern's time signature
#define PATMARKS_VA (g_fl.PATMARKS)    // PatternMarkersChanged(pattern record): redraws the editors showing them
#define SONGLOCK_VA (g_fl.SONGLOCK)    // global: CRITICAL_SECTION* FL holds while editing markers / time signature
#define MODIFIED_VA (g_fl.MODIFIED)    // SetModified(1): project changed
#define TSNUM_VA (g_fl.TSNUM)    // global -> int: project time signature numerator
#define TSDEN_VA (g_fl.TSDEN)    //                                       denominator
#define TSSET_VA (g_fl.TSSET)    // TimeSigFromControls(main form): what the toolbar's time settings call
#define TSCTLS_VA (g_fl.TSCTLS)    // TimeSigToControls(main form): controls from the two globals
#define META_ARR_MAX  8
#define META_MAX      (META_ARR_MAX * 512)
#define META_SCAN_MS  40
#define META_SETTLE_MS 90          // some dialogs rename per keystroke: send once it stops
#define META_BULK     24           // this many entities changing at once = project load / pattern insert
#define META_CONFLICT_MS 1500      // leader: a remote change this soon after our own send of the same thing loses

typedef void (*mixname_t)(int track, const wchar_t *name, uint8_t update);
typedef void (*mixcolor_t)(void *rec, uint32_t color);
typedef void (*uiupdate_t)(int what, uint64_t flag);
typedef int  (*setroute_t)(void *mixer, int src, int dst, int on, int flag);
typedef void (*mixerfn_t)(void *mixer);
typedef void (*chsetname_t)(void *ch, const wchar_t *name);
typedef void (*chsetcolor_t)(void *ch, uint32_t color);
typedef void (*patname_t)(int pat, const wchar_t *name);
typedef void (*patcolor_t)(int pat, uint32_t color);
typedef void (*patrefresh_t)(void *obj, uint8_t a, uint8_t b);
typedef void (*pltrack_t)(void *arr, int track, const wchar_t *name, uint32_t color);
typedef void (*markadd_t)(void *list, int pos, const wchar_t *name, int action, uint8_t num, uint8_t den);
typedef void (*dynsetlen_t)(void *arr, void *typeinfo, int64_t dims, int64_t len);
typedef void (*setmod_t)(int on);
typedef void (*patlenupd_t)(int pat, int flag);

// M_MIX..M_NTYPES enum declared near top of file
static const char *const M_TAG[M_NTYPES] = { "mx", "rt", "ch", "pt", "pl", "mk", "ts", "pm" };
static uint64_t g_mHash[M_NTYPES][META_MAX];   // last state sent or applied
static uint64_t g_mSeen[M_NTYPES][META_MAX];   // last state the scanner saw
static DWORD    g_mAt[M_NTYPES][META_MAX];     // when g_mSeen last moved (0 = settled/handled)
static DWORD    g_mSentAt[M_NTYPES][META_MAX];
static volatile LONG g_metaReady = 0;

static uint64_t fnv_add(uint64_t h, const void *p, size_t n) {
    const unsigned char *b = (const unsigned char *)p;
    size_t i;
    for (i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}
// Length of a Delphi UnicodeString (NULL = '').
static int ustr_len(const wchar_t *s) {
    int n = s ? *(const int32_t *)((const char *)s - 4) : 0;
    return n < 0 || n > 4096 ? 0 : n;
}
static uint64_t fnv_ustr(uint64_t h, const wchar_t *s) {
    int n = ustr_len(s);
    h = fnv_add(h, &n, 4);
    return n ? fnv_add(h, s, (size_t)n * 2) : h;
}
static int ustr_eq(const wchar_t *cur, const wchar_t *w) {
    int n = ustr_len(cur);
    return n == (int)wcslen(w) && (n == 0 || memcmp(cur, w, (size_t)n * 2) == 0);
}

static int meta_cap(int type) {
    switch (type) {
    case M_MIX: case M_ROUTE: return MAX_MIX;
    case M_CHAN: return MAX_CH;
    case M_PAT: case M_PMARK: return MAX_PAT;
    case M_MARK: return META_ARR_MAX;
    case M_TSIG: return 1;
    default: return META_MAX;
    }
}
static char *mix_rec(int t) { return *(char **)(g_flBase + (MIXARR_VA - IMG_BASE)) + (size_t)t * MIX_STRIDE; }
static char *pat_rec(int p) { return *(char **)(g_flBase + (PATARR_VA - IMG_BASE)) + (size_t)p * PAT_STRIDE; }
static int arr_count(void) {
    __try {
        char *arrs = *(char **)(g_flBase + (ARRS_VA - IMG_BASE));
        int n = arrs ? (int)*(int64_t *)(arrs - 8) : 0;
        return n < 0 ? 0 : (n > META_ARR_MAX ? META_ARR_MAX : n);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
static char *arr_obj(int arr) {
    char *arrs = *(char **)(g_flBase + (ARRS_VA - IMG_BASE));
    return *(char **)(arrs + (size_t)arr * 8);
}
// Marker array of an arrangement (Delphi dynamic array: length as int64 at -8).
static char **mark_list(int arr) { return (char **)(arr_obj(arr) + ARR_MARKERS); }
// M_MARK: arrangement i's markers; M_PMARK: pattern i's
static char **marks_of(int type, int i) { return type == M_MARK ? mark_list(i) : (char **)(pat_rec(i) + PAT_MARKERS); }
static int mark_count(const char *a) {
    int64_t n = a ? *(const int64_t *)(a - 8) : 0;
    return n < 0 || n > MARK_MAX ? 0 : (int)n;
}
static int *ts_num(void) { return *(int **)(g_flBase + (TSNUM_VA - IMG_BASE)); }
static int *ts_den(void) { return *(int **)(g_flBase + (TSDEN_VA - IMG_BASE)); }
static CRITICAL_SECTION *song_lock(void) { return *(CRITICAL_SECTION **)(g_flBase + (SONGLOCK_VA - IMG_BASE)); }

// i = arrangement * 512 + track (1..500)
static char *pl_track(int i) {
    char *a = arr_obj(i / 512);
    return a ? a + (size_t)(i % 512) * PL_TRK_STRIDE : NULL;
}
static int meta_valid(int type, int i) {
    switch (type) {
    case M_MIX: case M_ROUTE: return i >= 0 && i < mix_count();
    case M_CHAN: return i >= 0 && i < g_nChKnown;
    case M_PAT: case M_PMARK: return i >= 1 && i < MAX_PAT;
    case M_MARK: return i >= 0 && i < arr_count();
    case M_TSIG: return i == 0;
    default: return i % 512 >= 1 && i % 512 <= PL_TRK_MAX && i / 512 < arr_count();
    }
}

// Hash of one entity's synced fields (0 = absent). Any thread: SEH-guarded unlocked reads
// (a torn read is just a change that settles).
static uint64_t meta_hash(int type, int i) {
    uint64_t h = 1469598103934665603ull;
    if (!meta_valid(type, i)) return 0;
    __try {
        switch (type) {
        case M_MIX: {
            char *r = mix_rec(i);
            h = fnv_add(h, r + MIX_COLOR, 4);
            h = fnv_ustr(h, *(wchar_t **)(r + MIX_NAME));
            break; }
        case M_ROUTE: {
            char *r = mix_rec(i);
            int d, nm = mix_count();
            for (d = 0; d < nm && d < MIX_ROUTE_MAX; d++) {
                unsigned char on = (unsigned char)r[MIX_ROUTE + d * 8 + 4];
                h = fnv_add(h, &on, 1);
                if (on) h = fnv_add(h, r + MIX_ROUTE + d * 8, 4);
            }
            break; }
        case M_CHAN: {
            void **items;
            int n = chan_list(&items);
            if (!items || i >= n) return 0;
            h = fnv_add(h, (char *)items[i] + CH_COLOR, 4);
            h = fnv_ustr(h, *(wchar_t **)((char *)items[i] + CH_NAME));
            break; }
        case M_PAT: {
            char *r = pat_rec(i);
            h = fnv_add(h, r + PAT_COLOR, 4);
            h = fnv_add(h, r + PAT_LENGTH, 4);
            h = fnv_ustr(h, *(wchar_t **)(r + PAT_NAME));
            break; }
        case M_MARK: case M_PMARK: {
            const char *a = *marks_of(type, i);
            int k, n = mark_count(a);
            h = fnv_add(h, &n, 4);
            for (k = 0; k < n; k++) {
                const char *r = a + (size_t)k * MARK_SIZE;
                h = fnv_add(h, r, 8);
                h = fnv_add(h, r + MARK_TAIL, MARK_SIZE - MARK_TAIL);
                h = fnv_ustr(h, *(wchar_t **)(r + 8));
            }
            break; }
        case M_TSIG:
            h = fnv_add(h, ts_num(), 4);
            h = fnv_add(h, ts_den(), 4);
            break;
        default: {
            char *r = pl_track(i);
            if (!r) return 0;
            h = fnv_add(h, r + PL_TRK_COLOR, 4);
            h = fnv_add(h, r + PL_TRK_ICON, 4);
            h = fnv_add(h, r + PL_TRK_LOCKCONT, 1);
            h = fnv_add(h, r + PL_TRK_GROUPED, 1);
            h = fnv_add(h, r + PL_TRK_MODE, 4);
            h = fnv_add(h, r + PL_TRK_MIX, 4);
            h = fnv_add(h, r + PL_TRK_CHAN, 4);
            h = fnv_ustr(h, *(wchar_t **)(r + PL_TRK_NAME));
            break; }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 1; }
    return h > 2 ? h : 3;
}

static void meta_rebaseline(void) {
    int t, i;
    for (t = 0; t < M_NTYPES; t++)
        for (i = 0; i < meta_cap(t); i++) { g_mSeen[t][i] = g_mHash[t][i] = meta_hash(t, i); g_mAt[t][i] = 0; }
}

// After applying a remote change: FL's setters touch other entities too (a mixer rename
// renames its linked playlist tracks, and inserting a playlist track shifts linked mx/ch).
// When force is set (remote meta.set), absorb all changed hashes to prevent echo ping-pong.
static void meta_absorb_ex(int force) {
    int t, i;
    for (t = 0; t < M_NTYPES; t++)
        for (i = 0; i < meta_cap(t); i++) {
            if (!force && (g_mAt[t][i] || g_mSeen[t][i] != g_mHash[t][i])) continue;
            g_mSeen[t][i] = g_mHash[t][i] = meta_hash(t, i);
            if (force) g_mAt[t][i] = 0;
        }
}
static void meta_absorb_ex(int skipRec);

// {"t":"op","op":{"kind":"meta.set","e":"<tag>","i":N, ...fields}}; name = base64 UTF-16LE.
// Main thread. NULL if the entity is gone.
static char *meta_json(int t, int i) {
    size_t cap = 32768;
    char *m;
    if (t == M_MARK || t == M_PMARK) {
        __try { cap += (size_t)mark_count(*marks_of(t, i)) * (64 + 2 * ((MARK_SIZE - MARK_TAIL + 2) / 3 * 4) + 4 * 256); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return NULL; }
    }
    m = (char *)malloc(cap);
    int o = sprintf_s(m, cap, "{\"t\":\"op\",\"op\":{\"kind\":\"meta.set\",\"e\":\"%s\",\"i\":%d", M_TAG[t], i);
    __try {
        const wchar_t *name = NULL;
        uint32_t color = 0;
        char *r = NULL;
        switch (t) {
        case M_MIX: r = mix_rec(i); color = *(uint32_t *)(r + MIX_COLOR); name = *(wchar_t **)(r + MIX_NAME); break;
        case M_CHAN: {
            void **items;
            int n = chan_list(&items);
            if (!items || i >= n) { free(m); return NULL; }
            r = (char *)items[i]; color = *(uint32_t *)(r + CH_COLOR); name = *(wchar_t **)(r + CH_NAME);
            break; }
        case M_PAT:
            r = pat_rec(i); color = *(uint32_t *)(r + PAT_COLOR); name = *(wchar_t **)(r + PAT_NAME);
            o += sprintf_s(m + o, cap - o, ",\"l\":%d", *(int32_t *)(r + PAT_LENGTH));
            break;
        case M_PLT:
            r = pl_track(i);
            if (!r) { free(m); return NULL; }
            color = *(uint32_t *)(r + PL_TRK_COLOR); name = *(wchar_t **)(r + PL_TRK_NAME);
            o += sprintf_s(m + o, cap - o, ",\"ic\":%d,\"lk\":%d,\"gr\":%d,\"md\":%d,\"lm\":%d,\"lc\":%d",
                *(int32_t *)(r + PL_TRK_ICON),
                (int)*(uint8_t *)(r + PL_TRK_LOCKCONT),
                (int)*(uint8_t *)(r + PL_TRK_GROUPED),
                *(int32_t *)(r + PL_TRK_MODE),
                *(int32_t *)(r + PL_TRK_MIX),
                *(int32_t *)(r + PL_TRK_CHAN));
            break;
        case M_ROUTE: {
            int d, k = 0, nm = mix_count();
            r = mix_rec(i);
            o += sprintf_s(m + o, cap - o, ",\"r\":[");
            for (d = 0; d < nm && d < MIX_ROUTE_MAX; d++)
                if (r[MIX_ROUTE + d * 8 + 4])
                    o += sprintf_s(m + o, cap - o, "%s[%d,%d]", k++ ? "," : "", d, *(int32_t *)(r + MIX_ROUTE + d * 8));
            o += sprintf_s(m + o, cap - o, "]");
            break; }
        case M_MARK: case M_PMARK: {
            // "mk":[[pos,action,"<tail b64>","<name b64>"],...]
            const char *a = *marks_of(t, i);
            int k, n = mark_count(a);
            o += sprintf_s(m + o, cap - o, ",\"mk\":[");
            for (k = 0; k < n; k++) {
                const char *r = a + (size_t)k * MARK_SIZE;
                const wchar_t *nm = *(wchar_t **)(r + 8);
                int nl = ustr_len(nm);
                if (nl > 255) nl = 255;
                o += sprintf_s(m + o, cap - o, "%s[%d,%d,\"", k ? "," : "", *(int32_t *)r, *(int32_t *)(r + 4));
                b64enc((const unsigned char *)r + MARK_TAIL, MARK_SIZE - MARK_TAIL, m + o);
                o += (int)strlen(m + o);
                o += sprintf_s(m + o, cap - o, "\",\"");
                b64enc(nl ? (const unsigned char *)nm : (const unsigned char *)"", nl * 2, m + o);
                o += (int)strlen(m + o);
                o += sprintf_s(m + o, cap - o, "\"]");
            }
            o += sprintf_s(m + o, cap - o, "]");
            break; }
        case M_TSIG:
            o += sprintf_s(m + o, cap - o, ",\"nu\":%d,\"de\":%d", *ts_num(), *ts_den());
            break;
        }
        if (t != M_ROUTE && t != M_MARK && t != M_TSIG && t != M_PMARK) {
            int nl = ustr_len(name);
            o += sprintf_s(m + o, cap - o, ",\"c\":%u,\"n\":\"", color);
            b64enc(nl ? (const unsigned char *)name : (const unsigned char *)"", nl * 2, m + o);
            o += (int)strlen(m + o);
            m[o++] = '"'; m[o] = 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { free(m); return NULL; }
    sprintf_s(m + o, cap - o, "}}");
    return m;
}

static void do_metasnap(const QItem *it) {
    int t = it->unit, i = it->a;
    uint64_t h = meta_hash(t, i);
    if (!h || (it->mode == 0 && h == g_mHash[t][i])) return;
    char *m = meta_json(t, i);
    if (!m) return;
    ws_send(m);
    free(m);
    g_mHash[t][i] = h;
    g_mSentAt[t][i] = GetTickCount();
    if (t == M_PLT) {
        char nb[96] = "";
        uint32_t c = 0;
        int ic = 0, lk = 0, gr = 0, md = 0, lm = -1, lc = -1;
        __try {
            char *r = pl_track(i);
            if (r) {
                const wchar_t *nm = *(wchar_t **)(r + PL_TRK_NAME);
                int nl = ustr_len(nm);
                if (nl > 0) WideCharToMultiByte(CP_UTF8, 0, nm, nl, nb, sizeof(nb) - 1, NULL, NULL);
                c = *(uint32_t *)(r + PL_TRK_COLOR);
                ic = *(int32_t *)(r + PL_TRK_ICON);
                lk = (int)*(uint8_t *)(r + PL_TRK_LOCKCONT);
                gr = (int)*(uint8_t *)(r + PL_TRK_GROUPED);
                md = *(int32_t *)(r + PL_TRK_MODE);
                lm = *(int32_t *)(r + PL_TRK_MIX);
                lc = *(int32_t *)(r + PL_TRK_CHAN);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        logmsg("META sent pl %d (n=\"%s\" c=%06x ic=%d lk=%d gr=%d md=%d lm=%d lc=%d)",
            i, nb, c & 0xffffffu, ic, lk, gr, md, lm, lc);
    } else {
        logmsg("META sent %s %d", M_TAG[t], i);
    }
}

// Poll thread: find entities that changed locally and settled.
static void scan_meta(DWORD now) {
    static DWORD last = 0;
    static int pend[M_NTYPES * META_MAX];
    int t, i, np = 0;
    if (now - last < META_SCAN_MS || g_patDepth) return;
    last = now;
    if (!g_metaReady) { meta_rebaseline(); g_metaReady = 1; return; }
    if ((g_metaSuppressUntil && (LONG)(now - g_metaSuppressUntil) < 0) || queue_has_meta()) return;
    for (t = 0; t < M_NTYPES; t++)
        for (i = 0; i < meta_cap(t); i++) {
            uint64_t h = meta_hash(t, i);
            if (h != g_mSeen[t][i]) { g_mSeen[t][i] = h; g_mAt[t][i] = now; }
            if (!g_mAt[t][i] || now - g_mAt[t][i] < META_SETTLE_MS) continue;
            if (g_mSeen[t][i] == g_mHash[t][i]) { g_mAt[t][i] = 0; continue; }
            if (!g_mSeen[t][i] || !g_mHash[t][i]) { // gone / just appeared: structural sync handles it
                g_mAt[t][i] = 0;
                g_mHash[t][i] = g_mSeen[t][i];
                continue;
            }
            if (t == M_CHAN && (g_chU[i].addAt || (LONG)(now - g_chU[i].absorbUntil) < 0)) {
                continue; // keep g_mAt & old hash until absorbUntil expires so Make unique "#2" renames still send
            }
            g_mAt[t][i] = 0;
            pend[np++] = t * META_MAX + i;
        }
    if (np >= META_BULK && fl_loading()) {
        // Only suppress bulk meta changes while FL is actively loading an .flp.
        // Inserting/deleting/moving Playlist tracks legitimately shifts >24 track headers.
        for (i = 0; i < np; i++) g_mHash[pend[i] / META_MAX][pend[i] % META_MAX] = g_mSeen[pend[i] / META_MAX][pend[i] % META_MAX];
        logmsg("META bulk change in %d entities during load: not sent", np);
        return;
    }
    for (i = 0; i < np; i++) enqueue_unit(T_METASNAP, pend[i] / META_MAX, pend[i] % META_MAX, 0, 0, NULL);
}

// Inbound meta.set: the whole message goes to the main thread.
static void on_meta_set(const char *m) {
    QItem q; memset(&q, 0, sizeof(q));
    q.type = T_META; q.path = _strdup(m);
    enqueue(&q);
}

static wchar_t *meta_name_arg(const wchar_t *w) { return w[0] ? dstr_keep(w) : NULL; }   // '' = nil string

// Replace a marker list (arrangement or pattern) with the ones in "mk":[...] (main thread, inside
// do_meta's SEH): empty the array the way FL's own delete shrinks it, re-add each with FL's adder,
// then FL's refresh for that kind of list.
static void marks_apply(int t, int i, const char *m) {
    const char *q = strstr(m, "\"mk\":["), *e;
    char **list = marks_of(t, i);
    void *ti = *(void **)(g_flBase + (MARKTYPE_VA - IMG_BASE));
    markadd_t add = (markadd_t)(g_flBase + (MARKADD_VA - IMG_BASE));
    int n = 0;
    if (!q) return;
    q += 6;
    EnterCriticalSection(song_lock());
    __try {
    ((dynsetlen_t)(g_flBase + (DYNSETLEN_VA - IMG_BASE)))(list, ti, 1, 0);
    while (*q == '[' && n < MARK_MAX) {
        char *x;
        int pos = (int)strtol(q + 1, &x, 10), action;
        size_t tn = 0, nn = 0;
        unsigned char *tail = NULL, *nb = NULL;
        wchar_t name[256];
        if (*x != ',') break;
        action = (int)strtol(x + 1, &x, 10);
        if (strncmp(x, ",\"", 2) != 0 || !(e = strchr(x + 2, '"'))) break;
        tail = b64dec(x + 2, (size_t)(e - x - 2), &tn);
        x = (char *)e + 1;
        if (strncmp(x, ",\"", 2) != 0 || !(e = strchr(x + 2, '"'))) { free(tail); break; }
        nb = b64dec(x + 2, (size_t)(e - x - 2), &nn);
        nn = nn / 2 > 255 ? 255 : nn / 2;
        memcpy(name, nb, nn * 2); name[nn] = 0;
        add(list, pos, nn ? dstr_keep(name) : NULL, action,
            tn > 0 ? tail[0] : 4, tn > 1 ? tail[1] : 4);
        if (tn == MARK_SIZE - MARK_TAIL && mark_count(*list) == n + 1)
            memcpy(*list + (size_t)n * MARK_SIZE + MARK_TAIL, tail, MARK_SIZE - MARK_TAIL);
        free(tail); free(nb);
        n++;
        q = e + 1;
        if (*q == ']') q++;
        if (*q == ',') q++;
    }
    } __finally { LeaveCriticalSection(song_lock()); }
    if (t == M_PMARK) {
        // what the piano roll's MarkersChanged does for its pattern, for any pattern
        ((formfn_t)(g_flBase + (MARKSORT_VA - IMG_BASE)))(list);
        ((patlenupd_t)(g_flBase + (PATLENUPD_VA - IMG_BASE)))(i, 0);
        ((formfn_t)(g_flBase + (PATMARKS_VA - IMG_BASE)))(pat_rec(i));
        playlist_refresh();                                          // pattern clips change length
    } else if (i == cur_arr()) {
        char *form = **(char ***)(g_flBase + (PLFORM_VA - IMG_BASE));
        if (form) {
            *(int32_t *)(form + PL_MARKSEL) = -1;
            ((formfn_t)(g_flBase + (MARKREFRESH_VA - IMG_BASE)))(form);
        }
    }
    ((setmod_t)(g_flBase + (MODIFIED_VA - IMG_BASE)))(1);
}

// Project time signature: FL's setter reads the toolbar's time controls, so put the new values in
// the controls (from the globals), put the old globals back, and let the setter see the change.
static void tsig_apply(int nu, int de) {
    char *form = **(char ***)(g_flBase + (MAINFORM_VA - IMG_BASE));
    int *pn = ts_num(), *pd = ts_den(), on = *pn, od = *pd;
    if (!form || nu < 1 || nu > 16 || de < 1 || de > 16 || (nu == on && de == od)) return;
    *pn = nu; *pd = de;
    ((formfn_t)(g_flBase + (TSCTLS_VA - IMG_BASE)))(form);
    *pn = on; *pd = od;
    ((formfn_t)(g_flBase + (TSSET_VA - IMG_BASE)))(form);
    if (*pn != nu || *pd != de) logmsg("META time signature %d/%d came out as %d/%d", nu, de, *pn, *pd);
}

static void do_meta(const QItem *it) {
    const char *m = it->path, *e = strstr(m, "\"e\":\""), *q;
    int t, i = -1, len = 0, hasL, hasC = 0;
    uint32_t color = 0;
    wchar_t *name = NULL;
    DWORD now = GetTickCount();
    if (!e) return;
    for (t = 0; t < M_NTYPES && strncmp(e + 5, M_TAG[t], 2) != 0; t++) {}
    if (t == M_NTYPES || !int_after(m, NULL, "\"i\":", &i)) { logmsg("META %.2s %d: no such target here", e + 5, i); return; }
    if (g_bridgeOnlyMode) {
        if (!flim_midi_bridge_is_ready()) return;
        if ((q = strstr(m, "\"n\":\"")) != NULL) {
            const char *qe = strchr(q + 5, '"');
            if (qe) {
                size_t bn;
                unsigned char *b = b64dec(q + 5, (size_t)(qe - q - 5), &bn);
                if (b) {
                    name = (wchar_t *)calloc(bn / 2 + 1, 2);
                    if (name) memcpy(name, b, bn / 2 * 2);
                    free(b);
                }
            }
        }
        if ((q = strstr(m, "\"c\":")) != NULL) { color = (uint32_t)strtoul(q + 4, NULL, 10); hasC = 1; }
        if (t == M_MIX || t == M_CHAN || t == M_PAT) {
            char kind = (t == M_MIX) ? 'm' : (t == M_CHAN) ? 'c' : 'p';
            if ((t == M_PAT && i >= 1 && i < MAX_PAT) || (t != M_PAT && i >= 0 && i < 512)) {
                if (name) {
                    char utf8[192] = "";
                    WideCharToMultiByte(CP_UTF8, 0, name, -1, utf8, sizeof(utf8), NULL, NULL);
                    flim_midi_bridge_apply_meta_name(kind, i, utf8);
                }
                if (hasC) flim_midi_bridge_apply_meta_color(kind, i, color);
            }
        } else if (t == M_PLT && (i % 512) >= 1 && (i % 512) <= PL_TRK_MAX) {
            int trk = i % 512;
            if (name) {
                char utf8[192] = "";
                WideCharToMultiByte(CP_UTF8, 0, name, -1, utf8, sizeof(utf8), NULL, NULL);
                flim_midi_bridge_apply_pl_track('n', trk, utf8);
            }
            if (hasC) {
                char hx[16];
                sprintf_s(hx, sizeof(hx), "%06x", color & 0xFFFFFFu);
                flim_midi_bridge_apply_pl_track('c', trk, hx);
            }
        } else if (t == M_ROUTE && i >= 0 && i < MIX_ROUTE_MAX) {
            q = strstr(m, "\"r\":[");
            if (q) {
                char *end;
                q += 5;
                while (*q == '[') {
                    int d = (int)strtol(q + 1, &end, 10);
                    if (*end != ',') break;
                    int l = (int)strtol(end + 1, &end, 10);
                    if (*end != ']') break;
                    if (d >= 0 && d < MIX_ROUTE_MAX) {
                        int lvlMilli = (int)(((long long)l * 1000 + 8000) / 16000);
                        if (lvlMilli < 0) lvlMilli = 0;
                        if (lvlMilli > 1000) lvlMilli = 1000;
                        flim_midi_bridge_apply_mixer_route(i, d, 1, lvlMilli);
                    }
                    q = end + 1;
                    if (*q == ',') q++;
                }
            }
        }
        free(name);
        return;
    }
    if (!meta_valid(t, i)) { logmsg("META %.2s %d: no such target here", e + 5, i); return; }
    g_metaSuppressUntil = GetTickCount() + 700;
    if (g_isLeader && g_mSentAt[t][i] && now - g_mSentAt[t][i] < META_CONFLICT_MS) {
        // both changed it at once: the leader's value wins; send ours again so the peer converges
        g_mHash[t][i] = 0;
        enqueue_unit(T_METASNAP, t, i, 0, 0, NULL);
        logmsg("META %s %d: changed here too, keeping ours", M_TAG[t], i);
        return;
    }
    if ((q = strstr(m, "\"n\":\"")) != NULL) {
        const char *qe = strchr(q + 5, '"');
        if (qe) {
            size_t bn;
            unsigned char *b = b64dec(q + 5, (size_t)(qe - q - 5), &bn);
            name = (wchar_t *)calloc(bn / 2 + 1, 2);
            memcpy(name, b, bn / 2 * 2);
            free(b);
        }
    }
    if ((q = strstr(m, "\"c\":")) != NULL) { color = (uint32_t)strtoul(q + 4, NULL, 10); hasC = 1; }
    hasL = int_after(m, NULL, "\"l\":", &len);
    __try {
        switch (t) {
        case M_MIX: {
            char *r = mix_rec(i);
            if (name && !ustr_eq(*(wchar_t **)(r + MIX_NAME), name))
                ((mixname_t)(g_flBase + (MIXNAME_VA - IMG_BASE)))(i, meta_name_arg(name), 1);
            if (hasC && *(uint32_t *)(r + MIX_COLOR) != color) {
                ((mixcolor_t)(g_flBase + (MIXCOLOR_VA - IMG_BASE)))(r, color);
                ((uiupdate_t)(g_flBase + (UIUPDATE_VA - IMG_BASE)))(0x18, 0);
            }
            break; }
        case M_ROUTE: {
            static unsigned char on[MIX_ROUTE_MAX];
            static int lvl[MIX_ROUTE_MAX];
            char *r = mix_rec(i), *end;
            void *mixer = **(void ***)(g_flBase + (MIXOBJ_VA - IMG_BASE));
            int d, nm = mix_count(), changed = 0;
            memset(on, 0, sizeof(on));
            q = strstr(m, "\"r\":[");
            if (!q || !mixer) break;
            q += 5;
            while (*q == '[') {
                int l;
                d = (int)strtol(q + 1, &end, 10);
                if (*end != ',') break;
                l = (int)strtol(end + 1, &end, 10);
                if (*end != ']') break;
                if (d >= 0 && d < MIX_ROUTE_MAX) { on[d] = 1; lvl[d] = l; }
                q = end + 1;
                if (*q == ',') q++;
            }
            for (d = 0; d < nm && d < MIX_ROUTE_MAX; d++) {
                int cur = r[MIX_ROUTE + d * 8 + 4] != 0;
                if (cur != on[d]) { ((setroute_t)(g_flBase + (SETROUTE_VA - IMG_BASE)))(mixer, i, d, on[d], 1); changed = 1; }
                if (on[d] && *(int32_t *)(r + MIX_ROUTE + d * 8) != lvl[d]) { *(int32_t *)(r + MIX_ROUTE + d * 8) = lvl[d]; changed = 1; }
            }
            if (changed) {
                ((mixerfn_t)(g_flBase + (ROUTEUPD_VA - IMG_BASE)))(mixer);
                ((uiupdate_t)(g_flBase + (UIUPDATE_VA - IMG_BASE)))(0x18, 0);
            }
            break; }
        case M_CHAN: {
            char *o = (char *)chan_obj(i);
            void **vmt;
            if (!o) break;
            vmt = *(void ***)o;
            if (name && !ustr_eq(*(wchar_t **)(o + CH_NAME), name)) ((chsetname_t)vmt[CH_SETNAME_VSLOT])(o, meta_name_arg(name));
            if (hasC && *(uint32_t *)(o + CH_COLOR) != color) ((chsetcolor_t)vmt[CH_SETCOLOR_VSLOT])(o, color);
            unit_rebase_soon(U_CH, i, 0);       // name / color are part of the channel's saved state
            break; }
        case M_PAT: {
            char *r = pat_rec(i);
            int changed = 0;
            if (name && !ustr_eq(*(wchar_t **)(r + PAT_NAME), name)) { ((patname_t)(g_flBase + (PATNAME_VA - IMG_BASE)))(i, meta_name_arg(name)); changed = 1; }
            if (hasC && *(uint32_t *)(r + PAT_COLOR) != color) { ((patcolor_t)(g_flBase + (PATCOLOR_VA - IMG_BASE)))(i, color); changed = 1; }
            if (hasL && *(int32_t *)(r + PAT_LENGTH) != len) { *(int32_t *)(r + PAT_LENGTH) = len; changed = 1; }
            if (changed) {
                char *form = **(char ***)(g_flBase + (PLFORM_VA - IMG_BASE));
                void *pats = form ? *(void **)(form + PLFORM_PATS) : NULL;
                if (pats) ((patrefresh_t)(g_flBase + (PATREFRESH_VA - IMG_BASE)))(pats, 1, 0);
                playlist_refresh();
            }
            break; }
        case M_PLT: {
            char *r = pl_track(i);
            int icon = 0, lockCont = 0, grouped = 0, trk = i % 512, changed = 0;
            int mode = 0, lmix = -1, lchan = -1, hasMd, hasLm, hasLc, origMode;
            if (!r) break;
            origMode = *(int32_t *)(r + PL_TRK_MODE);
            if ((name && !ustr_eq(*(wchar_t **)(r + PL_TRK_NAME), name)) || (hasC && *(uint32_t *)(r + PL_TRK_COLOR) != color)) {
                // Temporarily clear track mode so SetPlaylistTrack (0x11dec90) does not rename/recolor
                // an unrelated linked channel (mode=3) or mixer track (mode=1) when tracks shift.
                *(int32_t *)(r + PL_TRK_MODE) = 0;
                __try {
                    ((pltrack_t)(g_flBase + (PLTRACK_VA - IMG_BASE)))(arr_obj(i / 512), trk,
                        name ? meta_name_arg(name) : *(wchar_t **)(r + PL_TRK_NAME),
                        hasC ? color : *(uint32_t *)(r + PL_TRK_COLOR));
                } __finally {
                    *(int32_t *)(r + PL_TRK_MODE) = origMode;
                }
            }
            if (int_after(m, NULL, "\"ic\":", &icon) && *(int32_t *)(r + PL_TRK_ICON) != icon) {
                *(int32_t *)(r + PL_TRK_ICON) = icon; changed = 1;
            }
            if (int_after(m, NULL, "\"lk\":", &lockCont)) {
                uint8_t lv = lockCont ? 1 : 0;
                if (*(uint8_t *)(r + PL_TRK_LOCKCONT) != lv) { *(uint8_t *)(r + PL_TRK_LOCKCONT) = lv; changed = 1; }
            }
            if (int_after(m, NULL, "\"gr\":", &grouped)) {
                uint8_t gv = (grouped && trk > 1) ? 1 : 0;   // Track 1 can never be grouped above
                if (*(uint8_t *)(r + PL_TRK_GROUPED) != gv) { *(uint8_t *)(r + PL_TRK_GROUPED) = gv; changed = 1; }
            }
            hasMd = int_after(m, NULL, "\"md\":", &mode);
            if (hasMd && origMode != mode) {
                *(int32_t *)(r + PL_TRK_MODE) = mode; changed = 1;
            }
            hasLm = int_after(m, NULL, "\"lm\":", &lmix);
            if (hasLm && *(int32_t *)(r + PL_TRK_MIX) != lmix) {
                *(int32_t *)(r + PL_TRK_MIX) = lmix; changed = 1;
            }
            hasLc = int_after(m, NULL, "\"lc\":", &lchan);
            if (hasLc && *(int32_t *)(r + PL_TRK_CHAN) != lchan) {
                *(int32_t *)(r + PL_TRK_CHAN) = lchan; changed = 1;
            }
            if (changed) {
                playlist_refresh();
                ((setmod_t)(g_flBase + (MODIFIED_VA - IMG_BASE)))(1);
            }
            {
                char nb[96] = "";
                if (name && name[0]) WideCharToMultiByte(CP_UTF8, 0, name, -1, nb, sizeof(nb) - 1, NULL, NULL);
                logmsg("META pl %d apply (in n=\"%s\" c=%06x hasC=%d ic=%d lk=%d gr=%d md=%d lm=%d lc=%d; prevMd=%d)",
                    i, nb, color & 0xffffffu, hasC, icon, lockCont, grouped,
                    hasMd ? mode : origMode,
                    hasLm ? lmix : *(int32_t *)(r + PL_TRK_MIX),
                    hasLc ? lchan : *(int32_t *)(r + PL_TRK_CHAN),
                    origMode);
            }
            break; }
        case M_MARK: case M_PMARK:
            marks_apply(t, i, m);
            break;
        case M_TSIG: {
            int nu = 0, de = 0;
            if (int_after(m, NULL, "\"nu\":", &nu) && int_after(m, NULL, "\"de\":", &de)) tsig_apply(nu, de);
            break; }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { logmsg("META apply faulted %s %d", M_TAG[t], i); }
    free(name);
    g_mSeen[t][i] = g_mHash[t][i] = meta_hash(t, i);
    g_mAt[t][i] = 0;
    g_metaSuppressUntil = GetTickCount() + 700;
    meta_absorb_ex(1);
    logmsg("META applied %s %d", M_TAG[t], i);
}

// ---------------- window guard ----------------
// Window state is client-only: what is open, where, and in which order is never
// synced. FL's preset loader opens/raises the plugin editor, so around every
// remote-originated heavy op we snapshot FL's floating forms and put things back
// afterwards (and keep doing so for a moment, as FL shows some windows late).
// Local input during that time ends the guard: the user's own actions win.
#define WG_MAX       128
#define WG_GUARD_MS  2000
typedef struct { HWND h; RECT r; int plugin; } WinRec;
typedef struct { int n; WinRec w[WG_MAX]; HWND fg, focus; DWORD at; } WinSnap;
static WinSnap g_wsnap;
static DWORD   g_wguardUntil = 0, g_wguardLast = 0;
static HWND    g_mainForm = NULL;

static int wnd_class_is(HWND h, const char *cls) {
    char c[64]; GetClassNameA(h, c, sizeof(c)); return strcmp(c, cls) == 0;
}
// FL's floating forms (plugin wrappers, channel rack, mixer, playlist, browser...)
static int is_fl_form(HWND h) {
    char c[64]; size_t n;
    GetClassNameA(h, c, sizeof(c)); n = strlen(c);
    return n > 5 && c[0] == 'T' && strcmp(c + n - 4, "Form") == 0 && strcmp(c, "TFruityLoopsMainForm") != 0;
}
static void rect_in_parent(HWND h, RECT *r) {
    GetWindowRect(h, r);
    MapWindowPoints(NULL, GetParent(h), (POINT *)r, 2);
}

typedef struct { HWND list[WG_MAX]; int n; } HwndList;
static BOOL CALLBACK collect_forms(HWND h, LPARAM lp) {
    HwndList *L = (HwndList *)lp;
    if (L->n < WG_MAX && IsWindowVisible(h) && is_fl_form(h)) L->list[L->n++] = h;
    return TRUE;
}
// visible FL forms, topmost first (EnumChildWindows walks siblings in z-order)
static void visible_forms(HwndList *L) {
    L->n = 0;
    if (g_mainForm) EnumChildWindows(g_mainForm, collect_forms, (LPARAM)L);
}

static BOOL CALLBACK redraw_cb(HWND h, LPARAM lp) {
    (void)lp;
    if (wnd_class_is(h, "TEventEditForm")) RedrawWindow(h, NULL, NULL, RDW_INVALIDATE | RDW_ALLCHILDREN);
    return TRUE;
}
static void redraw_editors(void) {
    if (g_mainForm) EnumChildWindows(g_mainForm, redraw_cb, 0);
}

static void wguard_begin(void) {
    if (g_followPeerId[0]) return;            // Follow Mode manages plugin/window layout itself
    DWORD now = GetTickCount();
    if (now < g_wguardUntil) { g_wguardUntil = now + WG_GUARD_MS; return; }   // extend, keep first snapshot
    HwndList L; int i;
    visible_forms(&L);
    g_wsnap.n = L.n;
    for (i = 0; i < L.n; i++) {
        g_wsnap.w[i].h = L.list[i];
        g_wsnap.w[i].plugin = wnd_class_is(L.list[i], "TPluginForm");
        rect_in_parent(L.list[i], &g_wsnap.w[i].r);
    }
    g_wsnap.fg = GetForegroundWindow();
    g_wsnap.focus = GetFocus();
    g_wsnap.at = now;
    g_wguardUntil = now + WG_GUARD_MS;
}

static int snap_index(HWND h) {
    int i;
    for (i = 0; i < g_wsnap.n; i++) if (g_wsnap.w[i].h == h) return i;
    return -1;
}

static void wguard_pass(void) {
    if (g_followPeerId[0]) { g_wguardUntil = 0; return; }
    DWORD now = GetTickCount();
    HwndList L; int i, j, changedOrder = 0;
    if (!g_wguardUntil || now >= g_wguardUntil) { g_wguardUntil = 0; return; }
    if (g_lastInput && (LONG)(g_lastInput - g_wsnap.at) > 0) { g_wguardUntil = 0; return; }  // user took over
    visible_forms(&L);
    // windows that newly appeared: a replaced plugin's editor takes over its old
    // window's place; anything else the remote op opened gets closed again
    for (i = 0; i < L.n; i++) {
        HWND h = L.list[i];
        if (snap_index(h) >= 0 || !wnd_class_is(h, "TPluginForm")) continue;
        int heir = -1;
        for (j = 0; j < g_wsnap.n; j++)
            if (g_wsnap.w[j].plugin && (!IsWindow(g_wsnap.w[j].h) || !IsWindowVisible(g_wsnap.w[j].h))) { heir = j; break; }
        if (heir >= 0) {
            RECT r = g_wsnap.w[heir].r;
            SetWindowPos(h, NULL, r.left, r.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            g_wsnap.w[heir].h = h;            // it now stands in for the old one
            logmsg("WINDOW kept replaced plugin editor in place");
        } else {
            if (g_followPeerId[0]) {
                SetWindowPos(h, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                g_wsnap.w[g_wsnap.n < WG_MAX ? g_wsnap.n++ : WG_MAX - 1].h = h;
                logmsg("WINDOW kept plugin editor open in Follow Mode");
            } else {
                SendMessageW(h, WM_CLOSE, 0, 0);  // same as the user closing it
                logmsg("WINDOW closed editor opened by a remote op");
            }
        }
    }
    // positions
    for (i = 0; i < g_wsnap.n; i++) {
        HWND h = g_wsnap.w[i].h; RECT r;
        if (!IsWindow(h) || !IsWindowVisible(h)) continue;
        rect_in_parent(h, &r);
        if (r.left != g_wsnap.w[i].r.left || r.top != g_wsnap.w[i].r.top)
            SetWindowPos(h, NULL, g_wsnap.w[i].r.left, g_wsnap.w[i].r.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    // stacking order: compare current order of the snapshot windows with the snapshot
    visible_forms(&L);
    {
        int k = 0;
        for (i = 0; i < L.n; i++) {
            int si = snap_index(L.list[i]);
            if (si < 0) continue;
            while (k < g_wsnap.n && !IsWindowVisible(g_wsnap.w[k].h)) k++;
            if (k >= g_wsnap.n || g_wsnap.w[k].h != L.list[i]) { changedOrder = 1; break; }
            k++;
        }
    }
    if (changedOrder) {
        for (i = g_wsnap.n - 1; i >= 0; i--)          // bottom-most first, so the old top ends on top
            if (IsWindow(g_wsnap.w[i].h) && IsWindowVisible(g_wsnap.w[i].h))
                SetWindowPos(g_wsnap.w[i].h, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        logmsg("WINDOW restored stacking order");
    }
    if (g_wsnap.fg && GetForegroundWindow() != g_wsnap.fg && IsWindow(g_wsnap.fg)) SetForegroundWindow(g_wsnap.fg);
    if (g_wsnap.focus && GetFocus() != g_wsnap.focus && IsWindow(g_wsnap.focus)) SetFocus(g_wsnap.focus);
    g_wguardLast = now;
}

// ---------------- toolbar: Connect button + connection status ----------------
// Our own child window in FL's top toolbar row (FL's Delphi code doesn't know about it),
// filling the empty stretch after the meters:   [ Connect ] [ Host ]  * Not connected      TIME LEFT
// Connect opens the join dialog (session link + password), or offers to disconnect; Host opens
// the host dialog (hidden while connected). Clicking the status while hosting shows the link again.
enum { NET_OFF, NET_CONNECTING, NET_ON, NET_ERR };
#define WM_FLIM_STATUS  (WM_APP + 0x31)
#define WM_FLIM_HOSTED  (WM_APP + 0x32)    // net thread: our session is open, show its link
#define WM_FLIM_ALERT   (WM_APP + 0x33)    // net thread: show g_alert in a message box
#define BAR_H_REF       26         // bar height at FL's 41 px toolbar row; sizes below scale with it
#define BTN_W_REF       88
#define HOST_W_REF      60
static HWND     g_netBar = NULL;
static int      g_btnHover = 0, g_btnDown = 0, g_btnW = BTN_W_REF;   // 1 Connect/Exit, 2 Host, 4 Collapse/Expand
static int      g_btnX = 0;
static int      g_hostX = 0, g_hostW = HOST_W_REF;
static int      g_hudOffX = -1, g_hudOffY = -1; // offset from g_mainForm top-left (-1 = default bottom-right)
static int      g_hudDragging = 0;
static POINT    g_hudDragStart;
static int      g_hudDragOrigX = 0, g_hudDragOrigY = 0;
static HDC      g_barMemDC = NULL;
static HBITMAP  g_barMemBmp = NULL;
static int      g_barMemW = 0, g_barMemH = 0;
static HFONT    g_verFont = NULL;
static int      g_verFontH = 0;
static HFONT    g_barFont = NULL;
static int      g_barFontH = 0;
static volatile LONG g_uiWanted = 0;
static volatile LONG g_netState = NET_OFF;
static volatile LONG g_pingMs = -1;
static ULONGLONG g_lastPingSent = 0;
static CRITICAL_SECTION g_netTextLock;
static wchar_t  g_netText[256] = L"Not connected";
static char     g_myName[96];      // UTF-8, sanitized

static void net_connect(const char *url, const char *pw, int host, const char *owner);
static void samples_key(const char *hex);
static void net_disconnect(void);
static void focus_summary(char *out, int cap, const char *sep);
static void json_esc(const char *in, char *out, int cap);
static void fl_hint(const char *msg);
static void cursor_update(void);
#define CUR_TIMER     2            // net bar timer: other people's mouse arrows
#define CUR_TIMER_MS  16           // ~60 FPS smooth cursor interpolation & glow fade

// Any thread: set the status text (UTF-8) and repaint the bar.
static void net_status(int state, const char *fmt, ...) {
    char a[512];
    va_list ap; va_start(ap, fmt); _vsnprintf_s(a, sizeof(a), _TRUNCATE, fmt, ap); va_end(ap);
    EnterCriticalSection(&g_netTextLock);
    MultiByteToWideChar(CP_UTF8, 0, a, -1, g_netText, 256);
    g_netText[255] = 0;
    LeaveCriticalSection(&g_netTextLock);
    InterlockedExchange(&g_netState, state);
    logmsg("NET %s", a);
    if (g_netBar) PostMessageW(g_netBar, WM_FLIM_STATUS, 0, 0);
}

static char g_netShown[300];       // the server as shown in the status ("host[:port]", then "host[:port]/NN")
static char g_netRoot[300];        // the server alone ("host[:port]")
static NetUrl g_netUrl;            // the server of the current connection
static char g_netErr[160];         // why the server ended the current connection, if it said so
static char g_session[4];          // our session's slot ("03") once welcomed
static char g_resumeToken[80];     // leader/member secret token to resume session
static volatile uint32_t g_lastSeq = 0, g_epoch = 0;
static volatile LONG  g_syncState = 0;   // 0=Sincronizado, 1=Ajustando, 2=Divergencia
static char           g_syncDetail[64] = "";

static void sync_state_set(LONG st, const char *detail) {
    EnterCriticalSection(&g_netTextLock);
    g_syncState = st;
    if (detail && detail[0]) strncpy_s(g_syncDetail, sizeof(g_syncDetail), detail, _TRUNCATE);
    else g_syncDetail[0] = 0;
    LeaveCriticalSection(&g_netTextLock);
}

static int sync_state_get(char *outDetail, size_t cap) {
    int st;
    EnterCriticalSection(&g_netTextLock);
    st = (int)g_syncState;
    if (outDetail && cap > 0) strncpy_s(outDetail, cap, g_syncDetail, _TRUNCATE);
    LeaveCriticalSection(&g_netTextLock);
    return st;
}
static volatile LONG  g_focusedUnit = -1, g_focusedA = 0, g_focusedB = 0;
static volatile DWORD g_lastLocalEditAt = 0;
static volatile LONG  g_restartingTunnel = 0;
static volatile uint64_t g_xferDone = 0, g_xferTotal = 0;
static volatile LONG g_xferActive = 0;
static const char *g_xferWhat = "";

static DWORD WINAPI restart_tunnel_thread(LPVOID p) {
    char newUrl[300] = "", err[256] = "";
    (void)p;
    fl_hint("Recriando tunel cloudflared...");
    if (flim_lhost_restart_tunnel(newUrl, sizeof(newUrl), err, sizeof(err))) {
        EnterCriticalSection(&g_netTextLock);
        if (g_session[0]) sprintf_s(g_netShown, sizeof(g_netShown), "%s/%s", newUrl, g_session);
        LeaveCriticalSection(&g_netTextLock);
        fl_hint("Tunel recriado! Copie o novo link na HUD.");
        logmsg("LHOST tunnel recreated: %s", newUrl);
    } else {
        net_alert("Falha ao recriar tunel: %s", err[0] ? err : "erro desconhecido");
        logmsg("LHOST tunnel restart failed: %s", err);
    }
    InterlockedExchange(&g_restartingTunnel, 0);
    if (g_netBar) PostMessageW(g_netBar, WM_FLIM_STATUS, 0, 0);
    return 0;
}

static void struct_lock_pulse(const char *key, int acquire) {
    char m[96];
    if (!g_ws || !key) return;
    sprintf_s(m, sizeof(m), "{\"t\":\"%s\",\"key\":\"%s\"}", acquire ? "lock_acquire" : "lock_release", key);
    ws_send(m);
}
static char g_hostPw[256];         // hosting: the session password, until the welcome
static char g_hostedText[700];     // hosting: session + link + password, for the "you're hosting" dialog
static char g_alert[400];          // message box text (g_netTextLock)
static int  g_alertInfo;           // ... shown as information, not a warning
static volatile LONG g_hosting = 0;  // this connection hosts (vs joins)

static int bar_host_shown(void) { int st = g_netState; return !(st == NET_ON || st == NET_CONNECTING); }
// Which header button is at x: 1 = Connect / Disconnect, 2 = Host, 5 = Expand/Collapse 5-tab overlay.
static int bar_btn_at(int x) {
    if (x >= g_expX && x < g_expX + g_expW) return 5;
    if (x >= g_btnX && x < g_btnX + g_btnW) return 1;
    if (bar_host_shown() && x >= g_hostX && x < g_hostX + g_hostW) return 2;
    return 0;
}
static int bar_btns_end(void) { return bar_host_shown() ? g_hostX + g_hostW : g_btnX + g_btnW; }

// Any thread: a message box on FL's main thread.
static void net_alert_v(int info, const char *fmt, va_list ap) {
    EnterCriticalSection(&g_netTextLock);
    _vsnprintf_s(g_alert, sizeof(g_alert), _TRUNCATE, fmt, ap);
    g_alertInfo = info;
    LeaveCriticalSection(&g_netTextLock);
    if (g_netBar) PostMessageW(g_netBar, WM_FLIM_ALERT, 0, 0);
}
static void net_alert(const char *fmt, ...) { va_list ap; va_start(ap, fmt); net_alert_v(0, fmt, ap); va_end(ap); }
static void net_info(const char *fmt, ...) { va_list ap; va_start(ap, fmt); net_alert_v(1, fmt, ap); va_end(ap); }

// welcome / presence: "Connected to <server> · leader · 3 people"
static void net_show_connected(const char *m) {
    const char *p = strstr(m, "\"peers\":[");
    int n = 0;
    while (p && (p = strstr(p + 1, "\"role\":\"")) != NULL) n++;
    char where[600];
    focus_summary(where, sizeof(where), " \xC2\xB7 ");
    net_status(NET_ON, "Connected to %s \xC2\xB7 %s \xC2\xB7 %d %s%s%s", g_netShown, g_isLeader ? "leader" : "member",
               n, n == 1 ? "person" : "people", where[0] ? " \xC2\xB7 " : "", where);
}

static char g_peersJson[4096];

// Forward declarations for Dear ImGui HUD deferred actions & Phase 3 FX
static void bar_clicked(HWND h);
static void host_clicked(HWND h, int ownerMode);
static void hud_save_prefs(void);
static void bar_layout(void);
static void bar_show_menu(HWND h);
static int  cur_pat(void);
static void fx_update(void);
static void fx_reset(void);
static void fx_hide_all_windows(void);
static volatile LONG g_fxHidePending = 0;
static void fx_cleanup_windows(void);
static void fx_trigger_ping(void);
static void fx_poll_ctrl_alt_mouse(int dPing, int prevPing);
static void fx_zone_jump(int scope, int arr, int pat, int barStart, int trackStart);
static void fx_jump_to(int pl, int ctx, int tick, int track);
static int  fx_get_peer_loc(const char *peerId, char *outBuf, int cap);
static int  fx_get_peer_activity(const char *peerId, char *outAct, int cap);
static void fx_jump_peer(const char *peerId);
static void fx_toggle_follow_peer(const char *peerId);
static void follow_update(void);
static void param_pill_record(uint32_t id, uint32_t v, const char *fromId, COLORREF clr);
static void flcoop_save_checkpoint_main(const char *label);
static void flcoop_export_zip_main(void);
static void flcoop_cache_stats_cached(uint64_t *bytesOut, int *filesOut);
static int  flcoop_cache_clean(int olderThanDays);
static void flcoop_autosave_tick(void);
static volatile DWORD g_syncPlaySuppressUntil = 0;
static volatile DWORD g_syncPlayLastSend = 0;
static volatile LONG  g_syncPlayLocalState = 0;
static char g_pendingCpLabel[64] = "";
static void fx_open_cursor_chat(void);
static void fx_toggle_claim(void);
static void fx_open_sticky_note(void);
static void on_coop_fx(const char *m);
static void e6_check_flp_vsts(const unsigned char *d, size_t n);

static void cb_imgui_ws_send(const char *json) { if (json && json[0]) ws_send(json); }

static void cb_imgui_save_hotkeys(char hud, char chat, char claim, char note) {
    if (hud   >= 'A' && hud   <= 'Z') g_hkHud   = hud;
    if (chat  >= 'A' && chat  <= 'Z') g_hkChat  = chat;
    if (claim >= 'A' && claim <= 'Z') g_hkClaim = claim;
    if (note  >= 'A' && note  <= 'Z') g_hkNote  = note;
    hk_save_prefs();
}

static void cb_imgui_toggle_grid_notes(int show) {
    g_showGridNotes = show ? 1 : 0;
    hk_save_prefs();
}

static void cb_imgui_apply_profile(const char *newNameUtf8, COLORREF newRgb) {
    wchar_t rawW[96], cleanW[FLIM_NAME_MAX + 1];
    char escName[192], msg[384];
    g_myColorRgb = newRgb;
    u13_save_prefs();
    if (newNameUtf8 && newNameUtf8[0]) {
        MultiByteToWideChar(CP_UTF8, 0, newNameUtf8, -1, rawW, 96);
        if (flim_sanitize_name(rawW, cleanW, FLIM_NAME_MAX + 1)) {
            WideCharToMultiByte(CP_UTF8, 0, cleanW, -1, g_myName, sizeof(g_myName), NULL, NULL);
            flimcfg_set(L"name", cleanW);
        }
    }
    if (g_netState == NET_ON) {
        json_esc(g_myName, escName, sizeof(escName));
        sprintf_s(msg, sizeof(msg),
                  "{\"t\":\"coop\",\"action\":\"profile.update\",\"data\":{\"name\":\"%s\",\"color\":\"%s\"}}",
                  escName, g_myColorHex);
        ws_send(msg);
    }
}

static void cb_imgui_jump_zone(int scope, int arr, int pat, int barStart, int trackStart) {
    fx_zone_jump(scope, arr, pat, barStart, trackStart);
}

static void cb_imgui_set_visual_mode(int mode) {
    g_visualMode = (mode == 1) ? 1 : (mode == 2) ? 2 : 0;
    hk_save_prefs();
}

static int cb_imgui_get_peer_loc(const char *peerId, char *outBuf, int cap) {
    return fx_get_peer_loc(peerId, outBuf, cap);
}

static int cb_imgui_get_peer_activity(const char *peerId, char *outAct, int cap) {
    return fx_get_peer_activity(peerId, outAct, cap);
}

static void cb_imgui_toggle_live_jam(int enabled) {
    g_liveJamEnabled = enabled ? 1 : 0;
    hk_save_prefs();
    if (!g_liveJamEnabled) flim_midi_bridge_jam_note(-1, -1, 0);
    fl_hint(g_liveJamEnabled ? "Live Jam ligado (ouvindo teclado dos colegas)" : "Live Jam silenciado");
}

static void cb_imgui_jump_peer(const char *peerId) {
    fx_jump_peer(peerId);
}

static void cb_imgui_toggle_follow_peer(const char *peerId) {
    fx_toggle_follow_peer(peerId);
}

static void cb_imgui_set_autosave(int min) {
    g_autosaveMin = (min == 10 || min == 15) ? min : 0;
    hk_save_prefs();
}

static void cb_imgui_save_checkpoint(const char *label) {
    EnterCriticalSection(&g_netTextLock);
    strncpy_s(g_pendingCpLabel, sizeof(g_pendingCpLabel), (label && label[0]) ? label : "Checkpoint", _TRUNCATE);
    LeaveCriticalSection(&g_netTextLock);
    if (g_netBar) PostMessageW(g_netBar, WM_FLIM_UI_ACTION, (WPARAM)FLIM_ACT_SAVE_CHECKPOINT, 0);
}

static void cb_imgui_restore_checkpoint(int id) {
    char msg[128];
    if (g_netState != NET_ON || !g_isLeader || id <= 0) return;
    sprintf_s(msg, sizeof(msg), "{\"t\":\"coop\",\"action\":\"checkpoint.restore\",\"data\":{\"id\":%d}}", id);
    ws_send(msg);
    fl_hint("Restaurando checkpoint para toda a sala...");
}

static void cb_imgui_export_zip(void) {
    if (g_netBar) PostMessageW(g_netBar, WM_FLIM_UI_ACTION, (WPARAM)FLIM_ACT_EXPORT_ZIP, 0);
}

static void cb_imgui_clean_cache(int olderThanDays) {
    int days = olderThanDays > 0 ? olderThanDays : 30;
    if (g_netBar) PostMessageW(g_netBar, WM_FLIM_UI_ACTION, (WPARAM)FLIM_ACT_CLEAN_CACHE, (LPARAM)days);
}

static void cb_imgui_toggle_sync_play(int enabled) {
    char msg[128];
    g_syncPlayEnabled = enabled ? 1 : 0;
    if (g_netState != NET_ON) return;
    sprintf_s(msg, sizeof(msg), "{\"t\":\"coop\",\"action\":\"syncplay.toggle\",\"data\":{\"enabled\":%s}}",
              g_syncPlayEnabled ? "true" : "false");
    ws_send(msg);
}

// Phase 5: Recent sessions persistence (newline-separated "url|label", max 5)
static char g_recentSessionsBuf[1024] = "";
static int  g_recentSessionsLoaded = 0;

static void flcoop_load_recents(void) {
    wchar_t w[1024];
    g_recentSessionsLoaded = 1;
    g_recentSessionsBuf[0] = 0;
    flimcfg_get(L"recent_sessions", w, 1024);
    if (w[0]) {
        WideCharToMultiByte(CP_UTF8, 0, w, -1, g_recentSessionsBuf, sizeof(g_recentSessionsBuf), NULL, NULL);
        // Stored with ';' separator in INI -> convert to '\n' for ImGui
        for (char *p = g_recentSessionsBuf; *p; p++) if (*p == ';') *p = '\n';
    }
}

static void flcoop_save_recent(const char *url, const char *label) {
    if (!url || !url[0]) return;
    if (!g_recentSessionsLoaded) flcoop_load_recents();
    char cleanUrl[320], cleanLbl[96];
    strncpy_s(cleanUrl, sizeof(cleanUrl), url, _TRUNCATE);
    strncpy_s(cleanLbl, sizeof(cleanLbl), (label && label[0]) ? label : url, _TRUNCATE);
    for (char *p = cleanUrl; *p; p++) if (*p == ';' || *p == '|' || *p == '\n' || *p == '\r') *p = ' ';
    for (char *p = cleanLbl; *p; p++) if (*p == ';' || *p == '|' || *p == '\n' || *p == '\r') *p = ' ';

    char nextBuf[1024] = "";
    char iniBuf[1024] = "";
    sprintf_s(nextBuf, sizeof(nextBuf), "%s|%s", cleanUrl, cleanLbl);
    sprintf_s(iniBuf, sizeof(iniBuf), "%s|%s", cleanUrl, cleanLbl);
    int cnt = 1;
    const char *p = g_recentSessionsBuf;
    while (*p && cnt < 5) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len > 0 && len < 420) {
            char line[424];
            memcpy(line, p, len); line[len] = 0;
            if (strncmp(line, cleanUrl, strlen(cleanUrl)) != 0 || line[strlen(cleanUrl)] != '|') {
                strcat_s(nextBuf, sizeof(nextBuf), "\n");
                strcat_s(nextBuf, sizeof(nextBuf), line);
                strcat_s(iniBuf, sizeof(iniBuf), ";");
                strcat_s(iniBuf, sizeof(iniBuf), line);
                cnt++;
            }
        }
        p = nl ? (nl + 1) : (p + len);
    }
    strncpy_s(g_recentSessionsBuf, sizeof(g_recentSessionsBuf), nextBuf, _TRUNCATE);
    wchar_t w[1024];
    MultiByteToWideChar(CP_UTF8, 0, iniBuf, -1, w, 1024);
    flimcfg_set(L"recent_sessions", w);
}

static void apply_sanitized_name(const char *nameUtf8) {
    if (!nameUtf8 || !nameUtf8[0]) return;
    wchar_t rawW[128], cleanW[64];
    rawW[0] = 0; cleanW[0] = 0;
    MultiByteToWideChar(CP_UTF8, 0, nameUtf8, -1, rawW, 128);
    if (!flim_sanitize_name(rawW, cleanW, 64)) return;
    WideCharToMultiByte(CP_UTF8, 0, cleanW, -1, g_myName, sizeof(g_myName), NULL, NULL);
    flimcfg_set(L"name", cleanW);
}

static void cb_imgui_do_connect(const char *urlOrInvite, const char *password, const char *name) {
    apply_sanitized_name(name);
    if (!urlOrInvite || !urlOrInvite[0]) return;
    flcoop_save_recent(urlOrInvite, urlOrInvite);
    net_connect(urlOrInvite, password ? password : "", 0, NULL);
}

static DWORD WINAPI lhost_boot_thread(LPVOID p);
static void cb_imgui_do_host(int localHost, const char *url, const char *password, const char *ownerKey, const char *name) {
    apply_sanitized_name(name);
    if (localHost) {
        char *pwCopy = (char *)malloc(256);
        if (pwCopy) {
            strncpy_s(pwCopy, 256, password ? password : "", _TRUNCATE);
            HANDLE th = CreateThread(NULL, 0, lhost_boot_thread, pwCopy, 0, NULL);
            if (th) CloseHandle(th);
            else { SecureZeroMemory(pwCopy, 256); free(pwCopy); }
        }
    } else if (url && url[0]) {
        flcoop_save_recent(url, url);
        net_connect(url, password ? password : "", 1, (ownerKey && ownerKey[0]) ? ownerKey : NULL);
    }
}

static void cb_imgui_do_disconnect(void) {
    net_disconnect();
}

static void cb_imgui_open_logs(void) {
    wchar_t lp[MAX_PATH];
    GetTempPathW(MAX_PATH, lp);
    wcscat_s(lp, MAX_PATH, L"flcoop_engine.log");
    ShellExecuteW(NULL, L"open", lp, NULL, NULL, SW_SHOWNORMAL);
}

static void bar_render_imgui(HWND h) {
    if (!g_imguiReady || !h || g_modalOpen || g_hudDragging) return;
    char stUtf8[192] = "";
    char peersCopy[4096] = "";
    char vstCopy[512] = "";
    char baseLink[320] = "";
    EnterCriticalSection(&g_netTextLock);
    WideCharToMultiByte(CP_UTF8, 0, g_netText, -1, stUtf8, sizeof(stUtf8), NULL, NULL);
    strncpy_s(peersCopy, sizeof(peersCopy), g_peersJson, _TRUNCATE);
    strncpy_s(vstCopy, sizeof(vstCopy), g_localMissingVsts, _TRUNCATE);
    LeaveCriticalSection(&g_netTextLock);
    if (g_lhostPublicUrl[0]) strncpy_s(baseLink, sizeof(baseLink), g_lhostPublicUrl, _TRUNCATE);
    else if (g_netUrl.shown[0]) sprintf_s(baseLink, sizeof(baseLink), "%s://%s", g_netUrl.secure ? "https" : "ws", g_netUrl.shown);

    int lhostSrvAlive = 0, lhostTunAlive = 0;
    int lhostActive = flim_lhost_health(&lhostSrvAlive, &lhostTunAlive);
    char syncDetCopy[64] = "";
    int syncStateCopy = sync_state_get(syncDetCopy, sizeof(syncDetCopy));

    if (!g_recentSessionsLoaded) flcoop_load_recents();
    char hostedUtf8[700] = "";
    if (g_hostedText[0]) strncpy_s(hostedUtf8, sizeof(hostedUtf8), g_hostedText, _TRUNCATE);

    FlimImGuiCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.netState = g_netState;
    ctx.isLeader = g_isLeader ? 1 : 0;
    ctx.expanded = g_hudExpanded;
    ctx.curPat = cur_pat();
    ctx.pingMs = g_pingMs;
    ctx.statusUtf8 = stUtf8[0] ? stUtf8 : (g_netState == NET_ON ? "online" : "offline");
    ctx.peersJson = peersCopy;
    ctx.myName = g_myName;
    ctx.myId = g_myId;
    ctx.baseLinkUrl = baseLink;
    ctx.hostedLink = hostedUtf8;
    ctx.recentSessions = g_recentSessionsBuf;
    ctx.myColorRgb = &g_myColorRgb;
    ctx.lagNudgeActive = &g_lagNudgeActive;
    ctx.lagNudgeDismissed = &g_lagNudgeDismissed;
    ctx.localMissingVsts = vstCopy;
    ctx.vstBannerDismissed = &g_vstBannerDismissed;
    ctx.hkHud = &g_hkHud;
    ctx.hkChat = &g_hkChat;
    ctx.hkClaim = &g_hkClaim;
    ctx.hkNote = &g_hkNote;
    ctx.showGridNotes = &g_showGridNotes;
    ctx.visualMode = &g_visualMode;
    ctx.followPeerId = g_followPeerId;
    ctx.autosaveMin = &g_autosaveMin;
    ctx.syncPlayEnabled = &g_syncPlayEnabled;
    ctx.liveJamEnabled = &g_liveJamEnabled;
    {
        uint64_t cb = 0; int cf = 0;
        flcoop_cache_stats_cached(&cb, &cf);
        ctx.cacheBytes = (unsigned long long)cb;
        ctx.cacheFiles = cf;
    }
    ctx.syncState = syncStateCopy;
    ctx.syncDetail = syncDetCopy;
    ctx.xferActive = (int)g_xferActive;
    ctx.xferWhat = g_xferWhat;
    ctx.xferDone = (unsigned long long)g_xferDone;
    ctx.xferTotal = (unsigned long long)g_xferTotal;
    ctx.lhostActive = lhostActive;
    ctx.lhostSrvAlive = lhostSrvAlive;
    ctx.lhostTunnelAlive = lhostTunAlive;
    char mbDiag[192] = "";
    flim_midi_bridge_get_diag(mbDiag, sizeof(mbDiag), (int)g_flMajorVer);
    ctx.bridgeReady = flim_midi_bridge_is_ready();
    ctx.bridgeOnlyMode = (int)g_bridgeOnlyMode;
    ctx.bridgeScriptStale = flim_midi_bridge_script_stale();
    ctx.bridgeRttMs = flim_midi_bridge_last_rtt_ms();
    ctx.bridgeTxDropped = flim_midi_bridge_tx_dropped();
    ctx.bridgeDiagUtf8 = mbDiag;
    ctx.on_ws_send = cb_imgui_ws_send;
    ctx.on_apply_profile = cb_imgui_apply_profile;
    ctx.on_save_hotkeys = cb_imgui_save_hotkeys;
    ctx.on_toggle_grid_notes = cb_imgui_toggle_grid_notes;
    ctx.on_jump_zone = cb_imgui_jump_zone;
    ctx.get_peer_loc = cb_imgui_get_peer_loc;
    ctx.get_peer_activity = cb_imgui_get_peer_activity;
    ctx.on_set_visual_mode = cb_imgui_set_visual_mode;
    ctx.on_jump_peer = cb_imgui_jump_peer;
    ctx.on_toggle_follow_peer = cb_imgui_toggle_follow_peer;
    ctx.on_set_autosave = cb_imgui_set_autosave;
    ctx.on_save_checkpoint = cb_imgui_save_checkpoint;
    ctx.on_restore_checkpoint = cb_imgui_restore_checkpoint;
    ctx.on_export_zip = cb_imgui_export_zip;
    ctx.on_clean_cache = cb_imgui_clean_cache;
    ctx.on_toggle_sync_play = cb_imgui_toggle_sync_play;
    ctx.on_toggle_live_jam = cb_imgui_toggle_live_jam;
    ctx.on_do_connect = cb_imgui_do_connect;
    ctx.on_do_host = cb_imgui_do_host;
    ctx.on_do_disconnect = cb_imgui_do_disconnect;
    ctx.on_open_logs = cb_imgui_open_logs;

    int act = flim_imgui_render(&ctx);
    if (act != FLIM_ACT_NONE) PostMessageW(h, WM_FLIM_UI_ACTION, (WPARAM)act, 0);
    bar_layout();
}

static void bar_paint(HWND h) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    if (g_imguiReady) {
        EndPaint(h, &ps);
        bar_render_imgui(h);
        return;
    }
    RECT rc; GetClientRect(h, &rc);
    int W = rc.right, H = rc.bottom, st = g_netState;
    if (W <= 0 || H <= 0) { EndPaint(h, &ps); return; }

    // Cached offscreen backbuffer: only reallocate when HUD dimensions change.
    if (!g_barMemDC || !g_barMemBmp || g_barMemW != W || g_barMemH != H) {
        if (g_barMemBmp) DeleteObject(g_barMemBmp);
        if (!g_barMemDC) g_barMemDC = CreateCompatibleDC(dc);
        g_barMemBmp = CreateCompatibleBitmap(dc, W, H);
        g_barMemW = W; g_barMemH = H;
    }
    HDC mem = g_barMemDC;
    HGDIOBJ oldBmp = SelectObject(mem, g_barMemBmp), oldFont;

    // Monochrome ASCII container with crisp 1px border.
    {
        HBRUSH bg = CreateSolidBrush(FLIM_CLR_BG);
        HPEN border = CreatePen(PS_SOLID, 1, st == NET_ON ? FLIM_CLR_BORDERHI : FLIM_CLR_BORDER);
        HGDIOBJ ob = SelectObject(mem, bg), op = SelectObject(mem, border);
        Rectangle(mem, 0, 0, W, H);
        SelectObject(mem, ob); SelectObject(mem, op);
        DeleteObject(bg); DeleteObject(border);
    }

    int hdrH = 28;
    if (!g_barFont || g_barFontH != hdrH) {
        if (g_barFont) DeleteObject(g_barFont);
        g_barFontH = hdrH;
        g_barFont = CreateFontW(-(hdrH * 13 / BAR_H_REF), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    }
    if (!g_verFont || g_verFontH != hdrH) {
        if (g_verFont) DeleteObject(g_verFont);
        g_verFontH = hdrH;
        g_verFont = CreateFontW(-(hdrH * 11 / BAR_H_REF), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    }
    SetBkMode(mem, TRANSPARENT);
    oldFont = SelectObject(mem, g_barFont);

    // Drag grip "::" on the left
    {
        RECT gr = { 4, 0, 22, hdrH };
        SetTextColor(mem, FLIM_CLR_MUTED);
        DrawTextW(mem, L"::", -1, &gr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }

    {
        int b, on = (st == NET_ON || st == NET_CONNECTING);
        int maxB = on ? 1 : 2;
        for (b = 1; b <= maxB; b++) {
            int bx = b == 1 ? g_btnX : g_hostX;
            int bw = b == 1 ? g_btnW : g_hostW;
            COLORREF face = g_btnDown == b ? FLIM_CLR_PRESS : g_btnHover == b ? FLIM_CLR_HOVER : FLIM_CLR_SURFACE;
            COLORREF bdr  = g_btnHover == b ? FLIM_CLR_BORDERHI : FLIM_CLR_BORDER;
            HBRUSH fb = CreateSolidBrush(face);
            HPEN pen = CreatePen(PS_SOLID, 1, bdr);
            HGDIOBJ ob = SelectObject(mem, fb), op = SelectObject(mem, pen);
            RECT br = { bx, 3, bx + bw, hdrH - 3 };
            Rectangle(mem, br.left, br.top, br.right, br.bottom);
            SelectObject(mem, ob); SelectObject(mem, op); DeleteObject(fb); DeleteObject(pen);
            SetTextColor(mem, FLIM_CLR_FG);
            if (g_btnDown == b) OffsetRect(&br, 0, 1);
            DrawTextW(mem, b == 2 ? L"HOST" : (on ? L"SAIR" : L"CONECTAR"), -1, &br, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }

        // Status line
        int x = bar_btns_end() + 8;
        RECT tr;
        int rightLim = g_expX - 6;
        if (rightLim > x + 16) {
            const wchar_t *sym = st == NET_ON ? (g_lagNudgeActive ? L"\x25B2 " : L"\x25CF ") : st == NET_CONNECTING ? L"\x25CB " : st == NET_ERR ? L"\x25B2 " : L"\x25CB ";
            wchar_t line[320];
            LONG pms = g_pingMs;
            EnterCriticalSection(&g_netTextLock);
            if (st == NET_ON && pms >= 0) swprintf_s(line, 320, L"%s%ldms \x00B7 %s", sym, pms, g_netText);
            else swprintf_s(line, 320, L"%s%s", sym, g_netText);
            LeaveCriticalSection(&g_netTextLock);
            SelectObject(mem, g_verFont);
            SetRect(&tr, x, 0, rightLim, hdrH);
            SetTextColor(mem, (st == NET_ON || st == NET_ERR) ? FLIM_CLR_FG : FLIM_CLR_MUTED);
            DrawTextW(mem, line, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            SelectObject(mem, g_barFont);
        }

        // Expand/collapse 6-tab overlay button ("=" / "v")
        {
            COLORREF face = g_btnDown == 5 ? FLIM_CLR_PRESS : (g_btnHover == 5 || g_hudExpanded) ? FLIM_CLR_HOVER : FLIM_CLR_SURFACE;
            COLORREF bdr  = (g_btnHover == 5 || g_hudExpanded) ? FLIM_CLR_BORDERHI : FLIM_CLR_BORDER;
            HBRUSH fb = CreateSolidBrush(face);
            HPEN pen = CreatePen(PS_SOLID, 1, bdr);
            HGDIOBJ ob = SelectObject(mem, fb), op = SelectObject(mem, pen);
            RECT er = { g_expX, 3, g_expX + g_expW, hdrH - 3 };
            Rectangle(mem, er.left, er.top, er.right, er.bottom);
            SelectObject(mem, ob); SelectObject(mem, op); DeleteObject(fb); DeleteObject(pen);
            SetTextColor(mem, FLIM_CLR_FG);
            if (g_btnDown == 5) OffsetRect(&er, 0, 1);
            DrawTextW(mem, g_hudExpanded ? L"v" : L"=", -1, &er, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }
    }

    BitBlt(dc, 0, 0, W, H, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldFont);
    SelectObject(mem, oldBmp);
    EndPaint(h, &ps);
}

static void hud_save_prefs(void) {
    wchar_t buf[32];
    swprintf_s(buf, 32, L"%d", g_hudOffX); flimcfg_set(L"hud_x", buf);
    swprintf_s(buf, 32, L"%d", g_hudOffY); flimcfg_set(L"hud_y", buf);
    flimcfg_set(L"hud_expanded", g_hudExpanded ? L"1" : L"0");
}

// Floating draggable 2-state HUD anchored relative to FL Studio's main window.
static void bar_layout(void) {
    RECT flRc, cur;
    int h = 38, w, x, y, flW, flH;
    if (!g_netBar || !g_mainForm || !IsWindow(g_mainForm) || g_hudDragging) return;
    if (IsIconic(g_mainForm) || !IsWindowVisible(g_mainForm)) {
        if (IsWindowVisible(g_netBar)) ShowWindow(g_netBar, SW_HIDE);
        return;
    }
    if (!IsWindowVisible(g_netBar)) ShowWindow(g_netBar, SW_SHOWNOACTIVATE);

    GetWindowRect(g_mainForm, &flRc);
    flW = flRc.right - flRc.left;
    flH = flRc.bottom - flRc.top;

    int hasPop = g_imguiReady ? flim_imgui_has_popup() : 0;
    int needLarge = g_hudExpanded || hasPop;
    w = g_hudExpanded ? 600 : (hasPop ? 484 : 440);
    h = g_hudExpanded ? 540 : (hasPop ? 468 : 38);
    if (w > flW - 32) w = flW - 32;
    if (h > flH - 40) h = flH - 40;
    if (w < 260) w = 260;

    // Allow keyboard focus when expanded or showing a unified Option 1 popup without stealing focus when compact.
    int styleChanged = 0;
    {
        LONG_PTR ex = GetWindowLongPtrW(g_netBar, GWL_EXSTYLE);
        LONG_PTR want = needLarge ? (ex & ~WS_EX_NOACTIVATE) : (ex | WS_EX_NOACTIVATE);
        if (want != ex) {
            SetWindowLongPtrW(g_netBar, GWL_EXSTYLE, want);
            styleChanged = 1;
            if (!needLarge && GetFocus() == g_netBar && g_mainForm && IsWindow(g_mainForm)) {
                SetFocus(g_mainForm);
            }
        }
    }

    g_expW = 24;
    g_expX = w - g_expW - 6;
    g_btnX = 24;
    g_btnW = (g_netState == NET_ON || g_netState == NET_CONNECTING) ? 54 : 76;
    g_hostX = g_btnX + g_btnW + 4;
    g_hostW = 48;

    // Default compact position: bottom-right inside FL Studio (far from top toolbar).
    // g_hudOffX / g_hudOffY ALWAYS store the compact bar's position so expanding/popups never clobber it.
    {
        int cw = 440, ch = 38;
        if (cw > flW - 32) cw = flW - 32;
        if (cw < 260) cw = 260;
        if (g_hudOffX < 0 || g_hudOffY < 0) {
            g_hudOffX = flW - cw - 18;
            g_hudOffY = flH - ch - 26;
        }
        if (g_hudOffX > flW - cw - 8) g_hudOffX = flW - cw - 8;
        if (g_hudOffY > flH - ch - 8) g_hudOffY = flH - ch - 8;
        if (g_hudOffX < 8) g_hudOffX = 8;
        if (g_hudOffY < 8) g_hudOffY = 8;

        int drawX = g_hudOffX;
        int drawY = g_hudOffY;
        if (needLarge) {
            // Grow upward/leftward when anchored near the bottom/right so the panel stays on-screen.
            if (drawY + h > flH - 8) drawY = g_hudOffY + ch - h;
            if (drawX + w > flW - 8) drawX = g_hudOffX + cw - w;
            if (drawX > flW - w - 8) drawX = flW - w - 8;
            if (drawY > flH - h - 8) drawY = flH - h - 8;
            if (drawX < 8) drawX = 8;
            if (drawY < 8) drawY = 8;
        }
        x = flRc.left + drawX;
        y = flRc.top + drawY;
    }
    GetWindowRect(g_netBar, &cur);
    if (styleChanged || cur.left != x || cur.top != y || cur.right - cur.left != w || cur.bottom - cur.top != h) {
        SetWindowPos(g_netBar, NULL, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE | (styleChanged ? SWP_FRAMECHANGED : 0));
        if (g_imguiReady) flim_imgui_resize(w, h);
        InvalidateRect(g_netBar, NULL, FALSE);
    }
}

// Main thread (the bar's click): open unified Phase 5 dark popup.
static void bar_clicked(HWND h) {
    if (g_netState == NET_ON || g_netState == NET_CONNECTING)
        flim_imgui_open_popup(FLIM_POP_DISCONNECT, "Desconectar", "", "", 0);
    else
        flim_imgui_open_popup(FLIM_POP_CONNECT, "Conectar / Criar Sala", "", "", 0);
    bar_layout();
    if (h) {
        SetForegroundWindow(h);
        SetFocus(h);
        InvalidateRect(h, NULL, FALSE);
    }
}

static DWORD WINAPI lhost_boot_thread(LPVOID p) {
    char *pw = (char *)p;
    char pubUrl[300], err[256];
    net_status(NET_CONNECTING, "Iniciando servidor local + tunel...");
    if (!flim_lhost_start(g_hinst, pubUrl, sizeof(pubUrl), err, sizeof(err))) {
        net_status(NET_ERR, "%s", err);
        net_alert("Host local falhou: %s", err);
    } else {
        char localUrl[64];
        sprintf_s(localUrl, sizeof(localUrl), "ws://127.0.0.1:%d", g_lhostPort);
        net_connect(localUrl, pw, 1, g_lhostOwnerKey);
    }
    SecureZeroMemory(pw, 256);
    free(pw);
    return 0;
}

// Main thread (Host's click; ownerMode = Ctrl was held): open unified Phase 5 dark popup.
static void host_clicked(HWND h, int ownerMode) {
    if (!bar_host_shown()) return;
    flim_imgui_open_popup(FLIM_POP_HOST, "Conectar / Criar Sala", "", "", ownerMode);
    bar_layout();
    if (h) {
        SetForegroundWindow(h);
        SetFocus(h);
        InvalidateRect(h, NULL, FALSE);
    }
}

static void bar_show_menu(HWND h) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    int on = (g_netState == NET_ON || g_netState == NET_CONNECTING);
    if (g_netState == NET_ON) {
        // List connected peers at the top of the menu
        EnterCriticalSection(&g_netTextLock);
        const char *p = strstr(g_peersJson, "\"name\":\"");
        int shown = 0;
        while (p && shown < 12) {
            char nm[64]; wchar_t wnm[96];
            const char *q = strchr(p + 8, '"');
            if (!q) break;
            size_t len = (size_t)(q - (p + 8));
            if (len >= sizeof(nm)) len = sizeof(nm) - 1;
            memcpy(nm, p + 8, len); nm[len] = 0;
            const char *rl = strstr(q, "\"role\":\"");
            int isL = rl && strncmp(rl + 8, "leader", 6) == 0 && (!strstr(q, "\"name\":\"") || rl < strstr(q, "\"name\":\""));
            wchar_t rawW[64];
            MultiByteToWideChar(CP_UTF8, 0, nm, -1, rawW, 64);
            swprintf_s(wnm, 96, isL ? L"[*] %s (host)" : L"[.] %s", rawW);
            AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, wnm);
            shown++;
            p = strstr(q, "\"name\":\"");
        }
        LeaveCriticalSection(&g_netTextLock);
        if (shown) AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    }
    if (!on) {
        AppendMenuW(menu, MF_STRING, 101, L"Conectar...");
        AppendMenuW(menu, MF_STRING, 102, L"Hostear sala...");
    } else {
        if (g_hostedText[0] && g_netState == NET_ON) {
            AppendMenuW(menu, MF_STRING, 104, L"Ver / copiar link da sala");
            AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
        }
        AppendMenuW(menu, MF_STRING, 103, L"Desconectar");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, 106, L"Abrir logs");
    RECT rc; GetWindowRect(h, &rc);
    int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_LEFTALIGN | TPM_TOPALIGN,
                             rc.left, rc.bottom, 0, h, NULL);
    DestroyMenu(menu);
    if (cmd == 101 || cmd == 103) bar_clicked(h);
    else if (cmd == 102) host_clicked(h, GetKeyState(VK_CONTROL) < 0);
    else if (cmd == 104) PostMessageW(h, WM_FLIM_HOSTED, 0, 0);
    else if (cmd == 106) {
        wchar_t lp[MAX_PATH];
        GetTempPathW(MAX_PATH, lp);
        wcscat_s(lp, MAX_PATH, L"flcoop_engine.log");
        ShellExecuteW(NULL, L"open", lp, NULL, NULL, SW_SHOWNORMAL);
    }
}

static LRESULT CALLBACK bar_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    // Native Windows drag across the entire header bar (excluding interactive header buttons)
    if (g_imguiReady && m == WM_LBUTTONDOWN) {
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
        if (flim_imgui_can_drag_header(x, y)) {
            ReleaseCapture();
            SendMessageW(h, WM_NCLBUTTONDOWN, HTCAPTION, 0);
            return 0;
        }
        if ((g_hudExpanded || flim_imgui_has_popup()) && GetFocus() != h) {
            SetFocus(h);
        }
    }
    if (g_imguiReady && !g_hudDragging && !g_modalOpen) {
        if (flim_imgui_wndproc(h, m, wp, lp)) return TRUE;
    }
    switch (m) {
    case WM_PAINT: bar_paint(h); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_ENTERSIZEMOVE:
        g_hudDragging = 1;
        return 0;
    case WM_EXITSIZEMOVE: {
        g_hudDragging = 0;
        if (g_mainForm && IsWindow(g_mainForm)) {
            RECT flRc, wr;
            GetWindowRect(g_mainForm, &flRc);
            GetWindowRect(h, &wr);
            if (!g_hudExpanded && !(g_imguiReady && flim_imgui_has_popup())) {
                g_hudOffX = wr.left - flRc.left;
                g_hudOffY = wr.top - flRc.top;
                hud_save_prefs();
            }
        }
        return 0;
    }
    case WM_CAPTURECHANGED:
        g_hudDragging = 0;
        return 0;
    case WM_FLIM_STATUS: InvalidateRect(h, NULL, FALSE); return 0;
    case WM_FLIM_UI_ACTION: {
        int act = (int)wp;
        if (act == FLIM_ACT_CONNECT) {
            bar_clicked(h);
        } else if (act == FLIM_ACT_HOST || act == FLIM_ACT_HOST_CTRL) {
            host_clicked(h, (act == FLIM_ACT_HOST_CTRL) ? 1 : 0);
        } else if (act == FLIM_ACT_OPEN_MENU) {
            if (g_imguiReady) {
                flim_imgui_open_popup(FLIM_POP_CTX_MENU, "flcoop", "", "", 0);
                bar_layout();
            } else {
                g_modalOpen = 1; bar_show_menu(h); g_modalOpen = 0;
            }
        } else if (act == FLIM_ACT_CMD_PALETTE) {
            if (g_imguiReady) {
                flim_imgui_open_popup(FLIM_POP_CMD_PALETTE, "Acoes Rapidas (Ctrl+K)", "", "", 0);
                bar_layout();
                SetForegroundWindow(h);
                SetFocus(h);
            }
        } else if (act == FLIM_ACT_VST_CHECK) {
            if (g_imguiReady) {
                flim_imgui_open_popup(FLIM_POP_VST_CHECK, "Raio-X de Plugins (VST Check)", "", "", 0);
                bar_layout();
            }
        } else if (act == FLIM_ACT_TOGGLE_EXPAND) {
            g_hudExpanded = !g_hudExpanded;
            hud_save_prefs();
            bar_layout();
        } else if (act == FLIM_ACT_CURSOR_CHAT) {
            fx_open_cursor_chat();
        } else if (act == FLIM_ACT_CLAIM_CUR) {
            fx_toggle_claim();
        } else if (act == FLIM_ACT_STICKY_NOTE) {
            fx_open_sticky_note();
        } else if (act == FLIM_ACT_RESYNC_NOW) {
            if (g_netState == NET_ON && !g_projBusy) {
                sync_state_set(1, "projeto");
                if (g_isLeader) enqueue_unit(T_PROJSNAP, 0, 0, 0, 0, NULL);
                else ws_send("{\"t\":\"op\",\"op\":{\"kind\":\"state.req\"}}");
                fl_hint("Ressincronizando sessao...");
            }
        } else if (act == FLIM_ACT_RESTART_TUNNEL) {
            if (!InterlockedExchange(&g_restartingTunnel, 1)) {
                HANDLE th = CreateThread(NULL, 0, restart_tunnel_thread, NULL, 0, NULL);
                if (th) CloseHandle(th);
                else InterlockedExchange(&g_restartingTunnel, 0);
            }
        } else if (act == FLIM_ACT_SAVE_CHECKPOINT) {
            char lbl[64];
            EnterCriticalSection(&g_netTextLock);
            strncpy_s(lbl, sizeof(lbl), g_pendingCpLabel[0] ? g_pendingCpLabel : "Checkpoint", _TRUNCATE);
            g_pendingCpLabel[0] = 0;
            LeaveCriticalSection(&g_netTextLock);
            flcoop_save_checkpoint_main(lbl);
        } else if (act == FLIM_ACT_EXPORT_ZIP) {
            flcoop_export_zip_main();
        } else if (act == FLIM_ACT_CLEAN_CACHE) {
            int days = (int)lp > 0 ? (int)lp : 30;
            int removed = flcoop_cache_clean(days);
            char hb[96];
            sprintf_s(hb, sizeof(hb), "Cache limpo (>%d dias): %d arquivo(s) removido(s)", days, removed);
            fl_hint(hb);
        }
        InvalidateRect(h, NULL, FALSE);
        return 0;
    }
    case WM_FLIM_HOSTED: {
        if (!g_hostedText[0]) return 0;
        flim_imgui_open_popup(FLIM_POP_HOSTED, "Sala Criada", g_hostedText, "", 0);
        bar_layout();
        SetForegroundWindow(h);
        InvalidateRect(h, NULL, FALSE);
        return 0;
    }
    case WM_FLIM_ALERT: {
        char u8[400] = "";
        wchar_t w[400];
        EnterCriticalSection(&g_netTextLock);
        int info;
        strncpy_s(u8, sizeof(u8), g_alert, _TRUNCATE);
        MultiByteToWideChar(CP_UTF8, 0, g_alert, -1, w, 400);
        g_alert[0] = 0;
        info = g_alertInfo;
        LeaveCriticalSection(&g_netTextLock);
        if (!u8[0]) return 0;
        if (g_imguiReady) {
            flim_imgui_open_popup(FLIM_POP_ALERT, info ? "Aviso" : "Atencao", u8, "", 0);
            bar_layout();
            return 0;
        }
        g_modalOpen = 1;
        MessageBoxW(g_mainForm ? g_mainForm : h, w, L"flcoop", MB_OK | (info ? MB_ICONINFORMATION : MB_ICONWARNING));
        g_modalOpen = 0;
        return 0;
    }
    case WM_NOTIFY:
    case WM_DESTROY:
        fx_cleanup_windows();
        if (g_imguiReady) { flim_imgui_shutdown(); g_imguiReady = 0; }
        return 0;
    case WM_TIMER:
        if (g_modalOpen) return 0;
        if (wp == CUR_TIMER) {
            if (InterlockedExchange(&g_fxHidePending, 0)) fx_hide_all_windows();
            if (g_netState == NET_ON) { cursor_update(); glow_update(); fx_update(); follow_update(); flcoop_autosave_tick(); }
            {   // 60Hz hotkey polling (responsive, zero conflict with FL Studio)
                static int prevHud = 0, prevPing = 0, prevChat = 0, prevClaim = 0, prevNote = 0;
                int ctrlAlt = (GetAsyncKeyState(VK_CONTROL) < 0) && (GetAsyncKeyState(VK_MENU) < 0);
                HWND fg = GetForegroundWindow();
                DWORD fgPid = 0;
                if (fg) GetWindowThreadProcessId(fg, &fgPid);
                int flActive = (fg == g_mainForm || fg == h || (fgPid && fgPid == GetCurrentProcessId()));
                int dHud   = ctrlAlt && (GetAsyncKeyState((int)(unsigned char)g_hkHud)   < 0);
                int dPing  = ctrlAlt && (GetAsyncKeyState(VK_LBUTTON) < 0);
                int dChat  = ctrlAlt && (GetAsyncKeyState((int)(unsigned char)g_hkChat)  < 0);
                int dClaim = ctrlAlt && (GetAsyncKeyState((int)(unsigned char)g_hkClaim) < 0);
                int dNote  = ctrlAlt && (GetAsyncKeyState((int)(unsigned char)g_hkNote)  < 0);
                if (flActive) {
                    if (dHud && !prevHud) {
                        g_hudExpanded = !g_hudExpanded;
                        hud_save_prefs();
                        bar_layout(); InvalidateRect(h, NULL, FALSE);
                    }
                    if (g_netState == NET_ON) {
                        fx_poll_ctrl_alt_mouse(dPing, prevPing);
                        if (dChat  && !prevChat)  fx_open_cursor_chat();
                        if (dClaim && !prevClaim) fx_toggle_claim();
                        if (dNote  && !prevNote)  fx_open_sticky_note();
                    }
                }
                prevHud = dHud; prevPing = dPing; prevChat = dChat;
                prevClaim = dClaim; prevNote = dNote;
            }
            if (g_imguiReady && IsWindowVisible(h) && !g_hudDragging) {
                POINT pt; RECT wr;
                GetCursorPos(&pt); GetWindowRect(h, &wr);
                if (g_hudExpanded || PtInRect(&wr, pt)) bar_render_imgui(h);
            }
        } else {
            bar_layout();
            u9_update_ping(g_pingMs, g_netState == NET_ON);
            if (g_netState == NET_ON) {
                ULONGLONG now64 = GetTickCount64();
                if (now64 - g_lastPingSent >= 3000) {
                    char pm[64];
                    g_lastPingSent = now64;
                    sprintf_s(pm, sizeof(pm), "{\"t\":\"ping\",\"ts\":%llu}", now64);
                    ws_send(pm);
                }
            }
            if (g_imguiReady && IsWindowVisible(h) && !g_hudDragging) bar_render_imgui(h);
        }
        return 0;
    case WM_SETCURSOR: {
        if (g_imguiReady) return DefWindowProcW(h, m, wp, lp);
        POINT p; GetCursorPos(&p); ScreenToClient(h, &p);
        int b = bar_btn_at(p.x);
        SetCursor(LoadCursor(NULL, b ? IDC_HAND : IDC_SIZEALL));
        return TRUE;
    }
    case WM_MOUSEMOVE: {
        if (g_imguiReady) { bar_render_imgui(h); return 0; }
        if (g_hudDragging) {
            POINT pt; GetCursorPos(&pt);
            RECT flRc, cur;
            GetWindowRect(g_mainForm, &flRc);
            GetWindowRect(h, &cur);
            int w = cur.right - cur.left, hh = cur.bottom - cur.top;
            int nx = g_hudDragOrigX + (pt.x - g_hudDragStart.x);
            int ny = g_hudDragOrigY + (pt.y - g_hudDragStart.y);
            g_hudOffX = nx - flRc.left;
            g_hudOffY = ny - flRc.top;
            SetWindowPos(h, NULL, nx, ny, w, hh, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        int x = (short)LOWORD(lp), on = bar_btn_at(x);
        if (on != g_btnHover) { g_btnHover = on; InvalidateRect(h, NULL, FALSE); }
        if (on) { TRACKMOUSEEVENT t = { sizeof(t), TME_LEAVE, h, 0 }; TrackMouseEvent(&t); }
        else if (x >= bar_btns_end() && g_netState == NET_ON) {
            static char last[1200];
            char where[1200];
            focus_summary(where, sizeof(where), "   |   ");
            if (where[0] && strcmp(where, last) != 0) { strcpy_s(last, sizeof(last), where); fl_hint(where); }
        }
        return 0;
    }
    case WM_MOUSELEAVE: g_btnHover = 0; InvalidateRect(h, NULL, FALSE); return 0;
    case WM_LBUTTONDOWN: {
        if (g_imguiReady) { bar_render_imgui(h); return 0; }
        int x = (short)LOWORD(lp);
        int b = bar_btn_at(x);
        if (b) {
            g_btnDown = b; SetCapture(h); InvalidateRect(h, NULL, FALSE);
        } else {
            RECT wr; GetWindowRect(h, &wr);
            GetCursorPos(&g_hudDragStart);
            g_hudDragOrigX = wr.left; g_hudDragOrigY = wr.top;
            g_hudDragging = 1;
            SetCapture(h);
        }
        return 0;
    }
    case WM_RBUTTONUP:
        if (g_imguiReady) { bar_render_imgui(h); return 0; }
        bar_show_menu(h);
        return 0;
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_CHAR:
    case WM_MOUSEWHEEL:
        if (g_imguiReady) { bar_render_imgui(h); return 0; }
        break;
    case WM_LBUTTONUP:
        if (g_imguiReady) { bar_render_imgui(h); return 0; }
        if (g_hudDragging) {
            g_hudDragging = 0;
            ReleaseCapture();
            hud_save_prefs();
            return 0;
        }
        if (g_btnDown) {
            RECT rc; POINT p = { (short)LOWORD(lp), (short)HIWORD(lp) };
            int b = g_btnDown;
            GetClientRect(h, &rc);
            g_btnDown = 0; g_btnHover = 0; ReleaseCapture(); InvalidateRect(h, NULL, FALSE);
            if (PtInRect(&rc, p) && p.y < 38 && bar_btn_at(p.x) == b) {
                if (b == 5) { g_hudExpanded = !g_hudExpanded; hud_save_prefs(); bar_layout(); InvalidateRect(h, NULL, FALSE); }
                else if (b == 1) bar_clicked(h);
                else if (b == 2) host_clicked(h, GetKeyState(VK_CONTROL) < 0);
            }
        }
        return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

// Main thread only.
static void ui_create(void) {
    wchar_t v[32];
    if (g_netBar || !g_mainForm) return;
    flimcfg_get(L"hud_x", v, 32); if (v[0]) g_hudOffX = _wtoi(v);
    flimcfg_get(L"hud_y", v, 32); if (v[0]) g_hudOffY = _wtoi(v);
    flimcfg_get(L"hud_expanded", v, 32); if (v[0]) g_hudExpanded = (v[0] == L'1');
    u13_load_prefs();

    WNDCLASSW wc; memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = bar_proc;
    wc.hInstance = g_hinst;
    wc.lpszClassName = L"FlimNetBar";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassW(&wc);
    g_netBar = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"FlimNetBar", L"flcoop",
                               WS_POPUP | WS_VISIBLE, 0, 0, 1, 1, g_mainForm, NULL, g_hinst, NULL);
    if (!g_netBar) { logmsg("UI: CreateWindow failed %lu", GetLastError()); return; }
    bar_layout();
    {
        RECT cr; GetClientRect(g_netBar, &cr);
        g_imguiReady = flim_imgui_init(g_netBar, cr.right, cr.bottom);
        logmsg("UI Dear ImGui DX11 init: %s (%ldx%ld)", g_imguiReady ? "OK" : "fallback GDI", cr.right, cr.bottom);
    }
    SetTimer(g_netBar, 1, 120, NULL);        // follow FL's window moves/resizes smoothly
    SetTimer(g_netBar, CUR_TIMER, CUR_TIMER_MS, NULL);   // other people's arrows follow our scroll / zoom
    if (g_hostedText[0]) PostMessageW(g_netBar, WM_FLIM_HOSTED, 0, 0);   // auto-connect was quicker than FL's UI
    if (g_alert[0]) PostMessageW(g_netBar, WM_FLIM_ALERT, 0, 0);
    {
        RECT b; GetWindowRect(g_netBar, &b);
        logmsg("UI floating HUD %p owned by %p at %ld,%ld %ldx%ld", (void *)g_netBar, (void *)g_mainForm,
               b.left, b.top, b.right - b.left, b.bottom - b.top);
    }
}

// ---------------- project sync ----------------
// A project load/new/close is never replayed piece by piece. The engine enters
// "project mode": nothing is sent, every param change is absorbed, and only project
// tasks run on FL's thread. When FL's load is over and things are quiet, all baselines
// are re-taken. The leader then sends the project FILE (members open the same .flp);
// a member that loaded something on its own asks the leader for its project instead.
// Both sides work on "<name>_flim_MMDD_hhmm.flp" so Ctrl+S never touches the original file
// and reopening the original never overwrites an earlier session's copy.
static volatile LONG  g_inHook = 0;
static volatile LONG  g_projBusy = 0;          // project mode
static volatile LONG  g_projRemote = 0;        // member: loading the leader's project
static volatile LONG  g_projDoneQueued = 0;
static volatile DWORD g_projSince = 0;
static volatile DWORD g_closingUntil = 0;      // FL is closing: never broadcast what teardown does
static CRITICAL_SECTION g_heldLock;            // member: ops that arrived during a project load
static CRITICAL_SECTION g_handleMsgLock;       // serializes handle_msg across netThread / inThread
static volatile LONG g_pendingStateReq = 0;    // leader: deferred state.req received while g_projBusy
static void replay_held_and_end(void);
static char **g_held = NULL;
static int    g_nheld = 0, g_capheld = 0;

#define PROJ_SETTLE_MS  1500    // quiet time after FL's load before baselines are re-taken
#define PROJ_MAX_MS     180000  // give up waiting for quiet after this long

static void handle_msg(const char *m);

static int closing_now(void) { return g_closingUntil && (LONG)(GetTickCount() - g_closingUntil) < 0; }

static void fl_ustr(uint64_t va, wchar_t *out, int cap);
static wchar_t g_projNameAtBegin[MAX_PATH];     // FL's project file when the project change began

static void proj_begin(const char *why) {
    if (InterlockedExchange(&g_projBusy, 1) == 0) {
        fl_ustr(PROJNAME_VA, g_projNameAtBegin, MAX_PATH);
        g_projSince = GetTickCount();
        InterlockedExchange(&g_projRemote, 0);
        InterlockedExchange(&g_projDoneQueued, 0);
        logmsg("PROJECT change (%s): sync paused until FL settles", why);
    }
}

static void *fl_form(void) {
    __try { return **(void ***)(g_flBase + (MAINOBJ_VA - IMG_BASE)); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return NULL; }
}
static void *fl_project(void) {
    __try { char *h = **(char ***)(g_flBase + (FLPROJ_VA - IMG_BASE)); return *(void **)(h + 0x10); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return NULL; }
}
// FL is inside an .flp load (its open handler parks a busy object on the form meanwhile).
static int fl_loading(void) {
    char *f = (char *)fl_form();
    if (!f) return 0;
    __try { return *(void **)(f + FORM_BUSY) != NULL; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
// Copy of one of FL's UnicodeString globals ('' if empty).
static void fl_ustr(uint64_t va, wchar_t *out, int cap) {
    out[0] = 0;
    __try {
        const wchar_t *s = *(const wchar_t **)(g_flBase + (va - IMG_BASE));
        if (s) wcsncpy_s(out, cap, s, _TRUNCATE);
    } __except (EXCEPTION_EXECUTE_HANDLER) { out[0] = 0; }
}
// A Delphi literal string FL may keep a pointer to: never freed (a few hundred bytes per load).
static wchar_t *dstr_keep(const wchar_t *s) {
    int n = (int)wcslen(s);
    unsigned char *m = (unsigned char *)calloc(1, 16 + (n + 1) * 2);
    *(uint16_t *)(m + 4) = 1200; *(uint16_t *)(m + 6) = 2;
    *(int32_t *)(m + 8) = -1;    *(int32_t *)(m + 12) = n;
    memcpy(m + 16, s, (size_t)n * 2);
    return (wchar_t *)(m + 16);
}

static unsigned char *read_file_w(const wchar_t *path, size_t *n) {
    FILE *f = NULL;
    *n = 0;
    if (_wfopen_s(&f, path, L"rb") != 0 || !f) return NULL;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *buf = (unsigned char *)malloc(sz > 0 ? sz : 1);
    *n = fread(buf, 1, sz > 0 ? sz : 0, f);
    fclose(f);
    return buf;
}
static int write_file_w(const wchar_t *path, const unsigned char *d, size_t n) {
    FILE *f = NULL;
    if (_wfopen_s(&f, path, L"wb") != 0 || !f) return 0;
    size_t w = fwrite(d, 1, n, f);
    fclose(f);
    return w == n;
}
static int file_exists_w(const wchar_t *p) {
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static int ends_with_ci(const wchar_t *s, const wchar_t *suf) {
    size_t a = wcslen(s), b = wcslen(suf);
    return a >= b && _wcsicmp(s + a - b, suf) == 0;
}
static const wchar_t *base_name(const wchar_t *p) {
    const wchar_t *b = wcsrchr(p, L'\\'), *c = wcsrchr(p, L'/');
    if (c && (!b || c > b)) b = c;
    return b ? b + 1 : p;
}
// "<stem>_flim.flp", "<stem>_flcoop.flp", "<stem>_flim_MMDD_hhmm.flp" or "<stem>_flcoop_MMDD_hhmm.flp":
// already a session copy, work on it directly.
static int is_flim_name(const wchar_t *p) {
    size_t n = wcslen(p);
    int i;
    if (ends_with_ci(p, L"_flim.flp") || ends_with_ci(p, L"_flcoop.flp")) return 1;
    if (n >= 19 && _wcsicmp(p + n - 4, L".flp") == 0) {
        const wchar_t *t = p + n - 19;                 // "_flim_MMDD_hhmm.flp"
        if (_wcsnicmp(t, L"_flim_", 6) == 0 && t[10] == L'_') {
            int ok = 1;
            for (i = 6; i < 15; i++) if (i != 10 && !iswdigit(t[i])) { ok = 0; break; }
            if (ok) return 1;
        }
    }
    if (n >= 21 && _wcsicmp(p + n - 4, L".flp") == 0) {
        const wchar_t *t = p + n - 21;                 // "_flcoop_MMDD_hhmm.flp"
        if (_wcsnicmp(t, L"_flcoop_", 8) == 0 && t[12] == L'_') {
            int ok = 1;
            for (i = 8; i < 17; i++) if (i != 12 && !iswdigit(t[i])) { ok = 0; break; }
            if (ok) return 1;
        }
    }
    return 0;
}
// path with its extension replaced by "_flcoop_MMDD_hhmm.flp" (local time).
static void flim_name(const wchar_t *path, wchar_t *out, int cap) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    const wchar_t *sufFmt = L"_flcoop_%02d%02d_%02d%02d.flp";
    const int sufLen = 21;
    int maxStem = cap - sufLen - 1;
    if (maxStem < 1) { if (cap > 0) out[0] = 0; return; }
    wcsncpy_s(out, (size_t)cap, path, (size_t)maxStem);
    wchar_t *dot = wcsrchr(out, L'.'), *sl = wcsrchr(out, L'\\');
    if (dot && (!sl || dot > sl)) *dot = 0;
    size_t n = wcslen(out);
    if ((int)n > maxStem) { out[maxStem] = 0; n = (size_t)maxStem; }
    _snwprintf_s(out + n, (size_t)(cap - (int)n), _TRUNCATE, sufFmt, st.wMonth, st.wDay, st.wHour, st.wMinute);
}

// An existing file at p is kept as p.bak (replacing an older .bak) before p is rewritten.
static void backup_existing(const wchar_t *p) {
    wchar_t bak[MAX_PATH + 8];
    if (!file_exists_w(p)) return;
    swprintf_s(bak, MAX_PATH + 8, L"%s.bak", p);
    if (MoveFileExW(p, bak, MOVEFILE_REPLACE_EXISTING)) logmsg("PROJECT kept the previous copy as %S", bak);
}

// Make path FL's current project (title, Ctrl+S target, recent files). Main thread.
static void set_project_file(const wchar_t *path) {
    void *form = fl_form();
    wchar_t *w = dstr_keep(path);
    if (!form) return;
    __try { ((setproj_t)(g_flBase + (SETPROJ_VA - IMG_BASE)))(form, w, w, 1); }
    __except (EXCEPTION_EXECUTE_HANDLER) { logmsg("PROJECT set name faulted"); }
}

// Re-take every baseline after a project change (main thread). Nothing is sent.
static void proj_rebaseline(void) {
    void **items; int n = chan_list(&items), i, t, s, k;
    known_from_list();
    memset(g_chU, 0, sizeof(g_chU));
    memset(g_fxU, 0, sizeof(g_fxU));
    plug_agreed_reset(1, 1);
    memset(g_chanPlugN, 0, sizeof(g_chanPlugN));
    memset(g_fxN, 0, sizeof(g_fxN));
    for (i = 0; i < n; i++) g_chU[i].inst = plugin_inst(items[i]);
    for (t = 0; t < mix_count() && t < MAX_MIX; t++)
        for (s = 0; s < MAX_FX_SLOTS; s++) g_fxU[t][s].inst = plugin_inst(fx_obj(t, s));
    notes_rebaseline();
    rescan();
    for (k = 0; k < g_nslot; k++) {
        EnterCriticalSection(&g_slotLock);
        g_slots[k].last = read_value(g_slots[k].id);
        g_slots[k].lockedByMe = 0;
        InterlockedIncrement(&g_slots[k].gen);
        LeaveCriticalSection(&g_slotLock);
    }
    InterlockedIncrement(&g_structGen);
}

// {"t":"op","op":{"kind":"project.load","name":"<utf8>","data":"<b64>"}}
static void send_project(const unsigned char *d, size_t n, const wchar_t *name) {
    char nm[MAX_PATH * 3], esc[MAX_PATH * 6];
    int i, o = 0;
    nm[0] = 0;
    if (name && *name) WideCharToMultiByte(CP_UTF8, 0, name, -1, nm, sizeof(nm), NULL, NULL);
    for (i = 0; nm[i] && o < (int)sizeof(esc) - 7; i++) {
        unsigned char c = (unsigned char)nm[i];
        if (c == '"' || c == '\\') { esc[o++] = '\\'; esc[o++] = (char)c; }
        else if (c < 0x20) o += sprintf_s(esc + o, sizeof(esc) - o, "\\u%04x", c);
        else esc[o++] = (char)c;
    }
    esc[o] = 0;
    size_t cap = strlen(esc) + (n + 2) / 3 * 4 + 128;
    char *m = (char *)malloc(cap);
    if (!m) { logmsg("PROJECT send_project out of memory (%zu bytes)", cap); return; }
    int len = sprintf_s(m, cap, "{\"t\":\"op\",\"op\":{\"kind\":\"project.load\",\"name\":\"%s\",\"data\":\"", esc);
    b64enc(d, (int)n, m + len);
    strcat_s(m, cap, "\"}}");
    ws_send_samples(m, d, n);
    logmsg("PROJECT sent %S (%zu bytes)", (name && *name) ? name : L"(untitled)", n);
}

// Leader: snapshot of the current project (FL's own project writer; the current file
// name stays as it is). Returns malloc'd bytes or NULL. Main thread.
static unsigned char *project_snapshot(size_t *n) {
    wchar_t path[MAX_PATH];
    char r = 0;
    *n = 0;
    swprintf_s(path, MAX_PATH, L"%S\\snapshot_%ld.flp", g_tmpDir, InterlockedIncrement(&g_tmpSeq));
    __try { r = ((saveproj_t)(g_flBase + (SAVEPROJ_VA - IMG_BASE)))(dstr_keep(path), 0); }
    __except (EXCEPTION_EXECUTE_HANDLER) { logmsg("PROJECT snapshot faulted"); r = 0; }
    if (!r) { logmsg("PROJECT snapshot failed"); return NULL; }
    unsigned char *d = read_file_w(path, n);
    DeleteFileW(path);
    return d;
}

// Leader, after a local load: work on <name>_flim_MMDD_hhmm.flp (a copy next to the original) and
// send that file to the members. Untitled projects (new from template) go as a snapshot.
static void leader_project_loaded(void) {
    wchar_t cur[MAX_PATH], flim[MAX_PATH + 16];
    size_t n = 0;
    unsigned char *d = NULL;
    fl_ustr(PROJNAME_VA, cur, MAX_PATH);
    if (cur[0] && file_exists_w(cur)) {
        if (!is_flim_name(cur)) {
            flim_name(cur, flim, MAX_PATH + 16);
            backup_existing(flim);                       // only if reopened within the same minute
            if (CopyFileW(cur, flim, FALSE)) {
                set_project_file(flim);
                logmsg("PROJECT working copy %S (original %S is never saved by flim sessions)", flim, cur);
                wcscpy_s(cur, MAX_PATH, flim);
            } else logmsg("PROJECT could not create %S (error %lu); staying on the original", flim, GetLastError());
        }
        d = read_file_w(cur, &n);
        if (d) { send_project(d, n, base_name(cur)); free(d); return; }
    }
    d = project_snapshot(&n);
    if (d) { send_project(d, n, NULL); free(d); }
}

static void proj_end(void) {
    InterlockedExchange(&g_projDoneQueued, 0);
    InterlockedExchange(&g_projRemote, 0);
    InterlockedExchange(&g_projBusy, 0);
}

static void do_projdone(void) {
    int remote = g_projRemote, same = 0;
    {
        // a real load replaces every channel object; same objects = cancelled open (or a big
        // preset change that tripped the bulk guard): nothing to send. FL can reallocate the
        // new channels at the old addresses, so a changed project file also counts as a load.
        void **items; int n = chan_list(&items), i;
        wchar_t now[MAX_PATH];
        same = items && g_nChKnown > 0 && n == g_nChKnown;
        for (i = 0; same && i < n; i++) if (items[i] != g_chKnown[i]) same = 0;
        fl_ustr(PROJNAME_VA, now, MAX_PATH);
        if (_wcsicmp(now, g_projNameAtBegin) != 0) same = 0;
    }
    proj_rebaseline();
    if (same && !remote && !closing_now()) {
        logmsg("PROJECT unchanged after %lu ms (open cancelled?): nothing sent", GetTickCount() - g_projSince);
        proj_end();
        if (g_isLeader && InterlockedExchange(&g_pendingStateReq, 0)) enqueue_unit(T_PROJSNAP, 0, 0, 0, 0, NULL);
        return;
    }
    if (closing_now()) { logmsg("PROJECT settled while FL is closing: nothing sent"); proj_end(); return; }
    logmsg("PROJECT settled after %lu ms (%d channels, %ld params)", GetTickCount() - g_projSince, g_nChKnown, g_nslot);
    if (remote) { replay_held_and_end(); return; }
    proj_end();
    if (g_isLeader) {
        InterlockedExchange(&g_pendingStateReq, 0); // leader_project_loaded broadcasts project.load to everyone
        leader_project_loaded();
    } else {
        logmsg("PROJECT loaded locally on a member: re-syncing to the leader's project");
        ws_send("{\"t\":\"op\",\"op\":{\"kind\":\"state.req\"}}");
    }
}

// Member: open the leader's project. it->path = UTF-16 path of the received file.
static void do_projload(const QItem *it) {
    const wchar_t *path = (const wchar_t *)it->path;
    void *form = fl_form(), *proj = fl_project();
    char r = 0;
    int busyBegun = 0, faulted = 0;
    DWORD t0 = GetTickCount();
    if (!form || !proj) {
        logmsg("PROJECT load: FL objects not found");
        replay_held_and_end();
        fl_hint("FLCoop: falha ao carregar projeto (FL indisponivel)");
        return;
    }
    wchar_t *w = dstr_keep(path);
    __try {
        ((formfn_t)(g_flBase + (BUSYBEGIN_VA - IMG_BASE)))(form);
        busyBegun = 1;
        r = ((projload_t)(*(void ***)proj)[FLPROJ_LOAD_SLOT])(proj, w, 0);   // flags 0: no "save changes?" prompt
        ((formfn_t)(g_flBase + (BUSYEND_VA - IMG_BASE)))(form);
        busyBegun = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        faulted = 1;
        logmsg("PROJECT load faulted");
    }
    if (busyBegun) {
        __try { ((formfn_t)(g_flBase + (BUSYEND_VA - IMG_BASE)))(form); }
        __except (EXCEPTION_EXECUTE_HANDLER) { logmsg("PROJECT BUSYEND faulted"); }
    }
    if (faulted || !r) {
        logmsg("PROJECT load failed (fault=%d ret=%d) for %S: recovering sync state", faulted, r, path);
        replay_held_and_end();
        fl_hint("FLCoop: erro ao abrir projeto recebido do host");
        return;
    }
    if (it->mode) set_project_file(path);                     // named: Ctrl+S saves the member's own copy
    logmsg("PROJECT opened %S ret=%d in %lu ms", path, r, GetTickCount() - t0);
}

// Leader: a member asked for the project (join or re-sync).
static void do_projsnap(void) {
    wchar_t cur[MAX_PATH];
    size_t n = 0;
    unsigned char *d = project_snapshot(&n);
    if (!d) return;
    fl_ustr(PROJNAME_VA, cur, MAX_PATH);
    send_project(d, n, cur[0] ? base_name(cur) : NULL);
    free(d);
}

static void flcoop_docs_dir(wchar_t *out, int cap, const wchar_t *sub);

// Store received project bytes (from project.load or project_swap / checkpoint.restore) and queue load.
static void on_project_bytes(unsigned char *d, size_t n, const wchar_t *nameIn) {
    wchar_t dir[MAX_PATH], path[MAX_PATH * 2];
    int i;
    if (!d || n == 0) { free(d); return; }
    {
        char theirs[32], mine[32];
        if (flp_other_build(d, n, theirs, mine)) {
            logmsg("PROJECT made with FL %s, this is %s: not loaded, leaving the session", theirs, mine);
            free(d);
            net_disconnect();
            net_status(NET_ERR, "Host has another FL build (%s)", theirs);
            net_alert("Everyone in a session needs the same FL Studio build.\n\n"
                      "The host has %s, you have %s, so flcoop left the session. Use the same FL build, "
                      "or have someone with your build host.", theirs, mine);
            return;
        }
    }
    e6_check_flp_vsts(d, n);
    samples_rewrite(&d, &n);
    if (nameIn && nameIn[0]) {
        flcoop_docs_dir(dir, MAX_PATH, L"flcoop");
        SHCreateDirectoryExW(NULL, dir, NULL);
        swprintf_s(path, MAX_PATH * 2, L"%s\\%s", dir, nameIn);
        backup_existing(path);
    } else swprintf_s(path, MAX_PATH * 2, L"%S\\project_%ld.flp", g_tmpDir, InterlockedIncrement(&g_tmpSeq));
    if (!write_file_w(path, d, n)) { logmsg("PROJECT could not write %S", path); free(d); return; }
    free(d);
    // supersede anything queued or held from the previous project
    EnterCriticalSection(&g_heldLock);
    for (i = 0; i < g_nheld; i++) free(g_held[i]);
    g_nheld = 0;
    LeaveCriticalSection(&g_heldLock);
    InterlockedExchange(&g_projBusy, 1);
    InterlockedExchange(&g_projRemote, 1);
    InterlockedExchange(&g_projDoneQueued, 0);
    g_projSince = GetTickCount();
    logmsg("PROJECT received %S (%zu bytes): loading", path, n);
    QItem q; memset(&q, 0, sizeof(q));
    q.type = T_PROJLOAD;
    q.mode = (nameIn && nameIn[0]) ? 1 : 0;
    q.path = (char *)_wcsdup(path);
    enqueue(&q);
}

// Member (recv thread): store the leader's project and queue the load.
static void on_project_load(const char *m) {
    const char *nk = strstr(m, "\"name\":\""), *dk = strstr(m, "\"data\":\"");
    wchar_t name[MAX_PATH];
    char nm[MAX_PATH * 3];
    int o = 0, i;
    size_t n = 0;
    if (!dk) return;
    if (nk) {
        for (nk += 8; *nk && *nk != '"' && o < (int)sizeof(nm) - 1; nk++) {
            if (*nk == '\\' && nk[1]) nk++;
            nm[o++] = *nk;
        }
    }
    nm[o] = 0;
    name[0] = 0;
    if (o) MultiByteToWideChar(CP_UTF8, 0, nm, -1, name, MAX_PATH);
    for (i = 0; name[i]; i++) if (wcschr(L"\\/:*?\"<>|", name[i])) name[i] = L'_';
    if (name[0] && !is_flim_name(name)) {                      // members also work on a session copy
        wchar_t tmp[MAX_PATH];
        flim_name(name, tmp, MAX_PATH);
        wcscpy_s(name, MAX_PATH, tmp);
    }
    dk += 8;
    const char *e = strchr(dk, '"');
    if (!e) return;
    unsigned char *d = b64dec(dk, (size_t)(e - dk), &n);
    on_project_bytes(d, n, name);
}

// Handle server `project_swap` (used by checkpoint.restore for both host and members).
static void on_project_swap(const char *m) {
    uint32_t ep = 0;
    if (jget_u32(m, "epoch", &ep)) g_epoch = ep;
    const char *fk = strstr(m, "\"flp\":\"");
    if (!fk) {
        logmsg("PROJECT swap received without inline flp payload");
        fl_hint("Checkpoint sem arquivo .flp inline disponivel.");
        return;
    }
    fk += 7;
    const char *e = strchr(fk, '"');
    if (!e || e == fk) return;
    size_t n = 0;
    unsigned char *d = b64dec(fk, (size_t)(e - fk), &n);
    wchar_t name[MAX_PATH];
    flim_name(L"checkpoint_restore.flp", name, MAX_PATH);
    on_project_bytes(d, n, name);
}

// Member (recv thread): keep ops for after the load. Returns 1 if held.
static int hold_if_loading(const char *m) {
    if (g_isLeader || !strstr(m, "\"t\":\"op\"")) return 0;
    EnterCriticalSection(&g_heldLock);
    if (!g_projBusy) { LeaveCriticalSection(&g_heldLock); return 0; }
    if (g_nheld == g_capheld) {
        int newCap = g_capheld ? g_capheld * 2 : 64;
        char **nh = (char **)realloc(g_held, sizeof(char *) * (size_t)newCap);
        if (!nh) {
            logmsg("PROJECT hold_if_loading out of memory (%d ops)", newCap);
            LeaveCriticalSection(&g_heldLock);
            return 1;
        }
        g_held = nh;
        g_capheld = newCap;
    }
    char *dup = _strdup(m);
    if (dup) g_held[g_nheld++] = dup;
    else logmsg("PROJECT hold_if_loading _strdup failed");
    LeaveCriticalSection(&g_heldLock);
    return 1;
}

// Poll thread, project mode: absorb everything, wait for FL's load to end and go quiet.
static void proj_poll(DWORD now) {
    static uint64_t sig = 0;
    static DWORD sigSince = 0, lastRescan = 0;
    int k, n, t, s, p;
    if (fl_loading() || g_inHook) { sigSince = now; return; }          // don't touch FL mid-load
    if (now - lastRescan > 500) { rescan(); lastRescan = now; }
    for (k = 0; k < g_nslot; k++) g_slots[k].last = read_value(g_slots[k].id);
    {
        void **items; uint64_t h = 1469598103934665603ull;
        n = chan_list(&items);
        for (k = 0; k < n && items; k++) { h ^= (uint64_t)(uintptr_t)items[k]; h *= 1099511628211ull; }
        for (t = 0; t < mix_count() && t < MAX_MIX; t++)
            for (s = 0; s < MAX_FX_SLOTS; s++) { h ^= (uint64_t)(uintptr_t)fx_obj(t, s); h *= 1099511628211ull; }
        for (p = 1; p < MAX_PAT; p += 1) { h ^= notes_hash(p); h *= 1099511628211ull; }
        h ^= (uint64_t)g_nslot * 0x9E3779B97F4A7C15ull;
        if (h != sig) { sig = h; sigSince = now; }
    }
    if (g_projDoneQueued) return;
    if ((now - g_projSince >= 1000 && now - sigSince >= PROJ_SETTLE_MS) || now - g_projSince > PROJ_MAX_MS) {
        InterlockedExchange(&g_projDoneQueued, 1);
        enqueue_unit(T_PROJDONE, 0, 0, 0, 0, NULL);
    }
}

// ---------------- pattern structure (insert, clone, delete, split...) ----------------
// These renumber patterns, so they can't travel as per-pattern edits (every later pattern would
// look changed). FL runs them as TFLProject virtual methods; we hook those vmt slots, send the
// call itself once FL has done it here (nothing if it was cancelled), and the peers make the same
// call. Afterwards both sides re-take their baselines: the renumbered patterns aren't edits.
// Open-array arguments arrive as (pointer, high index).
#define PATOP_N       6
static const int PATOP_SLOT[PATOP_N] = {
    0xd8,       // Clone(pats[])
    0xe0,       // Delete(pats[]): asks for confirmation
    0xe8,       // (pats[], a, target): drag-rearrange
    0xf0,       // (pats[], a, b, c)
    0xf8,       // Insert(pattern): "Insert one"
    0x100,      // SplitByChannel(pats[])
};
#define PATOP_CLONE   0            // Clone(pats[])
#define PATOP_INSERT  4            // the one slot that takes a single pattern number
#define MSGBOX_VA     (g_fl.MSGBOX)        // FL's message box (text, flags, callback) -> button id (detoured)
#define MSGBOX_CORE_VA (g_fl.MSGBOX_CORE)  //   25.2: what it calls: (text, flags, 3, callback)
typedef uint64_t (*patop_t)(void *self, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e);
typedef int (*msgcore_t)(void *text, uint32_t flags, uint8_t kind, void *cb);
typedef int (*msgbox_t)(void *text, uint32_t flags, void *cb);
static msgbox_t g_mbOrig = NULL;          // 25.1: FL's message box, through a trampoline
static patop_t g_patOrig[PATOP_N];
static volatile LONG g_patRemote = 0;     // replaying a peer's op: don't send it back
static volatile LONG g_mbAuto = 0;        // main thread: FL message boxes are answered without showing

// Detour target for FL's message box. A peer's op must not wait for a dialog here: answer
// OK / Yes (what the peer already chose) while g_mbAuto is set; otherwise FL's own code.
static int msgbox_detour(void *text, uint32_t flags, void *cb) {
    if (g_mbAuto) {
        uint32_t t = flags & 0xf;
        logmsg("PATTERN op: answered FL's dialog (flags 0x%x)", flags);
        return (t == MB_YESNO || t == MB_YESNOCANCEL) ? IDYES : IDOK;
    }
    if (g_mbOrig) return g_mbOrig(text, flags, cb);
    return ((msgcore_t)(g_flBase + (MSGBOX_CORE_VA - IMG_BASE)))(text, flags, 3, cb);
}

// Everything a pattern op can renumber: notes, names, colors, lengths, markers.
static uint64_t pat_sig(void) {
    uint64_t h = 1469598103934665603ull, x;
    int p;
    for (p = 1; p < MAX_PAT; p++) {
        x = notes_hash(p); h = fnv_add(h, &x, 8);
        x = meta_hash(M_PAT, p); h = fnv_add(h, &x, 8);
        x = meta_hash(M_PMARK, p); h = fnv_add(h, &x, 8);
    }
    return h;
}

static uint64_t patop_common(int k, void *self, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e) {
    int send = !g_patRemote && !g_patDepth && g_ws && !g_projBusy && !closing_now();
    uint64_t sig = send ? pat_sig() : 0, r;
    InterlockedIncrement(&g_patDepth);
    r = g_patOrig[k](self, a, b, c, d, e);
    InterlockedDecrement(&g_patDepth);
    if (!send) return r;
    // Clone and Insert on an empty/unnamed pattern leave notes/name/color/length/markers
    // unchanged, so pat_sig() == sig must NOT suppress sending them.
    if (pat_sig() == sig && k != PATOP_INSERT && k != PATOP_CLONE) {
        logmsg("PATTERN op 0x%x: nothing changed (cancelled?), not sent", PATOP_SLOT[k]);
        return r;
    }
    {
        char m[8192];
        int o = sprintf_s(m, sizeof(m), "{\"t\":\"op\",\"op\":{\"kind\":\"pat.op\",\"s\":%d,\"p\":[", PATOP_SLOT[k]);
        if (k == PATOP_INSERT) o += sprintf_s(m + o, sizeof(m) - o, "%d", (int)a);
        else {
            int i, n = (int)b + 1;
            __try { for (i = 0; i < n && i < MAX_PAT; i++) o += sprintf_s(m + o, sizeof(m) - o, "%s%d", i ? "," : "", ((int *)a)[i]); }
            __except (EXCEPTION_EXECUTE_HANDLER) { logmsg("PATTERN op 0x%x: bad pattern list, not sent", PATOP_SLOT[k]); return r; }
        }
        sprintf_s(m + o, sizeof(m) - o, "],\"a\":%d,\"b\":%d,\"c\":%u}}", (int)c, (int)d, (unsigned)(uint16_t)e);
        struct_lock_pulse("struct:pats", 1);
        ws_send(m);
        struct_lock_pulse("struct:pats", 0);
        logmsg("PATTERN op sent: %.200s", m);
    }
    notes_rebaseline();
    return r;
}
#define PATOP_HOOK(k) static uint64_t patop_hook##k(void *s, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e) \
    { return patop_common(k, s, a, b, c, d, e); }
PATOP_HOOK(0) PATOP_HOOK(1) PATOP_HOOK(2) PATOP_HOOK(3) PATOP_HOOK(4) PATOP_HOOK(5)
static const patop_t PATOP_HOOKS[PATOP_N] = { patop_hook0, patop_hook1, patop_hook2, patop_hook3, patop_hook4, patop_hook5 };

// Once, when FL's project object exists: hook the vmt slots and detour the message box.
static void patops_install(void) {
    void **vmt;
    unsigned char *mb = (unsigned char *)(g_flBase + (MSGBOX_VA - IMG_BASE));
    unsigned char jmp[12] = { 0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0 };   // mov rax, imm64; jmp rax
    void *target = (void *)msgbox_detour;
    DWORD old;
    int k;
    char *proj = (char *)fl_project();
    if (!proj) { logmsg("PATTERN ops: no project object, not hooked"); return; }
    vmt = *(void ***)proj;
    // 25.2: the detour replaces the whole 12-byte wrapper. 25.1 has no wrapper: the detour goes over
    // the core's first 12 bytes (push r13 / rdi / rsi / rbx; sub rsp, 0x38; mov rbx, rcx - nothing
    // position-dependent), which run from a trampoline that jumps back behind them.
    // Either way: only over the exact bytes we know.
    if (memcmp(mb, g_fl.msgbox == 2 ? "\x41\x55\x57\x56\x53\x48\x83\xec\x38\x48\x89\xcb"
                                    : "\x48\x83\xec\x28\xb0\x03\x4d\x89\xc1\x41\x89\xc0", 12) != 0) {
        logmsg("PATTERN ops: FL's message box looks different, not hooked");
        return;
    }
    if (g_fl.msgbox == 2 && !g_mbOrig) {
        unsigned char *t = (unsigned char *)VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        void *back = mb + 12;
        if (!t) { logmsg("PATTERN ops: no trampoline memory, not hooked"); return; }
        memcpy(t, mb, 12);
        memcpy(t + 12, "\xFF\x25\x00\x00\x00\x00", 6);      // jmp [rip+0]
        memcpy(t + 18, &back, 8);
        FlushInstructionCache(GetCurrentProcess(), t, 26);
        g_mbOrig = (msgbox_t)t;
    }
    if (!VirtualProtect(vmt + 0xd8 / 8, 8 * PATOP_N, PAGE_EXECUTE_READWRITE, &old)) { logmsg("PATTERN ops: vmt not writable"); return; }
    for (k = 0; k < PATOP_N; k++) {
        g_patOrig[k] = (patop_t)vmt[PATOP_SLOT[k] / 8];
        vmt[PATOP_SLOT[k] / 8] = (void *)PATOP_HOOKS[k];
    }
    VirtualProtect(vmt + 0xd8 / 8, 8 * PATOP_N, old, &old);
    memcpy(jmp + 2, &target, 8);
    if (VirtualProtect(mb, sizeof(jmp), PAGE_EXECUTE_READWRITE, &old)) {
        memcpy(mb, jmp, sizeof(jmp));
        VirtualProtect(mb, sizeof(jmp), old, &old);
        FlushInstructionCache(GetCurrentProcess(), mb, sizeof(jmp));
    }
    logmsg("PATTERN ops hooked (vmt %p)", (void *)vmt);
}

// Main thread, from the message hook (also inside modal loops): while a peer's op is replayed,
// FL's follow-up dialogs (Insert opens a rename box) are closed as if cancelled. The peer's
// own choice (e.g. the name) arrives as its own edit.
static BOOL CALLBACK close_name_dlg(HWND h, LPARAM lp) {
    DWORD pid = 0;
    (void)lp;
    GetWindowThreadProcessId(h, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(h) && wnd_class_is(h, "TNameEditForm")) {
        PostMessageW(h, WM_CLOSE, 0, 0);
        logmsg("PATTERN op: closed FL's rename box");
    }
    return TRUE;
}
static void patop_dialogs(void) {
    static DWORD last = 0;
    DWORD now = GetTickCount();
    if (!g_mbAuto || now - last < 50) return;
    last = now;
    EnumWindows(close_name_dlg, 0);
}

static void on_pat_op(const char *m) {
    QItem q; memset(&q, 0, sizeof(q));
    q.type = T_PATOP; q.path = _strdup(m);
    enqueue(&q);
}

// A peer's pattern op (main thread): the same call here, dialogs answered as the peer did.
static void do_patop(const QItem *it) {
    const char *m = it->path, *q = strstr(m, "\"p\":[");
    int slot = 0, k, n = 0, a = 0, b = 0, c = 0;
    static int pats[MAX_PAT];
    void *proj = fl_project();
    if (!q || !proj || !int_after(m, NULL, "\"s\":", &slot)) return;
    for (k = 0; k < PATOP_N && PATOP_SLOT[k] != slot; k++) {}
    if (k == PATOP_N || !g_patOrig[k]) { logmsg("PATTERN op 0x%x: not supported here", slot); return; }
    for (q += 5; *q && *q != ']' && n < MAX_PAT; ) {
        char *e;
        pats[n++] = (int)strtol(q, &e, 10);
        if (e == q) break;
        q = e;
        if (*q == ',') q++;
    }
    if (!n) return;
    int_after(m, NULL, "\"a\":", &a);
    int_after(m, NULL, "\"b\":", &b);
    int_after(m, NULL, "\"c\":", &c);
    InterlockedExchange(&g_patRemote, 1);
    InterlockedExchange(&g_mbAuto, 1);
    InterlockedIncrement(&g_patDepth);
    __try {
        if (k == PATOP_INSERT) g_patOrig[k](proj, (uint64_t)(int64_t)pats[0], 0, 0, 0, 0);
        else g_patOrig[k](proj, (uint64_t)pats, (uint64_t)(int64_t)(n - 1), (uint64_t)(int64_t)a, (uint64_t)(int64_t)b, (uint64_t)(uint16_t)c);
    } __except (EXCEPTION_EXECUTE_HANDLER) { logmsg("PATTERN op 0x%x faulted", slot); }
    InterlockedDecrement(&g_patDepth);
    InterlockedExchange(&g_mbAuto, 0);
    InterlockedExchange(&g_patRemote, 0);
    notes_rebaseline();
    logmsg("PATTERN op applied: slot 0x%x, %d patterns (first %d)", slot, n, pats[0]);
}

// ---------------- unit locks (mutexing) ----------------
// Notes of a pattern ("pat:<n>") and the clips of an arrangement ("clips:<a>") sync as whole
// units, so two people editing the same unit at once would overwrite each other. Whoever
// changes a unit first takes its lock (server-arbitrated; ops carry the key and the server
// drops ops on keys someone else holds). While someone else holds it, a local change is
// reverted to the last agreed state and FL's hint bar says who is editing. A lock is released
// ULOCK_IDLE_MS after its owner's last change. Params keep their own per-param locks.
#define ULOCK_MAX      2048
#define ULOCK_IDLE_MS  500
#define HINT_EVERY_MS  1500
typedef struct {
    char  key[32];
    int   mine;              // we hold it (granted or optimistically requested)
    int   granted;           // the server confirmed it
    int   peer;              // someone else holds it
    DWORD lastLocal;         // our last change under it
    DWORD lastHint;
    int   stateSent;         // plugin key: a plug.state went out under it before the grant
    char  owner[64];
} ULock;
static ULock g_ulocks[ULOCK_MAX];
static int   g_nulocks = 0;
static CRITICAL_SECTION g_ulockLock;   // also guards the last/pending state buffers below
static char  g_peersJson[4096];        // last welcome/presence message (id -> name for hints)

// Last agreed state per unit (what a revert restores) and our sent-but-unconfirmed state.
typedef struct { unsigned char *d; unsigned n; int known; } UState;
static UState g_patLast[MAX_PAT], g_patPend[MAX_PAT];
static UState g_clipLast[META_ARR_MAX], g_clipPend[META_ARR_MAX];

static void ustate_set(UState *s, const unsigned char *d, unsigned n, size_t rec) {
    free(s->d);
    s->d = n ? (unsigned char *)malloc((size_t)n * rec) : NULL;
    if (n && !s->d) {
        logmsg("ustate_set out of memory (%u * %zu)", n, rec);
        s->n = 0; s->known = 0;
        return;
    }
    if (n) memcpy(s->d, d, (size_t)n * rec);
    s->n = n; s->known = 1;
}
static void ustate_move(UState *dst, UState *src) { free(dst->d); *dst = *src; memset(src, 0, sizeof(*src)); }

static ULock *ulock_get(const char *key, int create) {
    int i;
    for (i = 0; i < g_nulocks; i++) if (strcmp(g_ulocks[i].key, key) == 0) return &g_ulocks[i];
    if (!create || g_nulocks >= ULOCK_MAX) return NULL;
    memset(&g_ulocks[g_nulocks], 0, sizeof(ULock));
    strcpy_s(g_ulocks[g_nulocks].key, sizeof(g_ulocks[0].key), key);
    return &g_ulocks[g_nulocks++];
}

static void peer_name(const char *id, char *out, int cap) {
    char pat[96];
    const char *p, *q;
    sprintf_s(pat, sizeof(pat), "\"id\":\"%s\",\"name\":\"", id);
    EnterCriticalSection(&g_netTextLock);
    p = strstr(g_peersJson, pat);
    if (p && (p += strlen(pat), q = strchr(p, '"')) && q - p < cap) { memcpy(out, p, q - p); out[q - p] = 0; }
    else strcpy_s(out, cap, "another user");
    LeaveCriticalSection(&g_netTextLock);
}

// FL's hint bar (top left). Safe from any thread: marshals off-thread callers to FL's main thread.
static void fl_hint(const char *msg) {
    wchar_t w[256];
    if (!msg) return;
    if (g_bridgeOnlyMode) {
        flim_midi_bridge_hint(msg);
        return;
    }
    if (g_mainWnd && GetWindowThreadProcessId(g_mainWnd, NULL) != GetCurrentThreadId()) {
        QItem q; memset(&q, 0, sizeof(q));
        q.type = T_HINT; q.mode = 1; q.path = _strdup(msg);
        if (q.path) enqueue(&q);
        return;
    }
    void *form = fl_form();
    if (!form) {
        flim_midi_bridge_hint(msg);
        return;
    }
    MultiByteToWideChar(CP_UTF8, 0, msg, -1, w, 256);
    __try { ((hint_t)(g_flBase + (HINT_VA - IMG_BASE)))(form, dstr_keep(w), 0); }
    __except (EXCEPTION_EXECUTE_HANDLER) { logmsg("hint faulted"); }
}

// "plug:ch:<i>" / "plug:fx:<track>:<slot>" -> unit. Returns 0 if key is no plugin key.
static int plug_parse(const char *key, int *unit, int *a, int *b) {
    *b = 0;
    if (sscanf_s(key, "plug:ch:%d", a) == 1) { *unit = U_CH; return *a >= 0 && *a < MAX_CH; }
    if (sscanf_s(key, "plug:fx:%d:%d", a, b) == 2) { *unit = U_FX; return *a >= 0 && *a < MAX_MIX && *b >= 0 && *b < MAX_FX_SLOTS; }
    return 0;
}

static void unit_label(const char *key, char *out, int cap) {
    int unit, a, b, g;
    if (sscanf_s(key, "pat:%d:%d", &a, &g) == 2) sprintf_s(out, cap, "Channel %d in pattern %d", g + 1, a);
    else if (sscanf_s(key, "clips:%d:%d", &a, &g) == 2) sprintf_s(out, cap, "Playlist track %d", 500 - g);
    else if (strncmp(key, "pat:", 4) == 0) sprintf_s(out, cap, "Pattern %d", atoi(key + 4));
    else if (strncmp(key, "clips:", 6) == 0) strcpy_s(out, cap, "The playlist");
    else if (plug_parse(key, &unit, &a, &b)) {
        if (unit == U_FX) _snprintf_s(out, cap, _TRUNCATE, "Mixer insert %d slot %d", a, b + 1);
        else {
            char name[48] = "";
            __try {
                const wchar_t *w = *(const wchar_t **)((char *)chan_obj(a) + 0x50);   // CH_NAME
                if (w && !WideCharToMultiByte(CP_UTF8, 0, w, -1, name, sizeof(name), NULL, NULL)) name[0] = 0;
            } __except (EXCEPTION_EXECUTE_HANDLER) { name[0] = 0; }
            if (name[0]) _snprintf_s(out, cap, _TRUNCATE, "Channel '%s'", name);
            else _snprintf_s(out, cap, _TRUNCATE, "Channel %d", a + 1);
        }
    }
    else strcpy_s(out, cap, key);
}

static void hint_locked(ULock *l) {
    char who[64], what[96], msg[200];
    DWORD now = GetTickCount();
    if (now - l->lastHint < HINT_EVERY_MS) return;
    l->lastHint = now;
    peer_name(l->owner, who, sizeof(who));
    unit_label(l->key, what, sizeof(what));
    _snprintf_s(msg, sizeof(msg), _TRUNCATE, "%s is being edited by %s", what, who);
    fl_hint(msg);
}

// Before sending a local change of unit `key` (main thread). Returns 1 = go ahead (lock
// requested/held, op must carry the key), 0 = someone else holds it: caller reverts.
static int ulock_local(const char *key, int *already) {
    int r = 1;
    char m[96];
    EnterCriticalSection(&g_ulockLock);
    ULock *l = ulock_get(key, 1);
    *already = 0;
    if (!l) { LeaveCriticalSection(&g_ulockLock); return 1; }
    if (l->peer) { hint_locked(l); r = 0; }
    else {
        *already = l->granted;
        if (!l->mine) {
            l->mine = 1;
            sprintf_s(m, sizeof(m), "{\"t\":\"lock_acquire\",\"key\":\"%s\"}", key);
            ws_send(m);
        }
        l->lastLocal = GetTickCount();
    }
    LeaveCriticalSection(&g_ulockLock);
    return r;
}

// Poll thread: give back locks we stopped using.
static void ulock_release_idle(DWORD now) {
    int i;
    char m[96];
    EnterCriticalSection(&g_ulockLock);
    for (i = 0; i < g_nulocks; i++) {
        ULock *l = &g_ulocks[i];
        if (l->mine && now - l->lastLocal > ULOCK_IDLE_MS) {
            sprintf_s(m, sizeof(m), "{\"t\":\"lock_release\",\"key\":\"%s\"}", l->key);
            ws_send(m);
            l->mine = 0; l->granted = 0;
        }
    }
    LeaveCriticalSection(&g_ulockLock);
}

// State bookkeeping for a unit key. commit: our pending state becomes the agreed one.
static void unit_commit(const char *key) {
    if (strncmp(key, "pat:", 4) == 0) {
        int p = atoi(key + 4);
        if (p >= 1 && p < MAX_PAT && g_patPend[p].known) ustate_move(&g_patLast[p], &g_patPend[p]);
    } else if (strncmp(key, "clips:", 6) == 0) {
        int a = atoi(key + 6);
        if (a >= 0 && a < META_ARR_MAX && g_clipPend[a].known) ustate_move(&g_clipLast[a], &g_clipPend[a]);
    }
}

// Main thread: restore the last agreed state of a unit (our change lost the lock race or
// was made while someone else held the lock).
static void unit_revert(const char *key) {
    unsigned char *d = NULL;
    unsigned n = 0;
    int known = 0, idx = -1, isPat = strncmp(key, "pat:", 4) == 0;
    int unit, a, b, g;
    if (sscanf_s(key, "pat:%d:%d", &a, &g) == 2 || sscanf_s(key, "clips:%d:%d", &a, &g) == 2) {
        // one channel's notes / one track's clips: the holder's op for that group replaces ours here
        logmsg("LOCK %s: our change lost the race; the holder's version replaces it", key);
        return;
    }
    if (plug_parse(key, &unit, &a, &b)) {
        // params were snapped back already (plug_undo); a state we sent was dropped by the server
        int sent = 0;
        EnterCriticalSection(&g_ulockLock);
        ULock *l = ulock_get(key, 0);
        if (l) { sent = l->stateSent; l->stateSent = 0; }
        LeaveCriticalSection(&g_ulockLock);
        if (sent) plug_revert_state(unit, a, b);
        logmsg("LOCK %s held by another user: local change reverted%s", key, sent ? " (state)" : "");
        return;
    }
    EnterCriticalSection(&g_ulockLock);
    if (isPat) {
        idx = atoi(key + 4);
        if (idx >= 1 && idx < MAX_PAT && g_patLast[idx].known) {
            known = 1; n = g_patLast[idx].n;
            if (n) { d = (unsigned char *)malloc((size_t)n * NOTE_SIZE); memcpy(d, g_patLast[idx].d, (size_t)n * NOTE_SIZE); }
            free(g_patPend[idx].d); memset(&g_patPend[idx], 0, sizeof(UState));
        }
    } else if (strncmp(key, "clips:", 6) == 0) {
        idx = atoi(key + 6);
        if (idx >= 0 && idx < META_ARR_MAX && g_clipLast[idx].known) {
            known = 1; n = g_clipLast[idx].n;
            if (n) { d = (unsigned char *)malloc((size_t)n * CLIP_SIZE); memcpy(d, g_clipLast[idx].d, (size_t)n * CLIP_SIZE); }
            free(g_clipPend[idx].d); memset(&g_clipPend[idx], 0, sizeof(UState));
        }
    }
    LeaveCriticalSection(&g_ulockLock);
    if (!known) { logmsg("LOCK %s: no agreed state to revert to", key); return; }
    if (isPat) notes_apply(idx, d, n); else clips_apply(idx, d, n);
    free(d);
    logmsg("LOCK %s held by another user: local change reverted", key);
}

static void do_unitrevert(const QItem *it) {
    unit_revert(it->path);
    EnterCriticalSection(&g_ulockLock);
    ULock *l = ulock_get(it->path, 0);
    if (l) hint_locked(l);
    LeaveCriticalSection(&g_ulockLock);
}

// Inbound lock messages for unit keys (recv thread). Returns 1 if handled.
static int on_unit_lock(const char *m) {
    const char *k = strstr(m, "\"key\":\"");
    char key[32], owner[64] = "";
    int i = 0, granted, released = strstr(m, "\"t\":\"lock_released\"") != NULL;
    if (!k) return 0;
    k += 7;
    if (strncmp(k, "pat:", 4) != 0 && strncmp(k, "clips:", 6) != 0 && strncmp(k, "plug:", 5) != 0) return 0;
    while (k[i] && k[i] != '"' && i < (int)sizeof(key) - 1) { key[i] = k[i]; i++; }
    key[i] = 0;
    granted = strstr(m, "\"granted\":true") != NULL;
    {
        const char *o = strstr(m, "\"owner\":\"");
        if (o) { o += 9; for (i = 0; o[i] && o[i] != '"' && i < (int)sizeof(owner) - 1; i++) owner[i] = o[i]; owner[i] = 0; }
    }
    EnterCriticalSection(&g_ulockLock);
    ULock *l = ulock_get(key, 1);
    if (l) {
        if (released) l->peer = 0;
        else if (strcmp(owner, g_myId) == 0) {
            if (granted) { l->mine = 1; l->granted = 1; l->peer = 0; l->stateSent = 0; unit_commit(key); plug_undo(key, 0); }
        } else {
            int lost = !granted;                     // denials go only to the side that asked: our change lost
            l->peer = 1; l->mine = 0; l->granted = 0;
            strcpy_s(l->owner, sizeof(l->owner), owner);
            if (lost) plug_undo(key, 1);             // plugin params we changed meanwhile: snap back
            if (lost) {
                QItem q; memset(&q, 0, sizeof(q));
                q.type = T_UNITREVERT; q.path = _strdup(key);
                enqueue(&q);
                logmsg("LOCK %s denied (held by %s): reverting our change", key, owner);
            }
        }
    }
    LeaveCriticalSection(&g_ulockLock);
    return 1;
}

// A remote change replaced a unit we had an unsent edit in: say who is editing it.
static void hint_if_held(const char *key) {
    EnterCriticalSection(&g_ulockLock);
    ULock *l = ulock_get(key, 0);
    if (l && l->peer) { hint_locked(l); logmsg("LOCK %s: our unsent edit was replaced by the lock holder's", key); }
    LeaveCriticalSection(&g_ulockLock);
}

// ---- plugin lock ----
// One lock per plugin (channel generator or mixer effect slot): "plug:ch:<i>" / "plug:fx:<t>:<s>".
// Any local change of the plugin takes it (a param tweak or a state change); param.set and
// plug.state ops carry it, so the server drops them while a peer holds it. While a peer holds
// it, local param tweaks snap back and a local state change is undone by reloading the last
// agreed state. A denied request (race) snaps back the params changed while it was pending.
static UState g_plugLastCh[MAX_CH];
static UState g_plugLastFx[MAX_MIX][MAX_FX_SLOTS];
static volatile DWORD g_hintQueuedAt = 0;

static void plug_key(int unit, int a, int b, char *key, int cap) {
    if (unit == U_CH) sprintf_s(key, cap, "plug:ch:%d", a);
    else sprintf_s(key, cap, "plug:fx:%d:%d", a, b);
}
static UState *plug_last(int unit, int a, int b) {
    if (unit == U_CH) return (a >= 0 && a < MAX_CH) ? &g_plugLastCh[a] : NULL;
    return (a >= 0 && a < MAX_MIX && b >= 0 && b < MAX_FX_SLOTS) ? &g_plugLastFx[a][b] : NULL;
}
// Diagnostics: log how a unit's new state differs from its last agreed one. Main thread.
static void plug_diff_log(int unit, int a, int b, const unsigned char *d, size_t n) {
    char what[48];
    unsigned char *old = NULL;
    size_t on = 0;
    EnterCriticalSection(&g_ulockLock);
    UState *ls = plug_last(unit, a, b);
    if (ls && ls->known && ls->n) { old = (unsigned char *)malloc(ls->n); memcpy(old, ls->d, ls->n); on = ls->n; }
    LeaveCriticalSection(&g_ulockLock);
    sprintf_s(what, sizeof(what), "%s %d/%d", unit == U_CH ? "ch" : "fx", a, b);
    if (old) state_diff_log(what, old, on, d, n);
    else logmsg("DIFF %s: no agreed state to compare", what);
    free(old);
}
// Plugin param id -> its unit. 0 for channel/mixer basics (vol, pan, route...).
static int plug_param_unit(uint32_t id, int *unit, int *a, int *b) {
    return !IS_MUTE_ID(id) && (id & 0xFFFF) >= REC_PLUG_FIRST && unit_of_id(id, unit, a, b);
}
// Someone else holds the plugin's lock (they are loading a preset / sending its state). key = its key.
static int plug_held_by_peer(int unit, int a, int b, char *key, int cap) {
    int r;
    plug_key(unit, a, b, key, cap);
    EnterCriticalSection(&g_ulockLock);
    ULock *l = ulock_get(key, 0);
    r = l && l->peer;
    LeaveCriticalSection(&g_ulockLock);
    return r;
}

// Last agreed state of a plugin (.fst bytes): set on baseline, send and remote apply. NULL clears.
static void plug_agreed_set(int unit, int a, int b, const unsigned char *d, size_t n) {
    EnterCriticalSection(&g_ulockLock);
    UState *s = plug_last(unit, a, b);
    if (s) {
        if (d && n) ustate_set(s, d, (unsigned)n, 1);
        else { free(s->d); memset(s, 0, sizeof(*s)); }
    }
    LeaveCriticalSection(&g_ulockLock);
}
static int plug_agreed_copy(int unit, int a, int b, unsigned char **out, size_t *outLen) {
    int ok = 0;
    *out = NULL; *outLen = 0;
    EnterCriticalSection(&g_ulockLock);
    UState *s = plug_last(unit, a, b);
    if (s && s->known && s->d && s->n) {
        unsigned char *cp = (unsigned char *)malloc(s->n);
        if (cp) { memcpy(cp, s->d, s->n); *out = cp; *outLen = s->n; ok = 1; }
    }
    LeaveCriticalSection(&g_ulockLock);
    return ok;
}
// Channel indices moved / project replaced: stored states no longer belong to their index.
static void plug_agreed_reset(int channels, int fx) {
    int i, j;
    EnterCriticalSection(&g_ulockLock);
    if (channels) for (i = 0; i < MAX_CH; i++) { free(g_plugLastCh[i].d); memset(&g_plugLastCh[i], 0, sizeof(UState)); }
    if (fx)
        for (i = 0; i < MAX_MIX; i++)
            for (j = 0; j < MAX_FX_SLOTS; j++) { free(g_plugLastFx[i][j].d); memset(&g_plugLastFx[i][j], 0, sizeof(UState)); }
    LeaveCriticalSection(&g_ulockLock);
}

static int load_queued(int unit, int a, int b) {
    int i, r = 0;
    EnterCriticalSection(&g_qLock);
    for (i = g_qh; i != g_qt && !r; i = (i + 1) % QCAP)
        r = g_q[i].type == T_LOAD && g_q[i].unit == unit && g_q[i].a == a && g_q[i].b == b;
    LeaveCriticalSection(&g_qLock);
    return r;
}

// Main thread: reload the plugin's last agreed state (our state change lost to the lock holder).
static void plug_revert_state(int unit, int a, int b) {
    unsigned char *d = NULL;
    unsigned n = 0;
    if (load_queued(unit, a, b)) return;         // the holder's newer state is about to replace ours anyway
    EnterCriticalSection(&g_ulockLock);
    UState *s = plug_last(unit, a, b);
    if (s && s->known && s->n) { d = (unsigned char *)malloc(s->n); memcpy(d, s->d, s->n); n = s->n; }
    LeaveCriticalSection(&g_ulockLock);
    if (!d) { logmsg("PLUG %s %d/%d: no agreed state to revert to", unit == U_CH ? "ch" : "fx", a, b); return; }
    char *path = tmp_path("rv");
    FILE *f = NULL;
    if (fopen_s(&f, path, "wb") == 0 && f) {
        Unit *u = unit_ptr(unit, a, b);
        if (u) u->plugStateHash = 0; // force do_load fast-path to actually apply the revert
        fwrite(d, 1, n, f); fclose(f);
        enqueue_unit(T_LOAD, unit, a, b, 0, path);
        logmsg("PLUG %s %d/%d: reverting to the agreed state (%u bytes)", unit == U_CH ? "ch" : "fx", a, b, n);
    } else free(path);
    free(d);
}

// Main thread, before sending a plug.state: 1 = go ahead under *key, 0 = a peer holds the plugin.
static int plug_lock_send(int unit, int a, int b, char *key, int cap) {
    int already;
    plug_key(unit, a, b, key, cap);
    if (!ulock_local(key, &already)) return 0;
    if (!already) {
        EnterCriticalSection(&g_ulockLock);
        ULock *l = ulock_get(key, 0);
        if (l) l->stateSent = 1;
        LeaveCriticalSection(&g_ulockLock);
    }
    return 1;
}

// Poll thread, a local plugin param change: 1 = send it under *key, 0 = a peer holds the
// plugin (the caller snaps the param back). Changes made before the grant remember their
// previous value in case the request is denied.
static int plug_lock_param(int unit, int a, int b, Slot *s, uint32_t prev, char *key, int cap) {
    int r = 1;
    char m[96];
    plug_key(unit, a, b, key, cap);
    EnterCriticalSection(&g_ulockLock);
    ULock *l = ulock_get(key, 1);
    if (l && l->peer) r = 0;
    else if (l) {
        if (!l->mine) {
            l->mine = 1;
            sprintf_s(m, sizeof(m), "{\"t\":\"lock_acquire\",\"key\":\"%s\"}", key);
            ws_send(m);
        }
        if (!l->granted && !s->hasUndo) { s->undo = prev; s->hasUndo = 1; }
        l->lastLocal = GetTickCount();
    }
    LeaveCriticalSection(&g_ulockLock);
    return r;
}

// Lock answer for a plugin key: granted -> forget the undo values; denied -> apply them.
static void plug_undo(const char *key, int apply) {
    int unit, a, b, k, n = 0;
    if (!plug_parse(key, &unit, &a, &b)) return;
    for (k = 0; k < g_nslot; k++) {
        Slot *s = &g_slots[k];
        int u2, a2, b2;
        if (!s->hasUndo || !plug_param_unit(s->id, &u2, &a2, &b2) || u2 != unit || a2 != a || b2 != b) continue;
        if (apply) { enqueue_apply(s->id, s->undo); n++; }
        s->hasUndo = 0;
    }
    if (n) logmsg("LOCK %s denied: %d params snapped back", key, n);
}

// Poll thread: show the hint for a held plugin (throttled; FL calls happen on the main thread).
static void enqueue_hint(const char *key) {
    DWORD now = GetTickCount();
    if (now - g_hintQueuedAt < HINT_EVERY_MS) return;
    g_hintQueuedAt = now;
    QItem q; memset(&q, 0, sizeof(q));
    q.type = T_HINT; q.path = _strdup(key);
    enqueue(&q);
}

static void do_hint(const QItem *it) {
    if (it->mode == 1) {
        if (it->path) fl_hint(it->path);
        return;
    }
    EnterCriticalSection(&g_ulockLock);
    ULock *l = ulock_get(it->path, 0);
    if (l && l->peer) hint_locked(l);
    LeaveCriticalSection(&g_ulockLock);
}

// ---- where everyone is working ----
// Each client tells the others which FL window it last clicked or typed in (its caption, e.g.
// "Piano roll - Kick · Pattern 3", "Mixer - Insert 2", a plugin's name). Shown after the status
// text, and in full in FL's hint bar when the mouse is over the flim status.
#define FOCUS_MAX     32
#define FOCUS_POLL_MS 300
typedef struct { char id[64]; char where[200]; } PeerFocus;
static PeerFocus g_focus[FOCUS_MAX];
static int g_nfocus = 0;                   // guarded by g_netTextLock
static volatile HWND g_focusHwnd = NULL;   // last window that got a click / key (main thread sets it)
static volatile LONG g_focusResend = 0;    // someone joined: tell them where we are

// Caption of the FL form h is in, without FL's icon glyphs (private-use characters).
static int focus_label(char *out, int cap) {
    HWND h = g_focusHwnd;
    wchar_t t[200], c[200];
    int i, o = 0;
    while (h && h != g_mainForm && !is_fl_form(h)) h = GetParent(h);
    if (!h || h == g_mainForm) return 0;                // toolbar, menus...: keep the last place
    InternalGetWindowText(h, t, 200);
    for (i = 0; t[i] && o < 190; i++) if (t[i] < 0xE000 || t[i] > 0xF8FF) c[o++] = t[i];
    while (o && (c[o - 1] == L' ' || c[o - 1] == L'-')) o--;
    c[o] = 0;
    if (!o) return 0;
    if (wnd_class_is(h, "TEventEditForm") && wcsncmp(c, L"Piano roll", 10) == 0 && !g_bridgeOnlyMode) {
        int pat = 0;
        wchar_t nm[64] = L"";
        __try {
            pat = **(int **)(g_flBase + (g_fl.CURPAT - IMG_BASE));        // current pattern (what the piano roll edits)
            if (pat >= 1 && pat < MAX_PAT) {
                const wchar_t *n = *(const wchar_t **)(pat_rec(pat) + PAT_NAME);
                int k = ustr_len(n);
                if (k > 60) k = 60;
                if (k) { memcpy(nm, n, (size_t)k * 2); nm[k] = 0; }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) { pat = 0; }
        if (pat >= 1 && pat < MAX_PAT) {
            if (nm[0]) swprintf_s(c + o, 200 - o, L" \x00B7 %s", nm);
            else swprintf_s(c + o, 200 - o, L" \x00B7 Pattern %d", pat);
        }
    } else if (wnd_class_is(h, "TFXForm")) {
        int tr = flim_midi_bridge_selected_mixer_track();
        if (tr >= 0) {
            char mname[64] = "";
            wchar_t wm[64] = L"";
            flim_midi_bridge_selected_mixer_name(mname, sizeof(mname));
            if (mname[0]) MultiByteToWideChar(CP_UTF8, 0, mname, -1, wm, 64);
            if (tr == 0) swprintf_s(c + o, 200 - o, L" \x00B7 %s", wm[0] ? wm : L"Master");
            else if (wm[0]) swprintf_s(c + o, 200 - o, L" \x00B7 Ins %d (%s)", tr, wm);
            else swprintf_s(c + o, 200 - o, L" \x00B7 Ins %d", tr);
        }
    } else if (wnd_class_is(h, "TStepSeqForm")) {
        int ch = flim_midi_bridge_selected_channel();
        if (ch >= 0) {
            char cname[64] = "";
            wchar_t wc[64] = L"";
            flim_midi_bridge_selected_channel_name(cname, sizeof(cname));
            if (cname[0]) MultiByteToWideChar(CP_UTF8, 0, cname, -1, wc, 64);
            if (wc[0]) swprintf_s(c + o, 200 - o, L" \x00B7 %s", wc);
            else swprintf_s(c + o, 200 - o, L" \x00B7 Ch %d", ch + 1);
        }
    }
    return WideCharToMultiByte(CP_UTF8, 0, c, -1, out, cap, NULL, NULL) > 1;
}

// Poll thread: send our place when it changed (or someone new is here).
static void focus_poll(DWORD now) {
    static DWORD last = 0;
    static char sent[200] = "";
    char cur[200], esc[420], m[512];
    if (now - last < FOCUS_POLL_MS || !g_ws) return;
    last = now;
    if (!focus_label(cur, sizeof(cur))) {
        if (!g_focusResend || !sent[0]) return;
        strcpy_s(cur, sizeof(cur), sent);
    }
    if (strcmp(cur, sent) == 0 && !InterlockedExchange(&g_focusResend, 0)) return;
    strcpy_s(sent, sizeof(sent), cur);
    json_esc(cur, esc, sizeof(esc));
    sprintf_s(m, sizeof(m), "{\"t\":\"op\",\"op\":{\"kind\":\"focus\",\"w\":\"%s\"}}", esc);
    ws_send(m);
}

// Inbound focus op (recv thread): {"t":"op","seq":..,"from":"<id>","op":{"kind":"focus","w":"..."}}
static void on_focus(const char *m) {
    const char *f = strstr(m, "\"from\":\""), *w = strstr(m, "\"w\":\"");
    char id[64], where[200];
    int i, o = 0;
    if (!f || !w) return;
    for (f += 8, i = 0; f[i] && f[i] != '"' && i < (int)sizeof(id) - 1; i++) id[i] = f[i];
    id[i] = 0;
    for (w += 5; *w && *w != '"' && o < (int)sizeof(where) - 1; w++) {
        if (*w == '\\' && w[1]) {
            w++;
            if (*w == 'u') { w += 4; continue; }             // json_esc only escapes control characters this way
        }
        where[o++] = *w;
    }
    where[o] = 0;
    char peersCopy[4096] = "";
    EnterCriticalSection(&g_netTextLock);
    for (i = 0; i < g_nfocus && strcmp(g_focus[i].id, id) != 0; i++) {}
    if (i == g_nfocus && g_nfocus < FOCUS_MAX) strcpy_s(g_focus[g_nfocus++].id, sizeof(g_focus[0].id), id);
    if (i < g_nfocus) strcpy_s(g_focus[i].where, sizeof(g_focus[0].where), where);
    if (g_peersJson[0]) strncpy_s(peersCopy, sizeof(peersCopy), g_peersJson, _TRUNCATE);
    LeaveCriticalSection(&g_netTextLock);
    if (peersCopy[0]) net_show_connected(peersCopy);
}

// "Alex: Piano roll - Kick<sep>Bo: Mixer" for the people in the session now (any thread).
static void focus_summary(char *out, int cap, const char *sep) {
    int i, o = 0;
    out[0] = 0;
    EnterCriticalSection(&g_netTextLock);
    for (i = 0; i < g_nfocus; i++) {
        char pat[96], who[64];
        const char *p, *q;
        sprintf_s(pat, sizeof(pat), "\"id\":\"%s\",\"name\":\"", g_focus[i].id);
        if (!g_focus[i].where[0] || !(p = strstr(g_peersJson, pat))) continue;   // left the session
        p += strlen(pat);
        q = strchr(p, '"');
        if (!q || q - p >= (int)sizeof(who)) continue;
        memcpy(who, p, q - p); who[q - p] = 0;
        o += _snprintf_s(out + o, cap - o, _TRUNCATE, "%s%s: %s", o ? sep : "", who, g_focus[i].where);
        if (o < 0 || o >= cap - 1) break;
    }
    LeaveCriticalSection(&g_netTextLock);
}

// ---- where everyone is pointing ----
// While the mouse is over the piano roll's note grid or the playlist, its position goes out in
// song terms (tick + key, or tick + track), so it lands on the same note / bar for everyone
// whatever their zoom, scroll or window size. Each peer is shown as a small arrow with their name
// on top of our editor when it shows the same pattern / arrangement: click-through windows owned
// by FL's main form, hidden when something else covers that point of the editor.
#define PRFORM_VA (g_fl.PRFORM)    // global -> var -> piano roll form (NULL until first opened)
#define CURPAT_VA (g_fl.CURPAT)    // global -> int: current pattern (what the piano roll edits)
#define ED_HWND       0x45c        // editor form: window handle
#define ED_TICKSPERPX (g_fl.ED_TICKSPERPX)        //   double: ticks per pixel (horizontal zoom)
#define ED_HSCROLL    (g_fl.ED_HSCROLL)        //   int: horizontal scroll, pixels
#define PR_GRID       (g_fl.PR_GRID)        // piano roll form: TEventPanel_PR (note grid)
#define PL_GRID       (g_fl.PL_GRID)        // playlist form: TEventPanel_AU (clip grid)
#define CTL_BOUNDS    0x90         // control: Left, Top, Width, Height in its form's client area
#define GRID_VSCROLL  (g_fl.GRID_VSCROLL)        // grid panel: vertical scroll, pixels
#define PR_TOPKEY     0x418        // piano roll grid: y = (topkey - key) * keyh - vscroll
#define PR_KEYH       0x520
#define TRK_TOP       0xb4         // playlist track (arrangement + t * 0x114): top y and height, pixels
#define TRK_H         0xb8
#define CUR_SEND_MS   25           // ~40 Hz cursor updates while moving
#define CUR_STALE_MS  30000        // nothing from them for this long: hide (they walked away)
#define CUR_KEY       RGB(255, 0, 254)   // transparent colour of the arrow windows

typedef struct { HWND h; int L, T, W, H, hs, vs, topkey, keyh; double tpp; char *arr; } EdGeom;
#define CUR_SHAPE_SZ    20
#define CUR_SHAPE_BYTES ((CUR_SHAPE_SZ * CUR_SHAPE_SZ) / 8)

typedef struct {
    char id[64]; char w[4]; int p, x, y, why; DWORD at; HWND ov; char name[64];
    double rx, ry; int hasPos, lastSx, lastSy;
    int drag, hasAnchor, anchorX, anchorY;
    int hasShape, shapeHx, shapeHy, isSlice, drawnSlice;
    uint32_t shapeHash, drawnShapeHash;
    unsigned char shape[CUR_SHAPE_BYTES];
    double zoom, startTick;
    int hasStartTick, snapMode, vs, hasVs, trkH, hasTrkH;
    char fw[4];
    int fp, wnx, wny, hasWinPos;
    char act[16]; DWORD actAt;
} PeerCursor;
static PeerCursor g_cur[FOCUS_MAX];
static int g_curNoCover = 0;               // FLIM_CURSOR_NOCOVER=1 (tests): show arrows even where FL is covered
static int g_ncur = 0;                     // guarded by g_netTextLock

// Where an editor's grid is and how it maps (any thread; FL's own fields, SEH-guarded).
// pl: 0 = piano roll, 1 = playlist. 0 = not there / not visible.
static int ed_geom(int pl, EdGeom *g) {
    __try {
        char *form = **(char ***)(g_flBase + ((pl ? PLFORM_VA : PRFORM_VA) - IMG_BASE)), *grid;
        if (!form) return 0;
        grid = *(char **)(form + (pl ? PL_GRID : PR_GRID));
        if (!grid) return 0;
        g->h = (HWND)(uintptr_t)*(uint32_t *)(form + ED_HWND);
        g->L = *(int *)(grid + CTL_BOUNDS); g->T = *(int *)(grid + CTL_BOUNDS + 4);
        g->W = *(int *)(grid + CTL_BOUNDS + 8); g->H = *(int *)(grid + CTL_BOUNDS + 12);
        g->tpp = *(double *)(form + ED_TICKSPERPX);
        g->hs = *(int *)(form + ED_HSCROLL);
        g->vs = *(int *)(grid + GRID_VSCROLL);
        g->topkey = *(int *)(grid + PR_TOPKEY);
        g->keyh = *(int *)(grid + PR_KEYH);
        g->arr = pl ? arr_obj(cur_arr()) : NULL;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    if (!g->h || !IsWindowVisible(g->h) || g->W <= 0 || g->H <= 0 || !(g->tpp > 0) || (!pl && g->keyh <= 0) || (pl && !g->arr)) return 0;
    return 1;
}
static int cur_pat(void) {
    __try { return **(int **)(g_flBase + (CURPAT_VA - IMG_BASE)); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
// Playlist track t: top y and height in the grid (before scrolling).
static int trk_rows(char *arr, int t, int *top, int *h) {
    __try {
        *top = *(int *)(arr + (size_t)t * PL_TRK_STRIDE + TRK_TOP);
        *h = *(int *)(arr + (size_t)t * PL_TRK_STRIDE + TRK_H);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    return 1;
}

// Screen point -> song position on editor pl: x = tick, y = key * 100 (piano roll) or
// track * 100 + percent into the track (playlist). 0 = not over that grid.
static int cur_from_screen(int pl, POINT s, int *ctx, int *x, int *y) {
    EdGeom g;
    HWND hw = WindowFromPoint(s);
    int t, top, h, yy;
    if (!ed_geom(pl, &g) || (hw != g.h && !IsChild(g.h, hw))) return 0;
    ScreenToClient(g.h, &s);
    s.x -= g.L; s.y -= g.T;
    if (s.x < 0 || s.y < 0 || s.x >= g.W || s.y >= g.H) return 0;
    *x = (int)((s.x + g.hs) * g.tpp);
    if (!pl) {
        *y = (int)(((double)g.topkey - (double)(s.y + g.vs) / g.keyh) * 100.0);
        *ctx = cur_pat();
        return *ctx >= 1;
    }
    yy = s.y + g.vs;
    for (t = 1; t <= PL_TRK_MAX && trk_rows(g.arr, t, &top, &h); t++)
        if (h > 0 && yy >= top && yy < top + h) { *y = t * 100 + (yy - top) * 100 / h; *ctx = cur_arr(); return 1; }
    return 0;
}

// Song position -> screen point on our editor pl. 1 = there, 0 = editor closed / scrolled away,
// -1 = covered by another window.
static int cur_to_screen(int pl, int x, int y, POINT *s) {
    EdGeom g;
    HWND hw;
    if (!ed_geom(pl, &g)) return 0;
    s->x = g.L + (int)(x / g.tpp) - g.hs;
    if (!pl) s->y = g.T + (int)(((double)g.topkey - y / 100.0) * g.keyh) - g.vs;
    else {
        int t = y / 100, top, h;
        if (t < 1 || t > PL_TRK_MAX || !trk_rows(g.arr, t, &top, &h)) return 0;
        s->y = g.T + top - g.vs + h * (y % 100) / 100;
    }
    if (s->x < g.L || s->y < g.T || s->x >= g.L + g.W || s->y >= g.T + g.H) return 0;
    ClientToScreen(g.h, s);
    hw = WindowFromPoint(*s);          // a plugin or another app on top? (our arrows let the point through)
    return g_curNoCover || hw == g.h || IsChild(g.h, hw) || wnd_class_is(hw, "FlimCursor") || wnd_class_is(hw, "FlimFx") ? 1 : -1;
}

static HWND find_form(const char *cls);

// Normalized Mixer cursor (0..10000 in TFXForm client area + selected mixer track in ctx).
static int mx_from_screen(POINT s, int *ctx, int *x, int *y) {
    HWND mh = find_form("TFXForm");
    HWND hw = WindowFromPoint(s);
    RECT rc;
    if (!mh || !IsWindowVisible(mh) || (hw != mh && !IsChild(mh, hw))) return 0;
    if (!GetClientRect(mh, &rc) || rc.right <= 0 || rc.bottom <= 0) return 0;
    ScreenToClient(mh, &s);
    if (s.x < 0 || s.y < 0 || s.x >= rc.right || s.y >= rc.bottom) return 0;
    *x = (int)(((long long)s.x * 10000) / rc.right);
    *y = (int)(((long long)s.y * 10000) / rc.bottom);
    *ctx = flim_midi_bridge_selected_mixer_track();
    if (*ctx < 0) *ctx = 0;
    return 1;
}

static int mx_to_screen(int x, int y, POINT *s) {
    HWND mh = find_form("TFXForm");
    HWND hw;
    RECT rc;
    if (!mh || !IsWindowVisible(mh)) return 0;
    if (!GetClientRect(mh, &rc) || rc.right <= 0 || rc.bottom <= 0) return 0;
    if (x < 0) x = 0; if (x > 10000) x = 10000;
    if (y < 0) y = 0; if (y > 10000) y = 10000;
    s->x = (int)(((long long)x * rc.right) / 10000);
    s->y = (int)(((long long)y * rc.bottom) / 10000);
    ClientToScreen(mh, s);
    hw = WindowFromPoint(*s);
    return g_curNoCover || hw == mh || IsChild(mh, hw) || wnd_class_is(hw, "FlimCursor") || wnd_class_is(hw, "FlimFx") ? 1 : -1;
}

// Normalized Channel Rack cursor (0..10000 in TStepSeqForm client area).
static int cr_from_screen(POINT s, int *ctx, int *x, int *y) {
    HWND ch = find_form("TStepSeqForm");
    HWND hw = WindowFromPoint(s);
    RECT rc;
    if (!ch || !IsWindowVisible(ch) || (hw != ch && !IsChild(ch, hw))) return 0;
    if (!GetClientRect(ch, &rc) || rc.right <= 0 || rc.bottom <= 0) return 0;
    ScreenToClient(ch, &s);
    if (s.x < 0 || s.y < 0 || s.x >= rc.right || s.y >= rc.bottom) return 0;
    *x = (int)(((long long)s.x * 10000) / rc.right);
    *y = (int)(((long long)s.y * 10000) / rc.bottom);
    *ctx = flim_midi_bridge_selected_channel();
    if (*ctx < 0) *ctx = 0;
    return 1;
}

static int cr_to_screen(int x, int y, POINT *s) {
    HWND ch = find_form("TStepSeqForm");
    HWND hw;
    RECT rc;
    if (!ch || !IsWindowVisible(ch)) return 0;
    if (!GetClientRect(ch, &rc) || rc.right <= 0 || rc.bottom <= 0) return 0;
    if (x < 0) x = 0; if (x > 10000) x = 10000;
    if (y < 0) y = 0; if (y > 10000) y = 10000;
    s->x = (int)(((long long)x * rc.right) / 10000);
    s->y = (int)(((long long)y * rc.bottom) / 10000);
    ClientToScreen(ch, s);
    hw = WindowFromPoint(*s);
    return g_curNoCover || hw == ch || IsChild(ch, hw) || wnd_class_is(hw, "FlimCursor") || wnd_class_is(hw, "FlimFx") ? 1 : -1;
}

static int pg_caption_hash(HWND h) {
    wchar_t cap[128] = L"";
    if (!h || !IsWindow(h)) return 0;
    InternalGetWindowText(h, cap, 128);
    if (!cap[0]) return 0;
    uint32_t hv = 2166136261u;
    for (int i = 0; cap[i]; i++) {
        hv ^= (uint32_t)cap[i];
        hv *= 16777619u;
    }
    return (int)(hv & 0x7FFFFFFFu);
}

static HWND pg_ancestor_from_hwnd(HWND hw) {
    DWORD myPid = GetCurrentProcessId();
    while (hw && hw != g_mainForm) {
        DWORD pid = 0;
        GetWindowThreadProcessId(hw, &pid);
        if (pid != myPid) return NULL;
        if (wnd_class_is(hw, "TPluginForm")) return hw;
        hw = GetParent(hw);
    }
    return NULL;
}

typedef struct { int wantHash; HWND found; int allowHidden; } PgFindCtx;
static BOOL CALLBACK pg_find_cb(HWND h, LPARAM lp) {
    PgFindCtx *c = (PgFindCtx *)lp;
    DWORD pid = 0;
    if (!c->allowHidden && (!IsWindowVisible(h) || IsIconic(h))) return TRUE;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId()) return TRUE;
    if (wnd_class_is(h, "TPluginForm") && pg_caption_hash(h) == c->wantHash) {
        c->found = h;
        return FALSE;
    }
    return TRUE;
}

static HWND find_plugin_form_by_hash_ex(int wantHash, int allowHidden) {
    PgFindCtx c = { wantHash, NULL, allowHidden };
    if (wantHash <= 0) return NULL;
    if (g_mainForm) EnumChildWindows(g_mainForm, pg_find_cb, (LPARAM)&c);
    if (!c.found) EnumWindows(pg_find_cb, (LPARAM)&c);
    return c.found;
}

static HWND find_plugin_form_by_hash(int wantHash) {
    return find_plugin_form_by_hash_ex(wantHash, 0);
}

// Anchored Plugin cursor: only tracks when cursor is over a visible TPluginForm.
static int pg_from_screen(POINT s, int *ctx, int *x, int *y) {
    HWND hw = WindowFromPoint(s);
    HWND pf = pg_ancestor_from_hwnd(hw);
    RECT rc;
    int hsh;
    if (!pf || !IsWindowVisible(pf)) return 0;
    hsh = pg_caption_hash(pf);
    if (hsh <= 0) return 0;
    if (!GetClientRect(pf, &rc) || rc.right <= 0 || rc.bottom <= 0) return 0;
    ScreenToClient(pf, &s);
    if (s.x < 0 || s.y < 0 || s.x >= rc.right || s.y >= rc.bottom) return 0;
    *x = (int)(((long long)s.x * 10000) / rc.right);
    *y = (int)(((long long)s.y * 10000) / rc.bottom);
    *ctx = hsh;
    return 1;
}

static int pg_to_screen(int wantHash, int x, int y, POINT *s) {
    HWND pf = find_plugin_form_by_hash(wantHash);
    HWND hw;
    RECT rc;
    if (!pf || !IsWindowVisible(pf)) return 0;
    if (!GetClientRect(pf, &rc) || rc.right <= 0 || rc.bottom <= 0) return 0;
    if (x < 0) x = 0; if (x > 10000) x = 10000;
    if (y < 0) y = 0; if (y > 10000) y = 10000;
    s->x = (int)(((long long)x * rc.right) / 10000);
    s->y = (int)(((long long)y * rc.bottom) / 10000);
    ClientToScreen(pf, s);
    hw = WindowFromPoint(*s);
    return g_curNoCover || hw == pf || IsChild(pf, hw) || wnd_class_is(hw, "FlimCursor") || wnd_class_is(hw, "FlimFx") ? 1 : -1;
}

static int cur_hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static uint32_t cur_fnv32(const unsigned char *buf, int len) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < len; i++) { h ^= buf[i]; h *= 16777619u; }
    return h ? h : 1;
}

// Capture a 20x20 1-bit monochrome silhouette of the current FL Studio tool cursor + hotspot.
static int cur_capture_shape(HCURSOR hc, int *hxOut, int *hyOut, char *hexOut, int hexCap) {
    static const char HEX[] = "0123456789abcdef";
    ICONINFO ii;
    BITMAP bm;
    unsigned char bits[CUR_SHAPE_BYTES];
    if (!hc || !hexOut || hexCap < CUR_SHAPE_BYTES * 2 + 1) return 0;
    memset(&ii, 0, sizeof(ii));
    if (!GetIconInfo(hc, &ii)) return 0;
    int bw = 32, bh = 32;
    if (ii.hbmColor && GetObject(ii.hbmColor, sizeof(bm), &bm)) { bw = bm.bmWidth; bh = bm.bmHeight; }
    else if (ii.hbmMask && GetObject(ii.hbmMask, sizeof(bm), &bm)) { bw = bm.bmWidth; bh = ii.hbmColor ? bm.bmHeight : bm.bmHeight / 2; }
    if (bw <= 0) bw = 32;
    if (bh <= 0) bh = 32;
    *hxOut = (int)((ii.xHotspot * CUR_SHAPE_SZ) / (DWORD)bw);
    *hyOut = (int)((ii.yHotspot * CUR_SHAPE_SZ) / (DWORD)bh);
    if (*hxOut >= CUR_SHAPE_SZ) *hxOut = CUR_SHAPE_SZ - 1;
    if (*hyOut >= CUR_SHAPE_SZ) *hyOut = CUR_SHAPE_SZ - 1;
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);

    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = CUR_SHAPE_SZ;
    bi.bmiHeader.biHeight = -CUR_SHAPE_SZ;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    uint32_t *pxW = NULL, *pxB = NULL;
    HDC sdc = GetDC(NULL);
    HDC dcW = CreateCompatibleDC(sdc), dcB = CreateCompatibleDC(sdc);
    HBITMAP bW = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, (void **)&pxW, NULL, 0);
    HBITMAP bB = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, (void **)&pxB, NULL, 0);
    int ok = 0;
    if (bW && bB && pxW && pxB) {
        HGDIOBJ oW = SelectObject(dcW, bW), oB = SelectObject(dcB, bB);
        for (int i = 0; i < CUR_SHAPE_SZ * CUR_SHAPE_SZ; i++) { pxW[i] = 0x00FFFFFFu; pxB[i] = 0x00000000u; }
        DrawIconEx(dcW, 0, 0, hc, CUR_SHAPE_SZ, CUR_SHAPE_SZ, 0, NULL, DI_NORMAL);
        DrawIconEx(dcB, 0, 0, hc, CUR_SHAPE_SZ, CUR_SHAPE_SZ, 0, NULL, DI_NORMAL);
        memset(bits, 0, sizeof(bits));
        int lit = 0;
        for (int i = 0; i < CUR_SHAPE_SZ * CUR_SHAPE_SZ; i++) {
            uint32_t w = pxW[i] & 0xFFFFFFu, b = pxB[i] & 0xFFFFFFu;
            int wr = (w >> 16) & 0xFF, wg = (w >> 8) & 0xFF, wb = w & 0xFF;
            int br = (b >> 16) & 0xFF, bg = (b >> 8) & 0xFF, bb = b & 0xFF;
            // Any pixel that differs from white background OR black background (or has color) is opaque cursor ink.
            int diff = abs(wr - br) + abs(wg - bg) + abs(wb - bb);
            if (diff < 680) {
                bits[i >> 3] |= (unsigned char)(1u << (i & 7));
                lit++;
            }
        }
        SelectObject(dcW, oW);
        SelectObject(dcB, oB);
        if (lit >= 6 && lit < CUR_SHAPE_SZ * CUR_SHAPE_SZ - 8) {
            for (int i = 0; i < CUR_SHAPE_BYTES; i++) {
                hexOut[i * 2] = HEX[(bits[i] >> 4) & 0xF];
                hexOut[i * 2 + 1] = HEX[bits[i] & 0xF];
            }
            hexOut[CUR_SHAPE_BYTES * 2] = 0;
            ok = 1;
        }
    }
    if (bW) DeleteObject(bW);
    if (bB) DeleteObject(bB);
    DeleteDC(dcW); DeleteDC(dcB);
    ReleaseDC(NULL, sdc);
    return ok;
}

static int norm_window_pos(HWND hw, int *wnx, int *wny) {
    RECT mr, wr;
    if (!hw || !IsWindow(hw) || !g_mainForm || !IsWindow(g_mainForm)) return 0;
    if (IsIconic(hw) || !IsWindowVisible(hw)) return 0;
    if (!GetWindowRect(g_mainForm, &mr) || !GetWindowRect(hw, &wr)) return 0;
    int mw = mr.right - mr.left, mh = mr.bottom - mr.top;
    int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
    if (mw <= 0 || mh <= 0) return 0;
    int availW = mw - ww, availH = mh - wh;
    if (availW < 1) availW = 1;
    if (availH < 1) availH = 1;
    int nx = (int)(((long long)(wr.left - mr.left) * 10000) / availW);
    int ny = (int)(((long long)(wr.top - mr.top) * 10000) / availH);
    if (nx < 0) nx = 0; if (nx > 10000) nx = 10000;
    if (ny < 0) ny = 0; if (ny > 10000) ny = 10000;
    *wnx = nx; *wny = ny;
    return 1;
}

static void apply_norm_window_pos(HWND hw, int wnx, int wny) {
    RECT mr, wr;
    if (!hw || !IsWindow(hw) || !g_mainForm || !IsWindow(g_mainForm)) return;
    if (!GetWindowRect(g_mainForm, &mr) || !GetWindowRect(hw, &wr)) return;
    int mw = mr.right - mr.left, mh = mr.bottom - mr.top;
    int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
    if (mw <= 0 || mh <= 0) return;
    int availW = mw - ww; if (availW < 0) availW = 0;
    int availH = mh - wh; if (availH < 0) availH = 0;
    if (wnx < 0) wnx = 0; if (wnx > 10000) wnx = 10000;
    if (wny < 0) wny = 0; if (wny > 10000) wny = 10000;
    int tx = mr.left + (int)(((long long)availW * wnx) / 10000);
    int ty = mr.top + (int)(((long long)availH * wny) / 10000);
    // Clamp so title bar & top-left corner are always reachable inside FL Studio
    if (tx < mr.left) tx = mr.left;
    if (ty < mr.top + 36) ty = mr.top + 36;
    if (tx > mr.right - 80) tx = mr.right - 80;
    if (ty > mr.bottom - 48) ty = mr.bottom - 48;
    LONG_PTR st = GetWindowLongPtrW(hw, GWL_STYLE);
    if (st & WS_CHILD) {
        HWND par = GetAncestor(hw, GA_PARENT);
        if (par) {
            POINT pt = { tx, ty };
            ScreenToClient(par, &pt);
            tx = pt.x; ty = pt.y;
        }
    }
    RECT cur;
    if (st & WS_CHILD) rect_in_parent(hw, &cur);
    else GetWindowRect(hw, &cur);
    if (abs(cur.left - tx) > 2 || abs(cur.top - ty) > 2) {
        SetWindowPos(hw, HWND_TOP, tx, ty, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
}

// Poll thread: tell the others where our mouse is (anchored strictly to Playlist, Piano Roll, Mixer, Channel Rack or open Plugin).
static void cursor_poll(DWORD now) {
    static DWORD last = 0;
    static char sent[256] = "";
    static HCURSOR lastCurH = NULL;
    static char lastShapeJson[160] = "";
    char cur[256], fwJson[96] = "", m[512];
    POINT s;
    int pl, ctx = 0, x = 0, y = 0, on = 0;
    int drag = (GetAsyncKeyState(VK_LBUTTON) < 0) ? 1 : 0;
    if (now - last < CUR_SEND_MS || !g_ws) return;
    last = now;
    if (GetCursorPos(&s)) {
        if (!g_bridgeOnlyMode) {
            for (pl = 0; pl < 2 && !on; pl++)
                if (cur_from_screen(pl, s, &ctx, &x, &y)) {
                    EdGeom gz;
                    on = 1;
                    if (ed_geom(pl, &gz) && gz.tpp > 0.0 && gz.tpp < 5000.0) {
                        int st = (int)(gz.hs * gz.tpp);
                        int sn = flim_midi_bridge_snap_mode();
                        int th = 0, top0 = 0;
                        if (pl == 1) trk_rows(gz.arr, 1, &top0, &th);
                        else th = gz.keyh;
                        if (st < 0) st = 0;
                        _snprintf_s(cur, sizeof(cur), _TRUNCATE, "\"w\":\"%s\",\"p\":%d,\"x\":%d,\"y\":%d,\"d\":%d,\"z\":%.4f,\"st\":%d,\"vs\":%d,\"th\":%d,\"sn\":%d",
                                    pl ? "pl" : "pr", ctx, x, y, drag, gz.tpp, st, gz.vs, th, sn);
                    } else {
                        _snprintf_s(cur, sizeof(cur), _TRUNCATE, "\"w\":\"%s\",\"p\":%d,\"x\":%d,\"y\":%d,\"d\":%d", pl ? "pl" : "pr", ctx, x, y, drag);
                    }
                }
        }
        if (!on && mx_from_screen(s, &ctx, &x, &y)) {
            on = 1;
            _snprintf_s(cur, sizeof(cur), _TRUNCATE, "\"w\":\"mx\",\"p\":%d,\"x\":%d,\"y\":%d,\"d\":%d", ctx, x, y, drag);
        }
        if (!on && cr_from_screen(s, &ctx, &x, &y)) {
            on = 1;
            _snprintf_s(cur, sizeof(cur), _TRUNCATE, "\"w\":\"cr\",\"p\":%d,\"x\":%d,\"y\":%d,\"d\":%d", ctx, x, y, drag);
        }
        if (!on && pg_from_screen(s, &ctx, &x, &y)) {
            on = 1;
            _snprintf_s(cur, sizeof(cur), _TRUNCATE, "\"w\":\"pg\",\"p\":%d,\"x\":%d,\"y\":%d,\"d\":%d", ctx, x, y, drag);
        }
    }
    // Track focused window & normalized position (independent of mouse hover)
    {
        HWND fh = g_focusHwnd ? g_focusHwnd : GetForegroundWindow();
        HWND pf = fh ? pg_ancestor_from_hwnd(fh) : NULL;
        int wnx = 0, wny = 0;
        if (pf && norm_window_pos(pf, &wnx, &wny)) {
            int ph = pg_caption_hash(pf);
            if (ph > 0) _snprintf_s(fwJson, sizeof(fwJson), _TRUNCATE, ",\"fw\":\"pg\",\"fp\":%d,\"wnx\":%d,\"wny\":%d", ph, wnx, wny);
        } else if (fh) {
            HWND cr = find_form("TStepSeqForm");
            HWND mx = find_form("TFXForm");
            if (cr && (fh == cr || IsChild(cr, fh)) && norm_window_pos(cr, &wnx, &wny)) {
                _snprintf_s(fwJson, sizeof(fwJson), _TRUNCATE, ",\"fw\":\"cr\",\"fp\":%d,\"wnx\":%d,\"wny\":%d", flim_midi_bridge_selected_channel(), wnx, wny);
            } else if (mx && (fh == mx || IsChild(mx, fh)) && norm_window_pos(mx, &wnx, &wny)) {
                _snprintf_s(fwJson, sizeof(fwJson), _TRUNCATE, ",\"fw\":\"mx\",\"fp\":%d,\"wnx\":%d,\"wny\":%d", flim_midi_bridge_selected_mixer_track(), wnx, wny);
            } else if (!g_bridgeOnlyMode) {
                EdGeom gp;
                if (ed_geom(0, &gp) && gp.h && (fh == gp.h || IsChild(gp.h, fh)))
                    _snprintf_s(fwJson, sizeof(fwJson), _TRUNCATE, ",\"fw\":\"pr\",\"fp\":%d", cur_pat());
                else if (ed_geom(1, &gp) && gp.h && (fh == gp.h || IsChild(gp.h, fh)))
                    _snprintf_s(fwJson, sizeof(fwJson), _TRUNCATE, ",\"fw\":\"pl\",\"fp\":%d", cur_arr());
            }
        }
    }
    int shapeChanged = 0;
    if (on) {
        CURSORINFO ci;
        ci.cbSize = sizeof(ci);
        if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor != lastCurH) {
            static HCURSOR hStdArrow = NULL;
            char hx[CUR_SHAPE_BYTES * 2 + 1];
            int sx = 0, sy = 0;
            if (!hStdArrow) hStdArrow = LoadCursorA(NULL, IDC_ARROW);
            int isCustomTool = (ci.hCursor != hStdArrow) ? 1 : 0;
            lastCurH = ci.hCursor;
            if (cur_capture_shape(ci.hCursor, &sx, &sy, hx, sizeof(hx)))
                _snprintf_s(lastShapeJson, sizeof(lastShapeJson), _TRUNCATE, ",\"ca\":%d,\"cs\":\"%d,%d,%s\"", isCustomTool, sx, sy, hx);
            else
                lastShapeJson[0] = 0;
            shapeChanged = 1;
        }
    }
    if (!on) strcpy_s(cur, sizeof(cur), "\"w\":\"\"");
    strncat_s(cur, sizeof(cur), fwJson, _TRUNCATE);
    if (!shapeChanged && strcmp(cur, sent) == 0) return;
    strcpy_s(sent, sizeof(sent), cur);
    _snprintf_s(m, sizeof(m), _TRUNCATE, "{\"t\":\"op\",\"op\":{\"kind\":\"cur\",%s%s}}", cur, on ? lastShapeJson : "");
    ws_send(m);
}

// Inbound cur op (recv thread): {"t":"op",..,"from":"<id>","op":{"kind":"cur","w":"pr"|"pl"|"mx"|"cr"|"pg","p":3,"x":..,"y":..,"d":0|1,"cs":"hx,hy,<hex>"}}
static void on_cursor(const char *m) {
    const char *f = strstr(m, "\"from\":\""), *w = strstr(m, "\"w\":\""), *cs = strstr(m, "\"cs\":\"");
    char id[64];
    int i, p = 0, x = 0, y = 0, d = 0;
    if (!f || !w) return;
    for (f += 8, i = 0; f[i] && f[i] != '"' && i < (int)sizeof(id) - 1; i++) id[i] = f[i];
    id[i] = 0;
    int_after(m, NULL, "\"p\":", &p);
    int_after(m, NULL, "\"x\":", &x);
    int_after(m, NULL, "\"y\":", &y);
    int_after(m, NULL, "\"d\":", &d);
    double zval = 0.0;
    int stval = 0, hasSt = 0, vsval = 0, hasVs = 0, thval = 0, hasTh = 0, snval = -1, caVal = 0, fp = -1, wnx = 0, wny = 0, hasWn = 0;
    const char *fwq = strstr(m, "\"fw\":\"");
    { const char *zq = strstr(m, "\"z\":"); if (zq) zval = strtod(zq + 4, NULL); }
    hasSt = int_after(m, NULL, "\"st\":", &stval);
    hasVs = int_after(m, NULL, "\"vs\":", &vsval);
    hasTh = int_after(m, NULL, "\"th\":", &thval);
    int_after(m, NULL, "\"sn\":", &snval);
    int_after(m, NULL, "\"ca\":", &caVal);
    int_after(m, NULL, "\"fp\":", &fp);
    if (int_after(m, NULL, "\"wnx\":", &wnx) && int_after(m, NULL, "\"wny\":", &wny)) hasWn = 1;
    EnterCriticalSection(&g_netTextLock);
    for (i = 0; i < g_ncur && strcmp(g_cur[i].id, id) != 0; i++) {}
    if (i == g_ncur && g_ncur < FOCUS_MAX) { memset(&g_cur[i], 0, sizeof(g_cur[i])); g_cur[i].why = -1; strcpy_s(g_cur[g_ncur++].id, sizeof(g_cur[0].id), id); }
    if (i < g_ncur) {
        PeerCursor *c = &g_cur[i];
        int isPrPl = (w[5] == 'p' && (w[6] == 'r' || w[6] == 'l'));
        int isMx   = (w[5] == 'm' && w[6] == 'x');
        int isCr   = (w[5] == 'c' && w[6] == 'r');
        int isPg   = (w[5] == 'p' && w[6] == 'g');
        int on = isPrPl || isMx || isCr || isPg;
        int switched = !c->hasPos || !on || c->w[0] != w[5] || c->w[1] != w[6] || (!isMx && !isCr && c->p != p);
        if (d && (!c->drag || switched)) {
            c->anchorX = x; c->anchorY = y; c->hasAnchor = 1;
        } else if (!d) {
            c->hasAnchor = 0;
        }
        c->drag = d ? 1 : 0;
        c->w[0] = on ? w[5] : 0; c->w[1] = on ? w[6] : 0; c->w[2] = 0;
        c->p = p; c->x = x; c->y = y; c->at = GetTickCount();
        if (zval > 0.01 && zval < 5000.0) c->zoom = zval;
        if (hasSt) { c->startTick = (double)stval; c->hasStartTick = 1; } else { c->hasStartTick = 0; }
        if (hasVs && vsval >= 0) { c->vs = vsval; c->hasVs = 1; } else { c->hasVs = 0; }
        if (hasTh && thval > 0) { c->trkH = thval; c->hasTrkH = 1; } else { c->hasTrkH = 0; }
        c->snapMode = (snval >= 0 && snval <= 32) ? snval : -1;
        if (fwq && fwq[6] && fwq[7] && fwq[6] != '"' && fwq[7] != '"') {
            c->fw[0] = fwq[6]; c->fw[1] = fwq[7]; c->fw[2] = 0;
            c->fp = fp;
            c->wnx = wnx; c->wny = wny; c->hasWinPos = hasWn;
        } else {
            c->fw[0] = 0; c->hasWinPos = 0;
        }
        if (switched) { c->rx = (double)x; c->ry = (double)y; c->hasPos = on; }
        if (cs) {
            const char *q = cs + 6;
            char *ep = NULL;
            int shx = (int)strtol(q, &ep, 10);
            if (ep && *ep == ',') {
                int shy = (int)strtol(ep + 1, &ep, 10);
                if (ep && *ep == ',') {
                    const char *h = ep + 1;
                    unsigned char dec[CUR_SHAPE_BYTES];
                    int ok = 1;
                    for (int bi = 0; bi < CUR_SHAPE_BYTES; bi++) {
                        if (!h[bi * 2] || !h[bi * 2 + 1]) { ok = 0; break; }
                        int hi = cur_hex_val(h[bi * 2]), lo = cur_hex_val(h[bi * 2 + 1]);
                        if (hi < 0 || lo < 0) { ok = 0; break; }
                        dec[bi] = (unsigned char)((hi << 4) | lo);
                    }
                    if (ok) {
                        uint32_t newHash = cur_fnv32(dec, CUR_SHAPE_BYTES);
                        memcpy(c->shape, dec, CUR_SHAPE_BYTES);
                        c->shapeHx = (shx >= 0 && shx < CUR_SHAPE_SZ) ? shx : 0;
                        c->shapeHy = (shy >= 0 && shy < CUR_SHAPE_SZ) ? shy : 0;
                        c->shapeHash = newHash;
                        c->hasShape = 1;
                        // Exact FL Studio Slice blade cursor hash (never classify IDC_ARROW ca=0)
                        c->isSlice = (isPrPl && caVal && newHash == 0x4EA84697u);
                    }
                }
            }
        }
    }
    LeaveCriticalSection(&g_netTextLock);
}

static void peer_note_activity(const char *id, const char *act) {
    int i;
    DWORD now = GetTickCount();
    if (!id || !id[0] || !act || !act[0]) return;
    EnterCriticalSection(&g_netTextLock);
    for (i = 0; i < g_ncur; i++) {
        if (strcmp(g_cur[i].id, id) == 0) {
            strncpy_s(g_cur[i].act, sizeof(g_cur[i].act), act, _TRUNCATE);
            g_cur[i].actAt = now;
            break;
        }
    }
    LeaveCriticalSection(&g_netTextLock);
}

static COLORREF cursor_color(const char *id) {
    static const COLORREF pal[] = { RGB(0xff, 0x8a, 0x3d), RGB(0x3d, 0xc8, 0xff), RGB(0xb4, 0x6c, 0xff), RGB(0x5c, 0xe0, 0x7a),
                                    RGB(0xff, 0x5c, 0x8a), RGB(0xff, 0xd2, 0x3d), RGB(0x3d, 0xff, 0xd8), RGB(0xff, 0x6c, 0xff) };
    if (id && id[0]) {
        char pat[96];
        COLORREF found = 0;
        int hasFound = 0;
        sprintf_s(pat, sizeof(pat), "\"id\":\"%s\"", id);
        EnterCriticalSection(&g_netTextLock);
        if (g_peersJson[0]) {
            const char *p = strstr(g_peersJson, pat);
            if (p) {
                const char *end = strchr(p, '}');
                const char *cp = strstr(p, "\"color\":\"#");
                if (cp && (!end || cp < end)) {
                    char hx[7];
                    memcpy(hx, cp + 10, 6); hx[6] = 0;
                    char *ep = NULL;
                    unsigned long rgb = strtoul(hx, &ep, 16);
                    if (ep && *ep == 0) { found = RGB((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF); hasFound = 1; }
                }
            }
        }
        LeaveCriticalSection(&g_netTextLock);
        if (hasFound) return found;
    }
    uint64_t h = fnv_add(1469598103934665603ull, id, strlen(id));
    return pal[h % (sizeof(pal) / sizeof(pal[0]))];
}
static HFONT cursor_font(int sc) {
    return CreateFontW(-13 * sc / 100, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
}

// Cursor + name label; everything in CUR_KEY is see-through. Uses each peer's synced color
// and dynamically renders their current FL Studio tool cursor silhouette when available.
static LRESULT CALLBACK cursor_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_NCHITTEST) return HTTRANSPARENT;
    if (m == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc, lb;
        SIZE ts;
        wchar_t name[64];
        int sc = (int)(intptr_t)GetPropW(h, L"sc"), n, k;
        COLORREF baseClr = (COLORREF)GetWindowLongPtrW(h, GWLP_USERDATA);
        const unsigned char *shapeProp = (const unsigned char *)GetPropW(h, L"shape");
        unsigned char shapeCopy[CUR_SHAPE_BYTES];
        const unsigned char *shape = NULL;
        if (shapeProp) {
            EnterCriticalSection(&g_netTextLock);
            memcpy(shapeCopy, shapeProp, CUR_SHAPE_BYTES);
            LeaveCriticalSection(&g_netTextLock);
            shape = shapeCopy;
        }
        int isSlice = (int)(intptr_t)GetPropW(h, L"slice");
        int sliceX = (int)(intptr_t)GetPropW(h, L"slicex");
        int sliceOffY = (int)(intptr_t)GetPropW(h, L"sliceoy");
        int slicePad = isSlice ? (6 * sc / 100) : 0;
        HBRUSH bk = CreateSolidBrush(CUR_KEY), br = CreateSolidBrush(baseClr);
        HBRUSH pillBr = CreateSolidBrush(RGB(0x14, 0x16, 0x1A));
        HPEN pen = CreatePen(PS_SOLID, 1, RGB(0x20, 0x20, 0x20));
        HPEN pillPen = CreatePen(PS_SOLID, 1, baseClr);
        HFONT f = cursor_font(sc);
        HGDIOBJ of, op, ob;
        GetClientRect(h, &rc);
        FillRect(dc, &rc, bk);
        op = SelectObject(dc, pen); ob = SelectObject(dc, br); of = SelectObject(dc, f);
        if (isSlice) {
            int cx = slicePad + sliceX * sc / 100;
            int chv = 4 * sc / 100;
            int topY = 5 * sc / 100;
            int botY = rc.bottom - 5 * sc / 100;
            HPEN cutOut = CreatePen(PS_SOLID, 3, RGB(0x10, 0x14, 0x1C));
            HPEN cutPen = CreatePen(PS_SOLID, 2, baseClr);
            // Vertical cut line with FL-style top 'v' and bottom '^' chevrons
            SelectObject(dc, cutOut);
            MoveToEx(dc, cx, topY, NULL); LineTo(dc, cx, botY);
            MoveToEx(dc, cx - chv, topY - chv, NULL); LineTo(dc, cx, topY); LineTo(dc, cx + chv, topY - chv);
            MoveToEx(dc, cx - chv, botY + chv, NULL); LineTo(dc, cx, botY); LineTo(dc, cx + chv, botY + chv);
            SelectObject(dc, cutPen);
            MoveToEx(dc, cx, topY, NULL); LineTo(dc, cx, botY);
            MoveToEx(dc, cx - chv, topY - chv, NULL); LineTo(dc, cx, topY); LineTo(dc, cx + chv, topY - chv);
            MoveToEx(dc, cx - chv, botY + chv, NULL); LineTo(dc, cx, botY); LineTo(dc, cx + chv, botY + chv);
            SelectObject(dc, pen); SelectObject(dc, br);
            DeleteObject(cutPen);
            DeleteObject(cutOut);
        }
        if (shape) {
            // Crisp 1px dark outline + peer-colored tool silhouette
            HBRUSH outBr = CreateSolidBrush(RGB(0x18, 0x18, 0x1C));
            for (int sy = 0; sy < CUR_SHAPE_SZ; sy++) {
                for (int sx = 0; sx < CUR_SHAPE_SZ; sx++) {
                    if (!(shape[(sy * CUR_SHAPE_SZ + sx) >> 3] & (1u << ((sy * CUR_SHAPE_SZ + sx) & 7)))) continue;
                    int px0 = slicePad + sx * sc / 100, py0 = (sy + sliceOffY) * sc / 100;
                    int pw = (sc + 99) / 100;
                    if (pw < 1) pw = 1;
                    RECT pr = { px0 - 1, py0 - 1, px0 + pw + 1, py0 + pw + 1 };
                    FillRect(dc, &pr, outBr);
                }
            }
            for (int sy = 0; sy < CUR_SHAPE_SZ; sy++) {
                for (int sx = 0; sx < CUR_SHAPE_SZ; sx++) {
                    if (!(shape[(sy * CUR_SHAPE_SZ + sx) >> 3] & (1u << ((sy * CUR_SHAPE_SZ + sx) & 7)))) continue;
                    int px0 = slicePad + sx * sc / 100, py0 = (sy + sliceOffY) * sc / 100;
                    int pw = (sc + 99) / 100;
                    if (pw < 1) pw = 1;
                    RECT pr = { px0, py0, px0 + pw, py0 + pw };
                    FillRect(dc, &pr, br);
                }
            }
            DeleteObject(outBr);
        } else {
            POINT arrow[7] = { {0, 0}, {0, 16}, {4, 12}, {7, 19}, {10, 18}, {7, 11}, {12, 11} };
            for (k = 0; k < 7; k++) { arrow[k].x = arrow[k].x * sc / 100; arrow[k].y = arrow[k].y * sc / 100; }
            Polygon(dc, arrow, 7);
        }
        n = GetWindowTextW(h, name, 64);
        GetTextExtentPoint32W(dc, name, n, &ts);
        lb.left = slicePad + (shape ? 16 : 12) * sc / 100; lb.top = (16 + sliceOffY) * sc / 100;
        lb.right = lb.left + ts.cx + 8 * sc / 100; lb.bottom = lb.top + ts.cy + 2 * sc / 100;
        SelectObject(dc, pillBr); SelectObject(dc, pillPen);
        RoundRect(dc, lb.left, lb.top, lb.right, lb.bottom, 6 * sc / 100, 6 * sc / 100);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, baseClr);
        TextOutW(dc, lb.left + 4 * sc / 100, lb.top + 1 * sc / 100, name, n);
        SelectObject(dc, of); SelectObject(dc, op); SelectObject(dc, ob);
        DeleteObject(f); DeleteObject(pillPen); DeleteObject(pillBr); DeleteObject(pen); DeleteObject(br); DeleteObject(bk);
        EndPaint(h, &ps);
        return 0;
    }
    if (m == WM_DESTROY) { RemovePropW(h, L"sc"); RemovePropW(h, L"shape"); RemovePropW(h, L"slice"); RemovePropW(h, L"slicex"); RemovePropW(h, L"sliceoy"); }
    return DefWindowProcW(h, m, wp, lp);
}

static HWND cursor_window(const char *id, const char *name, const unsigned char *shapePtr, int isSlice, int sliceHx) {
    static int reg = 0;
    wchar_t wn[64];
    HDC dc = GetDC(g_mainForm);
    int sc = MulDiv(GetDeviceCaps(dc, LOGPIXELSY), 100, 96);
    HFONT f = cursor_font(sc);
    HGDIOBJ of = SelectObject(dc, f);
    SIZE ts;
    HWND h;
    int offY = isSlice ? 28 : 0;
    int slicePad = isSlice ? (6 * sc / 100) : 0;
    if (!reg) {
        WNDCLASSW wc; memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc = cursor_proc; wc.hInstance = g_hinst; wc.lpszClassName = L"FlimCursor";
        RegisterClassW(&wc);
        reg = 1;
    }
    MultiByteToWideChar(CP_UTF8, 0, name, -1, wn, 64);
    GetTextExtentPoint32W(dc, wn, (int)wcslen(wn), &ts);
    SelectObject(dc, of); DeleteObject(f);
    ReleaseDC(g_mainForm, dc);
    int winH = isSlice ? (84 * sc / 100) : ((20 + 4) * sc / 100 + ts.cy);
    h = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"FlimCursor", wn, WS_POPUP,
                        0, 0, slicePad + (20 + 8 + 2) * sc / 100 + ts.cx, winH, g_mainForm, NULL, g_hinst, NULL);
    if (!h) return NULL;
    SetLayeredWindowAttributes(h, CUR_KEY, 0, LWA_COLORKEY);
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)cursor_color(id));
    SetPropW(h, L"sc", (HANDLE)(intptr_t)sc);
    if (shapePtr) SetPropW(h, L"shape", (HANDLE)shapePtr);
    if (isSlice) {
        SetPropW(h, L"slice", (HANDLE)(intptr_t)1);
        SetPropW(h, L"slicex", (HANDLE)(intptr_t)(sliceHx >= 0 ? sliceHx : 0));
        SetPropW(h, L"sliceoy", (HANDLE)(intptr_t)offY);
    }
    return h;
}

// Keep all canvas overlays below the HUD (g_netBar) and above FL Studio.
static HWND overlay_z_after(void) {
    return (g_netBar && IsWindow(g_netBar) && IsWindowVisible(g_netBar)) ? g_netBar : HWND_TOP;
}

static int is_flim_overlay_wnd(HWND h) {
    char cls[48];
    if (!h) return 0;
    if (h == g_netBar) return 1;
    cls[0] = 0;
    if (GetClassNameA(h, cls, sizeof(cls)) > 0 && strncmp(cls, "Flim", 4) == 0) return 1;
    return 0;
}

// Clip a popup canvas overlay (zone fill, zone borders/tags) so FL Studio child/floating windows
// above editorForm (e.g. Piano roll, Mixer, Plugins) paint cleanly IN FRONT of it.
static void overlay_clip_for_editor(HWND ovWnd, HWND editorForm, int orgX, int orgY, int W, int H) {
    HRGN rgn;
    HWND parent, sib, top;
    DWORD myPid = GetCurrentProcessId();
    if (!ovWnd || !editorForm || W <= 0 || H <= 0) return;
    rgn = CreateRectRgn(0, 0, W, H);
    if (!rgn) return;

    // 1. Subtract docked sibling FL forms above editorForm in the MDI client / main form Z-order.
    parent = GetParent(editorForm);
    if (parent) {
        for (sib = GetWindow(editorForm, GW_HWNDPREV); sib; sib = GetWindow(sib, GW_HWNDPREV)) {
            RECT sr;
            if (!IsWindowVisible(sib) || is_flim_overlay_wnd(sib)) continue;
            if (!GetWindowRect(sib, &sr)) continue;
            int l = sr.left - orgX, t = sr.top - orgY, r = sr.right - orgX, b = sr.bottom - orgY;
            if (l < 0) l = 0; if (t < 0) t = 0; if (r > W) r = W; if (b > H) b = H;
            if (r > l && b > t) {
                HRGN hole = CreateRectRgn(l, t, r, b);
                if (hole) { CombineRgn(rgn, rgn, hole, RGN_DIFF); DeleteObject(hole); }
            }
        }
    }

    // 2. Subtract detached/floating FL Studio windows (and other foreground windows) above editorForm / g_mainForm.
    {
        HWND stopAt = parent ? g_mainForm : editorForm;
        for (top = GetTopWindow(NULL); top && top != stopAt; top = GetWindow(top, GW_HWNDNEXT)) {
            RECT sr;
            DWORD pid = 0;
            LONG_PTR ex;
            if (!IsWindowVisible(top) || IsIconic(top) || is_flim_overlay_wnd(top)) continue;
            ex = GetWindowLongPtrW(top, GWL_EXSTYLE);
            if (ex & WS_EX_TRANSPARENT) continue;
            GetWindowThreadProcessId(top, &pid);
            if (pid != myPid) continue; // only clip sibling/detached FL windows (e.g. Piano Roll, Plugins, Mixer)
            if (top == editorForm || IsChild(editorForm, top)) continue;
            if (!GetWindowRect(top, &sr)) continue;
            int l = sr.left - orgX, t = sr.top - orgY, r = sr.right - orgX, b = sr.bottom - orgY;
            if (l < 0) l = 0; if (t < 0) t = 0; if (r > W) r = W; if (b > H) b = H;
            if (r > l && b > t) {
                HRGN hole = CreateRectRgn(l, t, r, b);
                if (hole) { CombineRgn(rgn, rgn, hole, RGN_DIFF); DeleteObject(hole); }
            }
        }
    }

    if (!SetWindowRgn(ovWnd, rgn, TRUE)) DeleteObject(rgn);
}

// Main thread (net bar timer): place, show or hide every peer's arrow.
static void cursor_update(void) {
    DWORD now = GetTickCount();
    int i, live = g_netState == NET_ON && g_mainForm && !IsIconic(g_mainForm);
    EnterCriticalSection(&g_netTextLock);
    for (i = 0; i < g_ncur; i++) {
        PeerCursor *c = &g_cur[i];
        POINT s;
        char pat[96], name[64];
        const char *p = NULL, *q;
        int isMx = (c->w[0] == 'm' && c->w[1] == 'x');
        int isCr = (c->w[0] == 'c' && c->w[1] == 'r');
        int isPg = (c->w[0] == 'p' && c->w[1] == 'g');
        int isAnchored = isMx || isCr || isPg;
        int pl = c->w[1] == 'l', why;
        static const char *const WHY[] = { "shown", "not connected / FL minimized", "not over a grid", "idle",
                                           "left", "other pattern / arrangement", "not in view", "covered" };
        sprintf_s(pat, sizeof(pat), "\"id\":\"%s\",\"name\":\"", c->id);
        why = !live ? 1 : !c->w[0] ? 2 : now - c->at >= CUR_STALE_MS ? 3 : !(p = strstr(g_peersJson, pat)) ? 4 :
              (!isAnchored && (g_bridgeOnlyMode || c->p != (pl ? cur_arr() : cur_pat()))) ? 5 : 0;
        if (!why) {
            // Smooth exponential interpolation (~60 FPS) with zero sluggish lag.
            if (!c->hasPos) { c->rx = (double)c->x; c->ry = (double)c->y; c->hasPos = 1; }
            else {
                double dx = (double)c->x - c->rx, dy = (double)c->y - c->ry;
                if (dx * dx + dy * dy < 4.0) { c->rx = (double)c->x; c->ry = (double)c->y; }
                else { c->rx += dx * 0.42; c->ry += dy * 0.42; }
            }
            int r = isMx ? mx_to_screen((int)(c->rx + 0.5), (int)(c->ry + 0.5), &s)
                  : isCr ? cr_to_screen((int)(c->rx + 0.5), (int)(c->ry + 0.5), &s)
                  : isPg ? pg_to_screen(c->p, (int)(c->rx + 0.5), (int)(c->ry + 0.5), &s)
                         : cur_to_screen(pl, (int)(c->rx + 0.5), (int)(c->ry + 0.5), &s);
            why = r > 0 ? 0 : r == 0 ? 6 : 7;
        }
        if (why != c->why) { c->why = why; logmsg("CURSOR %s: %s", c->id, WHY[why]); }
        if (why) {
            if (c->ov && IsWindowVisible(c->ov)) ShowWindow(c->ov, SW_HIDE);
            c->hasPos = 0;
            continue;
        }
        p += strlen(pat);
        q = strchr(p, '"');
        if (!q || q - p >= (int)sizeof(name)) continue;
        memcpy(name, p, q - p); name[q - p] = 0;
        {
            char disp[88];
            if (g_visualMode != 2 && c->act[0] && now - c->actAt < 2500)
                sprintf_s(disp, sizeof(disp), "%s \xC2\xB7 %s", name, c->act);
            else if (isMx && g_visualMode != 2) {
                if (c->p == 0) sprintf_s(disp, sizeof(disp), "%s \xC2\xB7 Master", name);
                else if (c->p > 0) sprintf_s(disp, sizeof(disp), "%s \xC2\xB7 Ins %d", name, c->p);
                else strncpy_s(disp, sizeof(disp), name, _TRUNCATE);
            } else
                strncpy_s(disp, sizeof(disp), name, _TRUNCATE);
            int wantSlice = (c->isSlice && c->drag) ? 1 : 0;
            if (c->ov && (strcmp(disp, c->name) != 0 || c->drawnShapeHash != c->shapeHash || c->drawnSlice != wantSlice)) { DestroyWindow(c->ov); c->ov = NULL; }
            if (!c->ov) {
                strncpy_s(c->name, sizeof(c->name), disp, _TRUNCATE);
                c->drawnShapeHash = c->shapeHash;
                c->drawnSlice = wantSlice;
                if (!(c->ov = cursor_window(c->id, disp, c->hasShape ? c->shape : NULL, wantSlice, c->shapeHx))) continue;
                c->lastSx = -99999; c->lastSy = -99999;
            } else {
                COLORREF wantClr = cursor_color(c->id);
                if ((COLORREF)GetWindowLongPtrW(c->ov, GWLP_USERDATA) != wantClr) {
                    SetWindowLongPtrW(c->ov, GWLP_USERDATA, (LONG_PTR)wantClr);
                    InvalidateRect(c->ov, NULL, FALSE);
                }
            }
        }
        int sc = (int)(intptr_t)GetPropW(c->ov, L"sc");
        if (sc <= 0) sc = 100;
        int slicePad = c->drawnSlice ? (6 * sc / 100) : 0;
        int drawX = c->hasShape ? (s.x - (c->shapeHx * sc / 100) - slicePad) : s.x;
        int drawY = c->hasShape ? (s.y - ((c->shapeHy + (c->drawnSlice ? 28 : 0)) * sc / 100)) : s.y;
        if (drawX != c->lastSx || drawY != c->lastSy || !IsWindowVisible(c->ov)) {
            c->lastSx = drawX; c->lastSy = drawY;
            SetWindowPos(c->ov, overlay_z_after(), drawX, drawY, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
    }
    LeaveCriticalSection(&g_netTextLock);
}

// ---- Phase 3: Visual Changes (Ease-out Glow + Ghost removals + Edge Radar) ----
#define GLOW_MS       1600
#define GLOW_GHOST_MS 1000
#define GLOW_TAG_MS   1500
#define GLOW_MAX      256
#define RADAR_MS      3000

typedef struct {
    int pl, ctx, x0, x1, y;
    int kind;          // 0 = added/edited glow, 1 = ghost removal
    COLORREF c;
    DWORD at;
    char by[32];
} Glow;

static Glow      g_glow[GLOW_MAX];
static int       g_nglow = 0;               // guarded by g_netTextLock
static HWND      g_glowWnd[2] = { NULL, NULL };
static HDC       g_glowDC[2] = { NULL, NULL };
static HBITMAP   g_glowBmp[2] = { NULL, NULL };
static uint32_t *g_glowBits[2] = { NULL, NULL };
static int       g_glowW[2] = { 0, 0 }, g_glowH[2] = { 0, 0 };
static char      g_lastFrom[64];            // who sent the op being applied (recv thread)

// Edge Radar state (off-viewport peer edits, clickable to jump)
typedef struct {
    int active;
    int pl, ctx, tick, track;
    int dir;           // 0 = right, 1 = left, 2 = other pattern / top
    char text[96];
    COLORREF c;
    DWORD at;
} RadarState;
static RadarState g_radar = { 0 };
static HWND       g_radarWnd = NULL;
static int        g_radarHover = 0;

// Recv thread: remember the sender of the op that is about to be queued.
static void glow_note_sender(const char *m) {
    const char *f = strstr(m, "\"from\":\"");
    int i = 0;
    if (f) for (f += 8; f[i] && f[i] != '"' && i < (int)sizeof(g_lastFrom) - 1; i++) g_lastFrom[i] = f[i];
    g_lastFrom[i] = 0;
}

static void radar_maybe_record(int pl, int ctx, int x0, int y, const char *who, COLORREF c, int kind) {
    EdGeom g;
    int bar = x0 >= 0 ? (x0 / 384 + 1) : 1;
    int dir = -1;
    char msg[96] = "";
    if (g_visualMode == 2) return;
    if (pl == 0 && ctx != cur_pat()) {
        dir = 2;
        sprintf_s(msg, sizeof(msg), "%s %s no Pat %d", who, kind ? "apagou" : "editou", ctx);
    } else if (ed_geom(pl, &g)) {
        int px0 = (int)(x0 / g.tpp) - g.hs;
        if (px0 < -24) {
            dir = 1;
            sprintf_s(msg, sizeof(msg), "<- %s %s no c. %d", who, kind ? "apagou" : "editou", bar);
        } else if (px0 > g.W + 24) {
            dir = 0;
            sprintf_s(msg, sizeof(msg), "%s %s no c. %d ->", who, kind ? "apagou" : "editou", bar);
        } else if (pl == 1) {
            int top = 0, hh = 0;
            if (trk_rows(g.arr, y, &top, &hh)) {
                int py0 = top - g.vs;
                if (py0 + hh < 0 || py0 > g.H) {
                    dir = 2;
                    sprintf_s(msg, sizeof(msg), "%s %s na Trk %d · c. %d", who, kind ? "apagou" : "editou", y, bar);
                }
            }
        }
    }
    if (dir < 0 || !msg[0]) return;
    EnterCriticalSection(&g_netTextLock);
    g_radar.active = 1;
    g_radar.pl = pl;
    g_radar.ctx = ctx;
    g_radar.tick = x0;
    g_radar.track = pl ? y : 1;
    g_radar.dir = dir;
    strncpy_s(g_radar.text, sizeof(g_radar.text), msg, _TRUNCATE);
    g_radar.c = c;
    g_radar.at = GetTickCount();
    LeaveCriticalSection(&g_netTextLock);
}

static void glow_add_kind(int pl, int ctx, int x0, int x1, int y, const char *from, int kind) {
    DWORD now = GetTickCount();
    int i, k = -1;
    char who[32] = "";
    COLORREF clr = cursor_color(from && from[0] ? from : "?");
    if (from && from[0]) {
        peer_name(from, who, sizeof(who));
        peer_note_activity(from, pl ? "clip" : "notas");
    }
    if (!who[0]) strcpy_s(who, sizeof(who), "Peer");
    EnterCriticalSection(&g_netTextLock);
    for (i = 0; i < g_nglow; i++) {
        DWORD dur = g_glow[i].kind ? GLOW_GHOST_MS : GLOW_MS;
        if (now - g_glow[i].at >= dur) { k = i; break; }
    }
    if (k < 0 && g_nglow < GLOW_MAX) k = g_nglow++;
    if (k >= 0) {
        Glow *g = &g_glow[k];
        g->pl = pl; g->ctx = ctx; g->x0 = x0; g->x1 = x1 > x0 ? x1 : x0 + 1; g->y = y;
        g->kind = kind; g->c = clr; g->at = now;
        strncpy_s(g->by, sizeof(g->by), who, _TRUNCATE);
    }
    LeaveCriticalSection(&g_netTextLock);
    radar_maybe_record(pl, ctx, x0, y, who, clr, kind);
}

static void glow_add(int pl, int ctx, int x0, int x1, int y, const char *from) {
    glow_add_kind(pl, ctx, x0, x1, y, from, 0);
}

// Main thread: highlight added/changed records (glow) AND removed records (ghost outline).
static void glow_changed(int isPat, int idx, unsigned grp, const unsigned char *old, unsigned no, const unsigned char *now, unsigned nn) {
    size_t sz = isPat ? NOTE_SIZE : CLIP_SIZE;
    unsigned i, j;
    // Added / modified records -> ease-out glow
    for (i = 0; i < nn; i++) {
        const unsigned char *r = now + i * sz;
        int seen = 0;
        if (grp_of(r, isPat) != grp) continue;
        for (j = 0; j < no && !seen; j++) seen = rec_cmp(old + j * sz, r, sz) == 0;
        if (seen) continue;
        {
            int pos = *(const int32_t *)r, len = *(const int32_t *)(r + 8);
            if (len <= 0) len = 96;
            if (isPat) glow_add_kind(0, idx, pos, pos + len, *(const uint16_t *)(r + 12), g_lastFrom, 0);
            else glow_add_kind(1, idx, pos, pos + len, 500 - (int)*(const uint16_t *)(r + CLIP_GRP_OFS), g_lastFrom, 0);
        }
    }
    // Removed records -> Ghost effect (dashed outline + shrink + fade in 1000 ms)
    for (i = 0; i < no; i++) {
        const unsigned char *r = old + i * sz;
        int stillThere = 0;
        if (grp_of(r, isPat) != grp) continue;
        {
            int pos = *(const int32_t *)r;
            int yv = isPat ? (int)*(const uint16_t *)(r + 12) : (500 - (int)*(const uint16_t *)(r + CLIP_GRP_OFS));
            for (j = 0; j < nn && !stillThere; j++) {
                const unsigned char *rn = now + j * sz;
                if (rec_cmp(rn, r, sz) == 0) { stillThere = 1; break; }
                int p2 = *(const int32_t *)rn;
                int y2 = isPat ? (int)*(const uint16_t *)(rn + 12) : (500 - (int)*(const uint16_t *)(rn + CLIP_GRP_OFS));
                if (p2 == pos && y2 == yv) { stillThere = 1; break; } // modified in place, not deleted
            }
            if (!stillThere) {
                int len = *(const int32_t *)(r + 8);
                if (len <= 0) len = 96;
                glow_add_kind(isPat ? 0 : 1, idx, pos, pos + len, yv, g_lastFrom, 1);
            }
        }
    }
}

static HWND glow_window(int pl) {
    static int reg = 0;
    if (!reg) {
        WNDCLASSW wc; memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc = DefWindowProcW; wc.hInstance = g_hinst; wc.lpszClassName = L"FlimGlow";
        RegisterClassW(&wc);
        reg = 1;
    }
    if (!g_glowWnd[pl])
        g_glowWnd[pl] = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"FlimGlow", L"",
                                        WS_POPUP, 0, 0, 1, 1, g_mainForm, NULL, g_hinst, NULL);
    return g_glowWnd[pl];
}

// Main thread (net bar timer): persistent 32-bit DIB ease-out glow + dashed ghost removals.
static void glow_paint(int pl, DWORD now) {
    EdGeom g;
    HWND w;
    POINT org = { 0, 0 };
    int i, any = 0, ctx = pl ? cur_arr() : cur_pat();
    if (g_visualMode == 2) {
        if (g_glowWnd[pl] && IsWindowVisible(g_glowWnd[pl])) ShowWindow(g_glowWnd[pl], SW_HIDE);
        return;
    }
    if (!g_glowWnd[pl] && !g_nglow) return;
    EnterCriticalSection(&g_netTextLock);
    for (i = 0; i < g_nglow; i++) {
        DWORD dur = g_glow[i].kind ? GLOW_GHOST_MS : GLOW_MS;
        if (g_glow[i].pl == pl && g_glow[i].ctx == ctx && now - g_glow[i].at < dur) { any = 1; break; }
    }
    LeaveCriticalSection(&g_netTextLock);
    if (!any || !ed_geom(pl, &g) || g_netState != NET_ON || IsIconic(g_mainForm)) {
        if (g_glowWnd[pl] && IsWindowVisible(g_glowWnd[pl])) ShowWindow(g_glowWnd[pl], SW_HIDE);
        return;
    }
    if (!(w = glow_window(pl))) return;
    ClientToScreen(g.h, &org);
    org.x += g.L; org.y += g.T;

    // Persistent DIBSection per editor: reallocate only when grid dimensions change.
    if (!g_glowDC[pl] || !g_glowBmp[pl] || g_glowW[pl] != g.W || g_glowH[pl] != g.H) {
        HDC sdc = GetDC(NULL);
        if (!g_glowDC[pl]) g_glowDC[pl] = CreateCompatibleDC(sdc);
        if (g_glowBmp[pl]) { DeleteObject(g_glowBmp[pl]); g_glowBmp[pl] = NULL; g_glowBits[pl] = NULL; }
        BITMAPINFO bi; memset(&bi, 0, sizeof(bi));
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = g.W;
        bi.bmiHeader.biHeight = -g.H;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        g_glowBmp[pl] = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, (void **)&g_glowBits[pl], NULL, 0);
        ReleaseDC(NULL, sdc);
        g_glowW[pl] = g.W; g_glowH[pl] = g.H;
    }
    if (!g_glowBmp[pl] || !g_glowBits[pl]) return;
    uint32_t *px = g_glowBits[pl];
    memset(px, 0, (size_t)g.W * (size_t)g.H * 4);

    double modeScale = (g_visualMode == 1) ? 0.55 : 1.0;
    EnterCriticalSection(&g_netTextLock);
    for (i = 0; i < g_nglow; i++) {
        Glow *e = &g_glow[i];
        DWORD dur = e->kind ? GLOW_GHOST_MS : GLOW_MS;
        DWORD age = now - e->at;
        int x0, x1, y0, y1, x, y;
        if (e->pl != pl || e->ctx != ctx || age >= dur) continue;
        double t = (double)age / (double)dur;
        double ease = (1.0 - t) * (1.0 - t); // smooth quadratic ease-out
        x0 = (int)(e->x0 / g.tpp) - g.hs; x1 = (int)(e->x1 / g.tpp) - g.hs;
        if (!pl) { y0 = (int)(((double)g.topkey - e->y) * g.keyh) - g.vs; y1 = y0 + g.keyh; }
        else { int top, h; if (!trk_rows(g.arr, e->y, &top, &h)) continue; y0 = top - g.vs; y1 = y0 + h; }
        if (x1 - x0 < 4) x1 = x0 + 4;
        if (e->kind == 1) {
            // Subtle shrink for ghost removals
            int sh = (int)(t * 3.0);
            if (x1 - x0 > sh * 2 + 4) { x0 += sh; x1 -= sh; }
            if (y1 - y0 > sh * 2 + 4) { y0 += sh; y1 -= sh; }
        }
        if (!g_curNoCover) {
            POINT c = { (x0 + x1) / 2 + g.L, (y0 + y1) / 2 + g.T };
            HWND hw;
            ClientToScreen(g.h, &c);
            hw = WindowFromPoint(c);
            if (hw != g.h && !IsChild(g.h, hw) && !wnd_class_is(hw, "FlimFx") && !wnd_class_is(hw, "FlimZoneFill")) continue;
        }
        int cx0 = x0 < 0 ? 0 : x0, cy0 = y0 < 0 ? 0 : y0;
        int cx1 = x1 > g.W ? g.W : x1, cy1 = y1 > g.H ? g.H : y1;
        if (cx1 <= cx0 || cy1 <= cy0) continue;

        int edgeA = (int)((e->kind ? 215.0 : 225.0) * ease * modeScale);
        int fillA = (int)((e->kind ? 16.0 : 48.0) * ease * modeScale);
        if (edgeA > 255) edgeA = 255;
        if (fillA > 255) fillA = 255;
        uint32_t rr = GetRValue(e->c), gg = GetGValue(e->c), bb = GetBValue(e->c);

        for (y = cy0; y < cy1; y++) {
            uint32_t *row = px + (size_t)y * (size_t)g.W;
            int onYEdge = (y <= y0 + 1 || y >= y1 - 2);
            for (x = cx0; x < cx1; x++) {
                int onXEdge = (x <= x0 + 1 || x >= x1 - 2);
                int isEdge = onXEdge || onYEdge;
                int aa;
                if (e->kind == 1) {
                    if (isEdge) {
                        int dash = ((x - x0) + (y - y0)) & 7;
                        aa = (dash < 4) ? edgeA : 0;
                    } else {
                        aa = fillA;
                    }
                } else {
                    aa = isEdge ? edgeA : fillA;
                }
                if (aa <= 0 || (int)(row[x] >> 24) >= aa) continue;
                row[x] = ((uint32_t)aa << 24) | (((rr * (uint32_t)aa) / 255) << 16) |
                         (((gg * (uint32_t)aa) / 255) << 8) | ((bb * (uint32_t)aa) / 255);
            }
        }
    }
    LeaveCriticalSection(&g_netTextLock);
    {
        HGDIOBJ ob = SelectObject(g_glowDC[pl], g_glowBmp[pl]);
        SIZE sz = { g.W, g.H };
        POINT src = { 0, 0 };
        BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        UpdateLayeredWindow(w, NULL, &org, &sz, g_glowDC[pl], &src, 0, &bf, ULW_ALPHA);
        SelectObject(g_glowDC[pl], ob);
        if (!IsWindowVisible(w)) ShowWindow(w, SW_SHOWNOACTIVATE);
        SetWindowPos(w, overlay_z_after(), 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

// ---- Human Param Label Cache (fed by official Python MIDI bridge) ----
#define PLBL_CAP 32
typedef struct { uint32_t id; char name[64]; char val[48]; DWORD at; } ParamLabelEntry;
static ParamLabelEntry g_plbl[PLBL_CAP];
static int g_plblNext = 0;

static void on_bridge_param_label(uint32_t recId, const char *nameUtf8, const char *valUtf8) {
    int i, slot = -1;
    EnterCriticalSection(&g_netTextLock);
    for (i = 0; i < PLBL_CAP; i++) if (g_plbl[i].id == recId && g_plbl[i].at) { slot = i; break; }
    if (slot < 0) { slot = g_plblNext % PLBL_CAP; g_plblNext++; }
    g_plbl[slot].id = recId;
    strncpy_s(g_plbl[slot].name, sizeof(g_plbl[slot].name), nameUtf8 ? nameUtf8 : "", _TRUNCATE);
    strncpy_s(g_plbl[slot].val, sizeof(g_plbl[slot].val), valUtf8 ? valUtf8 : "", _TRUNCATE);
    g_plbl[slot].at = GetTickCount();
    LeaveCriticalSection(&g_netTextLock);
}

static void param_human_label(uint32_t id, uint32_t v, char *out, int cap) {
    out[0] = 0;
    EnterCriticalSection(&g_netTextLock);
    for (int i = 0; i < PLBL_CAP; i++) {
        if (g_plbl[i].id == id && g_plbl[i].at) {
            if (g_plbl[i].name[0] && g_plbl[i].val[0])
                sprintf_s(out, (size_t)cap, "%s \xC2\xB7 %s", g_plbl[i].name, g_plbl[i].val);
            else if (g_plbl[i].name[0])
                strncpy_s(out, (size_t)cap, g_plbl[i].name, _TRUNCATE);
            break;
        }
    }
    LeaveCriticalSection(&g_netTextLock);
    if (out[0]) return;
    if (IS_MUTE_ID(id)) sprintf_s(out, (size_t)cap, "Ins %u %s", (unsigned)(id & 0xFFFFF), v ? "On" : "Mute");
    else if (id == REC_GLOBAL_FIRST + 5) sprintf_s(out, (size_t)cap, "BPM %.1f", (double)v / 1000.0);
    else if (id >= 0x70000000u) {
        uint32_t rel = id - 0x70000000u;
        uint32_t sub = rel & 0x3FFFFFu;
        int tr = (int)(rel >> 22);
        if (sub == 0x1fc0) sprintf_s(out, (size_t)cap, "Ins %d Vol", tr);
        else if (sub == 0x1fc1) sprintf_s(out, (size_t)cap, "Ins %d Pan", tr);
        else if (sub == 0x1fc2) sprintf_s(out, (size_t)cap, "Ins %d Stereo", tr);
        else sprintf_s(out, (size_t)cap, "FX Param #%u", (unsigned)((id & 0xFFFFu) - REC_PLUG_FIRST));
    } else if (id < REC_GLOBAL_FIRST) {
        uint32_t sub = id & 0xFFFFu;
        if (sub == 0) strcpy_s(out, (size_t)cap, "Channel Vol");
        else if (sub == 1) strcpy_s(out, (size_t)cap, "Channel Pan");
        else if (sub == 7) strcpy_s(out, (size_t)cap, v ? "Channel On" : "Channel Mute");
        else if (sub == 8) sprintf_s(out, (size_t)cap, "Route Ins %u", (unsigned)v);
        else sprintf_s(out, (size_t)cap, "Param #%u", (unsigned)(sub - REC_PLUG_FIRST));
    }
}

static void glow_param_ex(uint32_t id, COLORREF c, const char *fromId, const char *labelUtf8);

static void param_pill_record(uint32_t id, uint32_t v, const char *fromId, COLORREF clr) {
    char lbl[96] = "", who[32] = "", full[128] = "";
    if (fromId && fromId[0]) {
        peer_note_activity(fromId, "param");
        peer_name(fromId, who, sizeof(who));
    }
    flim_midi_bridge_request_param_label(id, v);
    param_human_label(id, v, lbl, sizeof(lbl));
    if (who[0] && lbl[0]) sprintf_s(full, sizeof(full), "%s \xC2\xB7 %s", who, lbl);
    else if (lbl[0]) strncpy_s(full, sizeof(full), lbl, _TRUNCATE);
    else strncpy_s(full, sizeof(full), who, _TRUNCATE);
    glow_param_ex(id, clr, fromId, full);
}

// ---- Edge Radar (clickable off-viewport peer edit alert) ----
static LRESULT CALLBACK radar_wnd_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (m == WM_SETCURSOR) { SetCursor(LoadCursor(NULL, IDC_HAND)); return TRUE; }
    if (m == WM_MOUSEMOVE) {
        if (!g_radarHover) {
            TRACKMOUSEEVENT t = { sizeof(t), TME_LEAVE, h, 0 };
            g_radarHover = 1;
            TrackMouseEvent(&t);
            InvalidateRect(h, NULL, FALSE);
        }
        return 0;
    }
    if (m == WM_MOUSELEAVE) {
        g_radarHover = 0;
        InvalidateRect(h, NULL, FALSE);
        return 0;
    }
    if (m == WM_LBUTTONDOWN) {
        RadarState st;
        EnterCriticalSection(&g_netTextLock);
        st = g_radar;
        g_radar.active = 0;
        LeaveCriticalSection(&g_netTextLock);
        ShowWindow(h, SW_HIDE);
        g_radarHover = 0;
        if (st.active) fx_jump_to(st.pl, st.ctx, st.tick, st.track);
        return 0;
    }
    if (m == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        RadarState st;
        EnterCriticalSection(&g_netTextLock);
        st = g_radar;
        LeaveCriticalSection(&g_netTextLock);
        HBRUSH bg = CreateSolidBrush(g_radarHover ? RGB(0x26, 0x2D, 0x35) : RGB(0x1C, 0x21, 0x27));
        HPEN pen = CreatePen(PS_SOLID, 1, st.c);
        HGDIOBJ ob = SelectObject(dc, bg), op = SelectObject(dc, pen);
        RoundRect(dc, 0, 0, rc.right, rc.bottom, 8, 8);
        SelectObject(dc, ob); SelectObject(dc, op);
        DeleteObject(bg); DeleteObject(pen);

        HBRUSH dot = CreateSolidBrush(st.c);
        HPEN dpen = CreatePen(PS_SOLID, 1, st.c);
        ob = SelectObject(dc, dot); op = SelectObject(dc, dpen);
        Ellipse(dc, 9, 10, 17, 18);
        SelectObject(dc, ob); SelectObject(dc, op);
        DeleteObject(dot); DeleteObject(dpen);

        wchar_t wtxt[128];
        MultiByteToWideChar(CP_UTF8, 0, st.text, -1, wtxt, 128);
        HFONT f = CreateFontW(-12, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        HGDIOBJ of = SelectObject(dc, f);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(0xF0, 0xF3, 0xF8));
        RECT tr = { 23, 0, rc.right - 8, rc.bottom };
        DrawTextW(dc, wtxt, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        SelectObject(dc, of); DeleteObject(f);
        EndPaint(h, &ps);
        return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

static void radar_update(DWORD now) {
    RadarState st;
    EnterCriticalSection(&g_netTextLock);
    st = g_radar;
    LeaveCriticalSection(&g_netTextLock);
    if (g_visualMode == 2 || !st.active || now - st.at >= RADAR_MS ||
        g_netState != NET_ON || !g_mainForm || IsIconic(g_mainForm)) {
        if (g_radarWnd && IsWindowVisible(g_radarWnd)) ShowWindow(g_radarWnd, SW_HIDE);
        return;
    }
    static int reg = 0;
    if (!reg) {
        WNDCLASSW wc; memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc = radar_wnd_proc; wc.hInstance = g_hinst; wc.lpszClassName = L"FlimRadar";
        RegisterClassW(&wc);
        reg = 1;
    }
    if (!g_radarWnd) {
        g_radarWnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                     L"FlimRadar", L"", WS_POPUP, 0, 0, 230, 28,
                                     g_mainForm, NULL, g_hinst, NULL);
    }
    if (!g_radarWnd) return;
    int W = 228, H = 28;
    int x = 0, y = 0;
    EdGeom g;
    if (ed_geom(st.pl, &g)) {
        POINT org = { g.L, g.T };
        ClientToScreen(g.h, &org);
        if (st.dir == 1) { x = org.x + 12; y = org.y + 36; }
        else if (st.dir == 0) { x = org.x + g.W - W - 12; y = org.y + 36; }
        else { x = org.x + (g.W - W) / 2; y = org.y + 10; }
    } else {
        RECT fl;
        if (!GetWindowRect(g_mainForm, &fl)) return;
        x = fl.right - W - 18;
        y = fl.top + 88;
    }
    DWORD age = now - st.at;
    int alpha = (g_visualMode == 1) ? 195 : 240;
    if (age > RADAR_MS - 350) alpha = alpha * (int)(RADAR_MS - age) / 350;
    if (alpha < 15) alpha = 15;
    SetLayeredWindowAttributes(g_radarWnd, 0, (BYTE)alpha, LWA_ALPHA);
    SetWindowPos(g_radarWnd, overlay_z_after(), x, y, W, H, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(g_radarWnd, NULL, FALSE);
}

// Knobs & Plugins: colored border + pulsing knob ring anchored at peer click point + human label badge
#define FRAME_MAX   8
#define CHAN_FORM   0xb8          // channel / mixer slot object: its plugin window (TPluginForm)
typedef struct {
    HWND target, ov;
    COLORREF c;
    DWORD at;
    int hasRing, ringX, ringY; // normalized 0..10000 inside target client area
    char label[128];
} FrameGlow;
static FrameGlow g_frame[FRAME_MAX];

static HWND form_hwnd(void *obj) {
    HWND h = NULL;
    if (!obj) return NULL;
    __try {
        char *form = *(char **)((char *)obj + CHAN_FORM);
        if (form) h = (HWND)(uintptr_t)*(uint32_t *)(form + ED_HWND);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return NULL; }
    return h && IsWindow(h) && wnd_class_is(h, "TPluginForm") && IsWindowVisible(h) ? h : NULL;
}
static BOOL CALLBACK find_form_cb(HWND h, LPARAM lp) {
    void **a = (void **)lp;
    if (IsWindowVisible(h) && wnd_class_is(h, (const char *)a[0])) { a[1] = h; return FALSE; }
    return TRUE;
}
static BOOL CALLBACK find_form_top_cb(HWND h, LPARAM lp) {
    void **a = (void **)lp;
    DWORD pid = 0;
    if (!IsWindowVisible(h) || IsIconic(h)) return TRUE;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId()) return TRUE;
    if (wnd_class_is(h, (const char *)a[0])) { a[1] = h; return FALSE; }
    return TRUE;
}
static HWND find_form(const char *cls) {
    void *a[2];
    a[0] = (void *)cls; a[1] = NULL;
    if (g_mainForm) EnumChildWindows(g_mainForm, find_form_cb, (LPARAM)a);
    if (!a[1]) EnumWindows(find_form_top_cb, (LPARAM)a);
    return (HWND)a[1];
}

static void glow_param_ex(uint32_t id, COLORREF c, const char *fromId, const char *labelUtf8) {
    HWND h = NULL;
    int i, k = -1;
    DWORD now = GetTickCount();
    int ringOn = 0, rx = 0, ry = 0;
    if (g_visualMode == 2) return;
    if (id >= 0x40000000u && id < 0x70000000u) return; // global tempo/pitch
    if (IS_MUTE_ID(id)) {
        h = find_form("TFXForm");
    } else if (id < 0x40000000u) {
        int ch = (int)(id >> 16);
        if (!g_bridgeOnlyMode) h = form_hwnd(chan_obj(ch));
        if (!h && (id & 0xFFFF) < REC_PLUG_FIRST) {
            h = find_form("TStepSeqForm");
        }
    } else {
        int un, t, sl;
        if (!g_bridgeOnlyMode && unit_of_id(id, &un, &t, &sl)) h = form_hwnd(fx_obj(t, sl));
        if (!h) {
            h = find_form("TFXForm");
        }
    }
    // Check if peer has an active cursor/click anchor inside a plugin or mixer window
    if (fromId && fromId[0]) {
        EnterCriticalSection(&g_netTextLock);
        for (i = 0; i < g_ncur; i++) {
            if (strcmp(g_cur[i].id, fromId) == 0 && (now - g_cur[i].at) < 2500) {
                int isPg = (g_cur[i].w[0] == 'p' && g_cur[i].w[1] == 'g');
                int isMx = (g_cur[i].w[0] == 'm' && g_cur[i].w[1] == 'x');
                if (isPg && (!h || !wnd_class_is(h, "TPluginForm"))) {
                    HWND pf = find_plugin_form_by_hash(g_cur[i].p);
                    if (pf) h = pf;
                }
                if ((isPg && h && wnd_class_is(h, "TPluginForm")) || (isMx && h && wnd_class_is(h, "TFXForm"))) {
                    ringOn = 1;
                    rx = g_cur[i].hasAnchor ? g_cur[i].anchorX : g_cur[i].x;
                    ry = g_cur[i].hasAnchor ? g_cur[i].anchorY : g_cur[i].y;
                }
                break;
            }
        }
        LeaveCriticalSection(&g_netTextLock);
    }
    if (!h) return;
    for (i = 0; i < FRAME_MAX; i++) if (g_frame[i].target == h) { k = i; break; }
    if (k < 0) for (i = 0; i < FRAME_MAX; i++) if (!g_frame[i].target || now - g_frame[i].at >= GLOW_MS) { k = i; break; }
    if (k < 0) return;
    g_frame[k].target = h;
    g_frame[k].c = c;
    g_frame[k].at = now;
    if (ringOn) { g_frame[k].hasRing = 1; g_frame[k].ringX = rx; g_frame[k].ringY = ry; }
    if (labelUtf8 && labelUtf8[0]) strncpy_s(g_frame[k].label, sizeof(g_frame[k].label), labelUtf8, _TRUNCATE);
}

static void glow_param(uint32_t id, COLORREF c) {
    glow_param_ex(id, c, NULL, NULL);
}

static void frame_paint(FrameGlow *f, DWORD now) {
    RECT r, o;
    POINT org;
    SIZE sz;
    uint32_t *px;
    BITMAPINFO bi;
    HBITMAP bmp;
    HDC sdc, mdc;
    HWND above, lvl;
    int W, H, x, y, a;
    if (!f->target) return;
    if (g_visualMode == 2 || now - f->at >= GLOW_MS || !IsWindow(f->target) || !IsWindowVisible(f->target) ||
        g_netState != NET_ON || IsIconic(g_mainForm) || !GetWindowRect(f->target, &r)) {
        if (f->ov && IsWindowVisible(f->ov)) ShowWindow(f->ov, SW_HIDE);
        if (now - f->at >= GLOW_MS) f->target = NULL;
        return;
    }
    W = r.right - r.left; H = r.bottom - r.top;
    if (W <= 0 || H <= 0) return;
    if (!g_curNoCover) {
        POINT c = { (r.left + r.right) / 2, r.top + 8 };
        DWORD pid = 0;
        GetWindowThreadProcessId(WindowFromPoint(c), &pid);
        if (pid != GetCurrentProcessId()) { if (f->ov && IsWindowVisible(f->ov)) ShowWindow(f->ov, SW_HIDE); return; }
    }
    if (!f->ov) {
        glow_window(0);
        f->ov = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"FlimGlow", L"",
                                WS_POPUP, 0, 0, 1, 1, g_mainForm, NULL, g_hinst, NULL);
        if (!f->ov) return;
    }
    {
        double t = (double)(now - f->at) / (double)GLOW_MS;
        double ease = (1.0 - t) * (1.0 - t);
        a = (int)((g_visualMode == 1 ? 85.0 : 140.0) * ease);
    }
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader); bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    sdc = GetDC(NULL);
    mdc = CreateCompatibleDC(sdc);
    bmp = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0);
    if (!bmp) { DeleteDC(mdc); ReleaseDC(NULL, sdc); return; }
    memset(px, 0, (size_t)W * (size_t)H * 4);
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            int edge = x < 3 || y < 3 || x >= W - 3 || y >= H - 3;
            if (!edge) continue;
            int aa = a > 255 ? 255 : a;
            px[(size_t)y * W + x] = ((uint32_t)aa << 24) | ((uint32_t)(GetRValue(f->c) * aa / 255) << 16) |
                                    ((uint32_t)(GetGValue(f->c) * aa / 255) << 8) | (uint32_t)(GetBValue(f->c) * aa / 255);
        }
    // Pulsing concentric knob ring locked at peer's click/drag point inside plugin or mixer
    if (f->hasRing && g_visualMode != 2) {
        RECT crc;
        if (GetClientRect(f->target, &crc) && crc.right > 0 && crc.bottom > 0) {
            POINT kp = { (int)(((long long)f->ringX * crc.right) / 10000),
                         (int)(((long long)f->ringY * crc.bottom) / 10000) };
            ClientToScreen(f->target, &kp);
            int cx = kp.x - r.left, cy = kp.y - r.top;
            double t = (double)(now - f->at) / (double)GLOW_MS;
            double ease = (1.0 - t) * (1.0 - t);
            double ringR1 = 15.0 + 9.0 * t;
            double ringR2 = 9.0 + 3.0 * sin(t * 9.42);
            int x0 = cx - 28, x1 = cx + 28, y0 = cy - 28, y1 = cy + 28;
            if (x0 < 3) x0 = 3; if (y0 < 3) y0 = 3;
            if (x1 > W - 4) x1 = W - 4; if (y1 > H - 4) y1 = H - 4;
            for (y = y0; y <= y1; y++) {
                for (x = x0; x <= x1; x++) {
                    double d = sqrt((double)((x - cx) * (x - cx) + (y - cy) * (y - cy)));
                    int aa = 0;
                    if (fabs(d - ringR1) <= 1.8) aa = (int)(175.0 * ease);
                    else if (fabs(d - ringR2) <= 1.5) aa = (int)(220.0 * ease);
                    if (aa > 0) {
                        if (aa > 255) aa = 255;
                        px[(size_t)y * W + x] = ((uint32_t)aa << 24) | ((uint32_t)(GetRValue(f->c) * aa / 255) << 16) |
                                                ((uint32_t)(GetGValue(f->c) * aa / 255) << 8) | (uint32_t)(GetBValue(f->c) * aa / 255);
                    }
                }
            }
        }
    }
    for (lvl = f->target; lvl && lvl != GetDesktopWindow(); lvl = GetAncestor(lvl, GA_PARENT))
        for (above = GetWindow(lvl, GW_HWNDPREV); above; above = GetWindow(above, GW_HWNDPREV)) {
            RECT ar;
            int x0, y0, x1, y1;
            if (!IsWindowVisible(above) || (GetWindowLongW(above, GWL_EXSTYLE) & WS_EX_TRANSPARENT) ||
                !GetWindowRect(above, &ar) || !IntersectRect(&o, &ar, &r)) continue;
            x0 = o.left - r.left; x1 = o.right - r.left; y0 = o.top - r.top; y1 = o.bottom - r.top;
            for (y = y0; y < y1; y++) memset(&px[(size_t)y * W + x0], 0, (size_t)(x1 - x0) * 4);
        }
    {
        HGDIOBJ ob = SelectObject(mdc, bmp);
        // Subtle top-right human label badge inside the frame (e.g. "Mateus · Cutoff · 1.2 kHz")
        if (f->label[0] && W > 140 && H > 40) {
            wchar_t wlbl[128];
            MultiByteToWideChar(CP_UTF8, 0, f->label, -1, wlbl, 128);
            HFONT hf = CreateFontW(-12, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                                   CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
            HGDIOBJ of = SelectObject(mdc, hf);
            SIZE ts = { 0, 0 };
            GetTextExtentPoint32W(mdc, wlbl, (int)wcslen(wlbl), &ts);
            int bw = ts.cx + 18;
            if (bw > W - 20) bw = W - 20;
            int bx = (W - bw) / 2, by = 6, bh = 22;
            if (bx >= 6 && bw > 24) {
                for (y = by; y < by + bh && y < H; y++) {
                    for (x = bx; x < bx + bw && x < W; x++) {
                        int bdr = (x == bx || y == by || x == bx + bw - 1 || y == by + bh - 1);
                        int aa = bdr ? 235 : 210;
                        COLORREF bc = bdr ? f->c : RGB(0x16, 0x1A, 0x20);
                        px[(size_t)y * W + x] = ((uint32_t)aa << 24) | ((uint32_t)(GetRValue(bc) * aa / 255) << 16) |
                                                ((uint32_t)(GetGValue(bc) * aa / 255) << 8) | (uint32_t)(GetBValue(bc) * aa / 255);
                    }
                }
                SetBkMode(mdc, TRANSPARENT);
                SetTextColor(mdc, RGB(0xF2, 0xF5, 0xFA));
                RECT tr = { bx + 8, by, bx + bw - 6, by + bh };
                DrawTextW(mdc, wlbl, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                // Fix GDI zeroed alpha on text pixels inside the badge
                for (y = by + 1; y < by + bh - 1 && y < H; y++) {
                    for (x = bx + 1; x < bx + bw - 1 && x < W; x++) {
                        uint32_t p = px[(size_t)y * W + x];
                        if ((p >> 24) == 0 && (p & 0xFFFFFFu) != 0) px[(size_t)y * W + x] = 0xFF000000u | p;
                    }
                }
            }
            SelectObject(mdc, of);
            DeleteObject(hf);
        }
        POINT src = { 0, 0 };
        BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        org.x = r.left; org.y = r.top; sz.cx = W; sz.cy = H;
        UpdateLayeredWindow(f->ov, sdc, &org, &sz, mdc, &src, 0, &bf, ULW_ALPHA);
        SelectObject(mdc, ob);
        if (!IsWindowVisible(f->ov)) ShowWindow(f->ov, SW_SHOWNOACTIVATE);
        SetWindowPos(f->ov, overlay_z_after(), 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    DeleteObject(bmp);
    DeleteDC(mdc);
    ReleaseDC(NULL, sdc);
}

static void glow_update(void) {
    DWORD now = GetTickCount();
    int i;
    glow_paint(0, now);
    glow_paint(1, now);
    radar_update(now);
    for (i = 0; i < FRAME_MAX; i++) frame_paint(&g_frame[i], now);
}

// ---------------- Phase 3 Step 3/4: Visual Ping, Cursor Chat, Sticky Notes & U7 Claim ----------------
#define FX_PING_MAX   16
#define FX_PING_MS    2500
#define FX_CCHAT_MAX  (FOCUS_MAX + 1)
#define FX_CCHAT_MS   5500

typedef struct {
    int pl, ctx, x, y;
    DWORD dur;
    COLORREF c;
    DWORD at;
    char by[32];
} FxPing;

typedef struct {
    char id[64];
    char by[32];
    char text[96];
    COLORREF c;
    DWORD at;
} FxCursorChat;

static FxPing       g_fxPings[FX_PING_MAX];
static int          g_nFxPings = 0;
static FxCursorChat g_fxCChats[FX_CCHAT_MAX];
static int          g_nFxCChats = 0;
static HWND         g_fxWnd[2] = { NULL, NULL };
static HDC          g_fxMemDC[2] = { NULL, NULL };
static HBITMAP      g_fxMemBmp[2] = { NULL, NULL };
static int          g_fxMemW[2] = { 0, 0 }, g_fxMemH[2] = { 0, 0 };

// Quick floating popups (non-modal, zero ImGui re-entrancy)
static HWND         g_qchatWnd = NULL, g_qchatEdit = NULL;
static WNDPROC      g_qchatOrigEditProc = NULL;
static HFONT        g_qchatFont = NULL;
static HBRUSH       g_qchatBgBrush = NULL;
static int          g_qchatMode = 0; // 0 = Cursor Chat, 1 = Sticky Note
static int          g_notePl = 0, g_noteCtx = 0, g_noteX = 0, g_noteY = 0;
static HFONT        g_fxNoteFont = NULL;

// Clickable "x" micro-button over hovered Sticky Note (keeps rest of grid 100% click-through)
static HWND         g_noteDelWnd = NULL;
static int          g_noteDelId = -1;
static int          g_noteDelHover = 0;
static int          g_noteHoverId[2] = { -1, -1 };
static RECT         g_noteTipRc[2] = { {0,0,0,0}, {0,0,0,0} };
static int          g_noteDelWantId[2] = { -1, -1 };
static RECT         g_noteDelWantRc[2] = { {0,0,0,0}, {0,0,0,0} };

// Phase 2: Unified Locked Zones overlay state (click-through + clickable [x] micro-button)
static HWND         g_zoneDelWnd = NULL;
static int          g_zoneDelId = -1;
static int          g_zoneDelHover = 0;
static int          g_zoneDelWantId[2] = { -1, -1 };
static RECT         g_zoneDelWantRc[2] = { {0,0,0,0}, {0,0,0,0} };
static HWND         g_zoneFillWnd = NULL;
static HDC          g_zoneFillDC = NULL;
static HBITMAP      g_zoneFillBmp = NULL;
static uint32_t    *g_zoneFillBits = NULL;
static int          g_zoneFillW = 0, g_zoneFillH = 0;

// Phase 5: Per-pixel alpha anti-aliased layer for Pins (Sticky Notes) & Ping
static HWND         g_ppWnd[2] = { NULL, NULL };
static HDC          g_ppDC[2] = { NULL, NULL };
static HBITMAP      g_ppBmp[2] = { NULL, NULL };
static uint32_t    *g_ppBits[2] = { NULL, NULL };
static int          g_ppW[2] = { 0, 0 }, g_ppH[2] = { 0, 0 };
static HFONT        g_ppMetaFont = NULL;
static HFONT        g_ppBodyFont = NULL;
static volatile LONG g_zoneFlashId = 0;
static volatile DWORD g_zoneFlashUntil = 0;

typedef struct {
    int active;
    int dragging;
    int isRuler;     // 1 = started on Playlist ruler (pl_range), 0 = grid (pl_rect)
    int arr;
    POINT startPt;
    int startTick;
    int curTick;
    int startTrack;
    int curTrack;
} ZoneDragState;
static ZoneDragState g_zoneDrag = { 0 };

static int fx_jstr(const char *m, const char *key, char *out, int cap) {
    char pat[64];
    const char *p;
    int o = 0;
    out[0] = 0;
    sprintf_s(pat, sizeof(pat), "\"%s\":\"", key);
    p = strstr(m, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p && *p != '"' && o < cap - 1) {
        if (*p == '\\' && p[1]) p++;
        out[o++] = *p++;
    }
    out[o] = 0;
    return 1;
}

static COLORREF fx_parse_hex(const char *hex, COLORREF fallback) {
    const char *s = hex;
    char *end = NULL;
    unsigned long v;
    if (!s || !s[0]) return fallback;
    if (*s == '#') s++;
    if (strlen(s) != 6) return fallback;
    v = strtoul(s, &end, 16);
    if (!end || *end != 0) return fallback;
    return RGB((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF);
}

static void fx_add_ping(int pl, int ctx, int x, int y, const char *by, COLORREF c) {
    DWORD now = GetTickCount();
    int i, k = -1;
    EnterCriticalSection(&g_netTextLock);
    for (i = 0; i < g_nFxPings; i++) if (now - g_fxPings[i].at >= g_fxPings[i].dur) { k = i; break; }
    if (k < 0 && g_nFxPings < FX_PING_MAX) k = g_nFxPings++;
    if (k < 0) k = 0;
    g_fxPings[k].pl = pl;
    g_fxPings[k].ctx = ctx;
    g_fxPings[k].x = x;
    g_fxPings[k].y = y;
    g_fxPings[k].dur = FX_PING_MS;
    g_fxPings[k].c = c;
    g_fxPings[k].at = now;
    strncpy_s(g_fxPings[k].by, sizeof(g_fxPings[k].by), by && by[0] ? by : "?", _TRUNCATE);
    LeaveCriticalSection(&g_netTextLock);
}

static void fx_set_cursor_chat(const char *id, const char *by, COLORREF c, const char *text) {
    DWORD now = GetTickCount();
    int i, k = -1;
    if (!id || !id[0] || !text || !text[0]) return;
    EnterCriticalSection(&g_netTextLock);
    for (i = 0; i < g_nFxCChats; i++) if (strcmp(g_fxCChats[i].id, id) == 0) { k = i; break; }
    if (k < 0) {
        for (i = 0; i < g_nFxCChats; i++) if (now - g_fxCChats[i].at >= FX_CCHAT_MS) { k = i; break; }
        if (k < 0 && g_nFxCChats < FX_CCHAT_MAX) k = g_nFxCChats++;
        if (k < 0) k = 0;
    }
    strncpy_s(g_fxCChats[k].id, sizeof(g_fxCChats[k].id), id, _TRUNCATE);
    strncpy_s(g_fxCChats[k].by, sizeof(g_fxCChats[k].by), by && by[0] ? by : "?", _TRUNCATE);
    strncpy_s(g_fxCChats[k].text, sizeof(g_fxCChats[k].text), text, _TRUNCATE);
    g_fxCChats[k].c = c;
    g_fxCChats[k].at = now;
    LeaveCriticalSection(&g_netTextLock);
}

static void on_coop_fx(const char *m) {
    char kind[24], fromId[64], by[32], col[16], w[8], txt[96];
    COLORREF clr;
    if (!fx_jstr(m, "kind", kind, sizeof(kind))) return;
    fx_jstr(m, "fromId", fromId, sizeof(fromId));
    fx_jstr(m, "by", by, sizeof(by));
    fx_jstr(m, "color", col, sizeof(col));
    clr = fx_parse_hex(col, cursor_color(fromId[0] ? fromId : by));
    if (strcmp(kind, "ping") == 0) {
        int p = 0, x = 0, y = 0;
        if (fx_jstr(m, "w", w, sizeof(w)) && int_after(m, NULL, "\"p\":", &p) &&
            int_after(m, NULL, "\"x\":", &x) && int_after(m, NULL, "\"y\":", &y)) {
            fx_add_ping(w[0] == 'p' && w[1] == 'l' ? 1 : 0, p, x, y, by, clr);
        }
    } else if (strcmp(kind, "cursor_chat") == 0) {
        if (fx_jstr(m, "text", txt, sizeof(txt)) && txt[0]) {
            fx_set_cursor_chat(fromId[0] ? fromId : by, by, clr, txt);
        }
    } else if (strcmp(kind, "zone_request") == 0) {
        int zid = 0;
        if (int_after(m, NULL, "\"zoneId\":", &zid) && zid > 0) {
            InterlockedExchange(&g_zoneFlashId, zid);
            g_zoneFlashUntil = GetTickCount() + 1800;
        }
        char reqBody[192] = "";
        if (fx_jstr(m, "text", txt, sizeof(txt)) && txt[0]) {
            strncpy_s(reqBody, sizeof(reqBody), txt, _TRUNCATE);
        } else if (by[0]) {
            sprintf_s(reqBody, sizeof(reqBody), "%s pediu acesso a sua zona travada", by);
        }
        if (reqBody[0]) fl_hint(reqBody);
        if (g_imguiReady && zid > 0) {
            flim_imgui_open_popup(FLIM_POP_ACCESS_REQ, "Pedido de Acesso", reqBody, fromId, zid);
        }
    } else if (strcmp(kind, "zone_denied") == 0) {
        if (fx_jstr(m, "text", txt, sizeof(txt)) && txt[0]) fl_hint(txt);
    } else if (strcmp(kind, "transport") == 0) {
        if (g_syncPlayEnabled && g_mainForm) {
            int wantPlay = strstr(m, "\"playing\":true") != NULL ? 1 : 0;
            int wantMode = -1, wantPos = -1;
            const char *mend = m + strlen(m);
            int_after(m, mend, "\"mode\":", &wantMode);
            int_after(m, mend, "\"pos\":", &wantPos);
            g_syncPlaySuppressUntil = GetTickCount() + 550;
            InterlockedExchange(&g_syncPlayLocalState, wantPlay);
            if (flim_midi_bridge_is_ready()) {
                flim_midi_bridge_apply_transport(wantPlay, wantMode, wantPos);
                logmsg("MIDI_BRIDGE: RX transport playing=%d mode=%d pos=%d", wantPlay, wantMode, wantPos);
            } else {
                PostMessageW(g_mainForm, WM_KEYDOWN, VK_SPACE, 0x00390001);
                PostMessageW(g_mainForm, WM_KEYUP, VK_SPACE, (LPARAM)0xC0390001u);
            }
            {
                char hb[96];
                sprintf_s(hb, sizeof(hb), "Sync Play: %s deu %s", by[0] ? by : "Peer", wantPlay ? "Play" : "Pause");
                fl_hint(hb);
            }
        }
    }
}

static HWND g_followBorderWnd = NULL;

static void fx_hide_all_windows(void) {
    if (g_noteDelWnd && IsWindowVisible(g_noteDelWnd)) ShowWindow(g_noteDelWnd, SW_HIDE);
    if (g_zoneDelWnd && IsWindowVisible(g_zoneDelWnd)) ShowWindow(g_zoneDelWnd, SW_HIDE);
    if (g_zoneFillWnd && IsWindowVisible(g_zoneFillWnd)) ShowWindow(g_zoneFillWnd, SW_HIDE);
    if (g_ppWnd[0] && IsWindowVisible(g_ppWnd[0])) ShowWindow(g_ppWnd[0], SW_HIDE);
    if (g_ppWnd[1] && IsWindowVisible(g_ppWnd[1])) ShowWindow(g_ppWnd[1], SW_HIDE);
    if (g_radarWnd && IsWindowVisible(g_radarWnd)) ShowWindow(g_radarWnd, SW_HIDE);
    if (g_followBorderWnd && IsWindowVisible(g_followBorderWnd)) ShowWindow(g_followBorderWnd, SW_HIDE);
}

static void fx_reset(void) {
    EnterCriticalSection(&g_netTextLock);
    g_nFxPings = 0;
    g_nFxCChats = 0;
    g_localMissingVsts[0] = 0;
    g_vstBannerDismissed = 0;
    g_radar.active = 0;
    g_followPeerId[0] = 0;
    LeaveCriticalSection(&g_netTextLock);
    g_noteHoverId[0] = g_noteHoverId[1] = -1;
    g_noteDelWantId[0] = g_noteDelWantId[1] = -1;
    g_noteDelId = -1;
    g_zoneDelWantId[0] = g_zoneDelWantId[1] = -1;
    g_zoneDelId = -1;
    g_zoneDelHover = 0;
    memset(&g_zoneDrag, 0, sizeof(g_zoneDrag));
    InterlockedExchange(&g_zoneFlashId, 0);
    g_zoneFlashUntil = 0;
    // Never call ShowWindow synchronously from netThread (risks AB-BA deadlock with main thread).
    if (!g_mainWnd || GetWindowThreadProcessId(g_mainWnd, NULL) == GetCurrentThreadId())
        fx_hide_all_windows();
    else
        InterlockedExchange(&g_fxHidePending, 1);
}

static void fx_cleanup_windows(void) {
    int i;
    if (g_qchatWnd) { DestroyWindow(g_qchatWnd); g_qchatWnd = NULL; }
    if (g_noteDelWnd) { DestroyWindow(g_noteDelWnd); g_noteDelWnd = NULL; }
    if (g_zoneDelWnd) { DestroyWindow(g_zoneDelWnd); g_zoneDelWnd = NULL; }
    if (g_zoneFillWnd) { DestroyWindow(g_zoneFillWnd); g_zoneFillWnd = NULL; }
    if (g_zoneFillBmp) { DeleteObject(g_zoneFillBmp); g_zoneFillBmp = NULL; g_zoneFillBits = NULL; }
    if (g_zoneFillDC) { DeleteDC(g_zoneFillDC); g_zoneFillDC = NULL; }
    g_zoneFillW = g_zoneFillH = 0;
    if (g_radarWnd) { DestroyWindow(g_radarWnd); g_radarWnd = NULL; }
    if (g_followBorderWnd) { DestroyWindow(g_followBorderWnd); g_followBorderWnd = NULL; }
    for (i = 0; i < FRAME_MAX; i++) {
        if (g_frame[i].ov) { DestroyWindow(g_frame[i].ov); g_frame[i].ov = NULL; }
    }
    for (i = 0; i < g_ncur; i++) {
        if (g_cur[i].ov) { DestroyWindow(g_cur[i].ov); g_cur[i].ov = NULL; }
    }
    for (i = 0; i < 2; i++) {
        if (g_glowWnd[i]) { DestroyWindow(g_glowWnd[i]); g_glowWnd[i] = NULL; }
        if (g_glowBmp[i]) { DeleteObject(g_glowBmp[i]); g_glowBmp[i] = NULL; g_glowBits[i] = NULL; }
        if (g_glowDC[i]) { DeleteDC(g_glowDC[i]); g_glowDC[i] = NULL; }
        g_glowW[i] = g_glowH[i] = 0;
        if (g_fxWnd[i]) { DestroyWindow(g_fxWnd[i]); g_fxWnd[i] = NULL; }
        if (g_fxMemBmp[i]) { DeleteObject(g_fxMemBmp[i]); g_fxMemBmp[i] = NULL; }
        if (g_fxMemDC[i]) { DeleteDC(g_fxMemDC[i]); g_fxMemDC[i] = NULL; }
        g_fxMemW[i] = g_fxMemH[i] = 0;
        if (g_ppWnd[i]) { DestroyWindow(g_ppWnd[i]); g_ppWnd[i] = NULL; }
        if (g_ppBmp[i]) { DeleteObject(g_ppBmp[i]); g_ppBmp[i] = NULL; g_ppBits[i] = NULL; }
        if (g_ppDC[i]) { DeleteDC(g_ppDC[i]); g_ppDC[i] = NULL; }
        g_ppW[i] = g_ppH[i] = 0;
    }
    if (g_qchatFont) { DeleteObject(g_qchatFont); g_qchatFont = NULL; }
    if (g_qchatBgBrush) { DeleteObject(g_qchatBgBrush); g_qchatBgBrush = NULL; }
    if (g_fxNoteFont) { DeleteObject(g_fxNoteFont); g_fxNoteFont = NULL; }
    if (g_ppMetaFont) { DeleteObject(g_ppMetaFont); g_ppMetaFont = NULL; }
    if (g_ppBodyFont) { DeleteObject(g_ppBodyFont); g_ppBodyFont = NULL; }
}

static void fx_clamp_popup(int *x, int *y, int w, int h) {
    RECT fl;
    if (g_mainForm && GetWindowRect(g_mainForm, &fl)) {
        if (*x + w > fl.right - 8) *x = fl.right - w - 8;
        if (*y + h > fl.bottom - 8) *y = fl.bottom - h - 8;
        if (*x < fl.left + 8) *x = fl.left + 8;
        if (*y < fl.top + 8) *y = fl.top + 8;
    }
}

static void fx_trigger_ping(void) {
    POINT pt;
    int pl, ctx = 0, x = 0, y = 0;
    char msg[256];
    if (g_netState != NET_ON || !GetCursorPos(&pt)) return;
    for (pl = 0; pl < 2; pl++) {
        if (cur_from_screen(pl, pt, &ctx, &x, &y)) {
            fx_add_ping(pl, ctx, x, y, g_myName, g_myColorRgb);
            sprintf_s(msg, sizeof(msg),
                      "{\"t\":\"coop\",\"action\":\"fx.ping\",\"data\":{\"w\":\"%s\",\"p\":%d,\"x\":%d,\"y\":%d}}",
                      pl ? "pl" : "pr", ctx, x, y);
            ws_send(msg);
            return;
        }
    }
}

static int pl_point_info(POINT s, int *isRuler, int *arr, int *tick, int *track) {
    EdGeom g;
    HWND hw = WindowFromPoint(s);
    int t, top, hh, yy;
    if (!ed_geom(1, &g) || (hw != g.h && !IsChild(g.h, hw) && !wnd_class_is(hw, "FlimFx"))) return 0;
    ScreenToClient(g.h, &s);
    if (s.x < g.L || s.x >= g.L + g.W) return 0;
    *arr = cur_arr();
    *tick = (int)((s.x - g.L + g.hs) * g.tpp);
    if (*tick < 0) *tick = 0;
    if (s.y >= g.T - 36 && s.y < g.T) {
        *isRuler = 1;
        *track = 1;
        return 1;
    }
    if (s.y < g.T || s.y >= g.T + g.H) return 0;
    *isRuler = 0;
    yy = (s.y - g.T) + g.vs;
    *track = 1;
    for (t = 1; t <= PL_TRK_MAX && trk_rows(g.arr, t, &top, &hh); t++) {
        if (hh > 0 && yy >= top && yy < top + hh) { *track = t; break; }
    }
    return 1;
}

static void fx_poll_ctrl_alt_mouse(int dPing, int prevPing) {
    POINT pt;
    if (!GetCursorPos(&pt)) return;
    if (dPing && !prevPing) {
        int isRuler = 0, arr = 0, tick = 0, track = 1;
        memset(&g_zoneDrag, 0, sizeof(g_zoneDrag));
        if (pl_point_info(pt, &isRuler, &arr, &tick, &track)) {
            g_zoneDrag.active = 1;
            g_zoneDrag.dragging = 0;
            g_zoneDrag.isRuler = isRuler;
            g_zoneDrag.arr = arr;
            g_zoneDrag.startPt = pt;
            g_zoneDrag.startTick = tick;
            g_zoneDrag.curTick = tick;
            g_zoneDrag.startTrack = track;
            g_zoneDrag.curTrack = track;
        } else {
            fx_trigger_ping();
        }
    } else if (dPing && g_zoneDrag.active) {
        int dx = pt.x - g_zoneDrag.startPt.x;
        int dy = pt.y - g_zoneDrag.startPt.y;
        if (!g_zoneDrag.dragging && (dx * dx + dy * dy) >= 64) {
            g_zoneDrag.dragging = 1;
        }
        if (g_zoneDrag.dragging) {
            EdGeom g;
            if (ed_geom(1, &g)) {
                POINT c = pt;
                int t, top, hh, yy;
                ScreenToClient(g.h, &c);
                int tk = (int)((c.x - g.L + g.hs) * g.tpp);
                if (tk < 0) tk = 0;
                g_zoneDrag.curTick = tk;
                yy = (c.y - g.T) + g.vs;
                if (yy < 0) yy = 0;
                for (t = 1; t <= PL_TRK_MAX && trk_rows(g.arr, t, &top, &hh); t++) {
                    if (hh > 0 && yy >= top && yy < top + hh) { g_zoneDrag.curTrack = t; break; }
                }
            }
        }
    } else if (!dPing && prevPing && g_zoneDrag.active) {
        if (g_zoneDrag.dragging) {
            int t0 = g_zoneDrag.startTick < g_zoneDrag.curTick ? g_zoneDrag.startTick : g_zoneDrag.curTick;
            int t1 = g_zoneDrag.startTick > g_zoneDrag.curTick ? g_zoneDrag.startTick : g_zoneDrag.curTick;
            int b0 = (t0 / 384) * 384;
            int b1 = ((t1 + 383) / 384) * 384;
            if (b1 <= b0) b1 = b0 + 384;
            char msg[256];
            if (g_zoneDrag.isRuler) {
                sprintf_s(msg, sizeof(msg),
                          "{\"t\":\"coop\",\"action\":\"zone.create\",\"data\":{\"scope\":\"pl_range\",\"arr\":%d,\"barStart\":%d,\"barEnd\":%d}}",
                          g_zoneDrag.arr, b0, b1);
            } else {
                int tr0 = g_zoneDrag.startTrack < g_zoneDrag.curTrack ? g_zoneDrag.startTrack : g_zoneDrag.curTrack;
                int tr1 = g_zoneDrag.startTrack > g_zoneDrag.curTrack ? g_zoneDrag.startTrack : g_zoneDrag.curTrack;
                if (tr0 < 1) tr0 = 1;
                if (tr1 < tr0) tr1 = tr0;
                sprintf_s(msg, sizeof(msg),
                          "{\"t\":\"coop\",\"action\":\"zone.create\",\"data\":{\"scope\":\"pl_rect\",\"arr\":%d,\"barStart\":%d,\"barEnd\":%d,\"trackStart\":%d,\"trackEnd\":%d}}",
                          g_zoneDrag.arr, b0, b1, tr0, tr1);
            }
            ws_send(msg);
        } else {
            fx_trigger_ping();
        }
        memset(&g_zoneDrag, 0, sizeof(g_zoneDrag));
    }
}

static void fx_zone_jump(int scope, int arr, int pat, int barStart, int trackStart) {
    (void)arr;
    if (scope == FLIM_ZONE_PAT) {
        char hb[64];
        if (pat >= 1) flim_midi_bridge_jump_pattern(pat);
        sprintf_s(hb, sizeof(hb), "Zona travada no Pattern %d", pat);
        fl_hint(hb);
        return;
    }
    EdGeom g;
    if (!ed_geom(1, &g)) {
        fl_hint("Abra a Playlist para navegar ate a zona");
        return;
    }
    __try {
        char *form = **(char ***)(g_flBase + (PLFORM_VA - IMG_BASE));
        char *grid = form ? *(char **)(form + PL_GRID) : NULL;
        if (form && grid && g.tpp > 0) {
            int hs = (int)(barStart / g.tpp) - 48;
            if (hs < 0) hs = 0;
            *(int *)(form + ED_HSCROLL) = hs;
            if (scope == FLIM_ZONE_PL_RECT && trackStart >= 1 && trackStart <= PL_TRK_MAX) {
                int top = 0, hh = 0;
                if (trk_rows(g.arr, trackStart, &top, &hh)) {
                    int vs = top - 24;
                    if (vs < 0) vs = 0;
                    *(int *)(grid + GRID_VSCROLL) = vs;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    playlist_refresh();
}

static void fx_jump_to(int pl, int ctx, int tick, int track) {
    EdGeom g;
    if (pl == 0) {
        if (ctx != cur_pat()) {
            char hb[64];
            sprintf_s(hb, sizeof(hb), "Atividade no Pattern %d", ctx);
            fl_hint(hb);
            return;
        }
        if (!ed_geom(0, &g)) {
            fl_hint("Abra o Piano Roll para navegar ate la");
            return;
        }
        __try {
            char *form = **(char ***)(g_flBase + (PRFORM_VA - IMG_BASE));
            if (form && g.tpp > 0) {
                int hs = (int)(tick / g.tpp) - g.W / 3;
                if (hs < 0) hs = 0;
                *(int *)(form + ED_HSCROLL) = hs;
                InvalidateRect(g.h, NULL, FALSE);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        return;
    }
    if (!ed_geom(1, &g)) {
        fl_hint("Abra a Playlist para navegar ate la");
        return;
    }
    __try {
        char *form = **(char ***)(g_flBase + (PLFORM_VA - IMG_BASE));
        char *grid = form ? *(char **)(form + PL_GRID) : NULL;
        if (form && grid && g.tpp > 0) {
            int hs = (int)(tick / g.tpp) - g.W / 3;
            if (hs < 0) hs = 0;
            *(int *)(form + ED_HSCROLL) = hs;
            if (track >= 1 && track <= PL_TRK_MAX) {
                int top = 0, hh = 0;
                if (trk_rows(g.arr, track, &top, &hh)) {
                    int vs = top - g.H / 3;
                    if (vs < 0) vs = 0;
                    *(int *)(grid + GRID_VSCROLL) = vs;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    playlist_refresh();
}

static int fx_get_peer_loc(const char *peerId, char *outBuf, int cap) {
    int i, found = 0;
    DWORD now = GetTickCount();
    if (!peerId || !peerId[0] || !outBuf || cap <= 0) return 0;
    outBuf[0] = 0;
    EnterCriticalSection(&g_netTextLock);
    for (i = 0; i < g_ncur; i++) {
        if (strcmp(g_cur[i].id, peerId) == 0 && g_cur[i].w[0] && now - g_cur[i].at < CUR_STALE_MS) {
            if (g_cur[i].w[0] == 'm' && g_cur[i].w[1] == 'x') {
                if (g_cur[i].p == 0) sprintf_s(outBuf, cap, "Mixer \xC2\xB7 Master");
                else if (g_cur[i].p > 0) sprintf_s(outBuf, cap, "Mixer \xC2\xB7 Ins %d", g_cur[i].p);
                else sprintf_s(outBuf, cap, "Mixer");
            } else {
                int bar = g_cur[i].x >= 0 ? (g_cur[i].x / 384 + 1) : 1;
                if (g_cur[i].w[1] == 'l') {
                    int trk = g_cur[i].y / 100;
                    if (trk >= 1 && trk <= PL_TRK_MAX)
                        sprintf_s(outBuf, cap, "Playlist \xC2\xB7 Trk %d \xC2\xB7 c.%d", trk, bar);
                    else
                        sprintf_s(outBuf, cap, "Playlist \xC2\xB7 c.%d", bar);
                } else {
                    sprintf_s(outBuf, cap, "Piano Roll \xC2\xB7 Pat %d \xC2\xB7 c.%d", g_cur[i].p, bar);
                }
            }
            found = 1;
            break;
        }
    }
    if (!found) {
        for (i = 0; i < g_nfocus; i++) {
            if (strcmp(g_focus[i].id, peerId) == 0 && g_focus[i].where[0]) {
                strncpy_s(outBuf, cap, g_focus[i].where, _TRUNCATE);
                found = 1;
                break;
            }
        }
    }
    LeaveCriticalSection(&g_netTextLock);
    return found;
}

static int fx_get_peer_activity(const char *peerId, char *outAct, int cap) {
    int lvl = 0;
    DWORD now = GetTickCount();
    if (outAct && cap > 0) outAct[0] = 0;
    if (!peerId || !peerId[0]) return 0;
    EnterCriticalSection(&g_netTextLock);
    for (int i = 0; i < g_ncur; i++) {
        if (strcmp(g_cur[i].id, peerId) == 0) {
            if (g_cur[i].act[0] && strcmp(g_cur[i].act, "jam") == 0 && (now - g_cur[i].actAt) < 1500) {
                lvl = 2;
                if (outAct && cap > 0) strncpy_s(outAct, (size_t)cap, "jam", _TRUNCATE);
            } else if ((g_cur[i].act[0] && (now - g_cur[i].actAt) < 2500) || (now - g_cur[i].at) < 2000) {
                lvl = 1;
                if (outAct && cap > 0) strncpy_s(outAct, (size_t)cap, g_cur[i].act, _TRUNCATE);
            }
            break;
        }
    }
    LeaveCriticalSection(&g_netTextLock);
    return lvl;
}

static void fx_jump_peer(const char *peerId) {
    int i, found = 0, ctx = 0, tick = 0, track = 1;
    char wkind[4] = "", who[32] = "";
    if (!peerId || !peerId[0]) return;
    peer_name(peerId, who, sizeof(who));
    EnterCriticalSection(&g_netTextLock);
    for (i = 0; i < g_ncur; i++) {
        if (strcmp(g_cur[i].id, peerId) == 0 && g_cur[i].w[0]) {
            wkind[0] = g_cur[i].w[0]; wkind[1] = g_cur[i].w[1]; wkind[2] = 0;
            ctx = g_cur[i].p;
            tick = g_cur[i].x;
            track = (wkind[1] == 'l') ? (g_cur[i].y / 100) : 1;
            found = 1;
            break;
        }
    }
    LeaveCriticalSection(&g_netTextLock);
    if (!found) {
        char loc[96] = "";
        if (fx_get_peer_loc(peerId, loc, sizeof(loc))) {
            char hb[160];
            sprintf_s(hb, sizeof(hb), "%s esta em: %s", who[0] ? who : "Produtor", loc);
            fl_hint(hb);
        } else {
            fl_hint("Produtor nao esta com o cursor em um editor no momento");
        }
        return;
    }
    if (strcmp(wkind, "mx") == 0) {
        flim_midi_bridge_focus_window(0);
        if (ctx >= 0) flim_midi_bridge_focus_mixer(ctx, -1);
        return;
    }
    if (strcmp(wkind, "cr") == 0) {
        flim_midi_bridge_focus_window(1);
        if (ctx >= 0) flim_midi_bridge_focus_channel(ctx, 0);
        return;
    }
    if (strcmp(wkind, "pg") == 0) {
        HWND pf = find_plugin_form_by_hash(ctx);
        if (pf) {
            SetWindowPos(pf, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
            return;
        }
        char loc[96] = "";
        if (fx_get_peer_loc(peerId, loc, sizeof(loc))) {
            char hb[160];
            sprintf_s(hb, sizeof(hb), "%s esta em: %s (abra o plugin para ver o cursor)", who[0] ? who : "Produtor", loc);
            fl_hint(hb);
        }
        return;
    }
    int pl = (wkind[1] == 'l') ? 1 : 0;
    flim_midi_bridge_focus_window(pl ? 2 : 3);
    if (!pl && ctx >= 1) flim_midi_bridge_jump_pattern(ctx);
    if (g_bridgeOnlyMode) {
        if (pl && track >= 1) flim_midi_bridge_scroll_playlist(track);
        return;
    }
    fx_jump_to(pl, ctx, tick, track);
}

static void fx_toggle_follow_peer(const char *peerId) {
    char who[32] = "", hb[96];
    if (!peerId || !peerId[0]) { g_followPeerId[0] = 0; return; }
    if (strcmp(g_followPeerId, peerId) == 0) {
        g_followPeerId[0] = 0;
        fl_hint("Modo Seguir desativado");
        return;
    }
    strncpy_s(g_followPeerId, sizeof(g_followPeerId), peerId, _TRUNCATE);
    peer_name(peerId, who, sizeof(who));
    sprintf_s(hb, sizeof(hb), "Seguindo %s (mexa no FL para pausar)", who[0] ? who : "produtor");
    fl_hint(hb);
    fx_jump_peer(peerId);
}

static void follow_border_update(int active, COLORREF clr) {
    static int lastActive = 0;
    static COLORREF lastClr = 0;
    static RECT lastRc = {0};
    if (!active || !g_mainForm || IsIconic(g_mainForm) || g_netState != NET_ON) {
        if (g_followBorderWnd && IsWindowVisible(g_followBorderWnd)) ShowWindow(g_followBorderWnd, SW_HIDE);
        lastActive = 0;
        return;
    }
    RECT r;
    if (!GetWindowRect(g_mainForm, &r)) return;
    int W = r.right - r.left, H = r.bottom - r.top;
    if (W <= 0 || H <= 0) return;
    if (!g_followBorderWnd) {
        glow_window(0);
        g_followBorderWnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                            L"FlimGlow", L"", WS_POPUP, 0, 0, 1, 1, g_mainForm, NULL, g_hinst, NULL);
        if (!g_followBorderWnd) return;
    }
    if (lastActive && lastClr == clr && memcmp(&lastRc, &r, sizeof(r)) == 0 && IsWindowVisible(g_followBorderWnd))
        return;
    lastActive = 1; lastClr = clr; lastRc = r;

    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader); bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    uint32_t *px = NULL;
    HDC sdc = GetDC(NULL), mdc = CreateCompatibleDC(sdc);
    HBITMAP bmp = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0);
    if (bmp && px) {
        memset(px, 0, (size_t)W * (size_t)H * 4);
        const int th = 4;
        uint32_t aa = 215;
        uint32_t argb = (aa << 24) | ((uint32_t)(GetRValue(clr) * aa / 255) << 16) |
                        ((uint32_t)(GetGValue(clr) * aa / 255) << 8) | (uint32_t)(GetBValue(clr) * aa / 255);
        for (int y = 0; y < H; y++) {
            if (y < th || y >= H - th) {
                for (int x = 0; x < W; x++) px[(size_t)y * W + x] = argb;
            } else {
                for (int x = 0; x < th; x++) px[(size_t)y * W + x] = argb;
                for (int x = W - th; x < W; x++) px[(size_t)y * W + x] = argb;
            }
        }
        HGDIOBJ ob = SelectObject(mdc, bmp);
        POINT org = { r.left, r.top }, src = { 0, 0 };
        SIZE sz = { W, H };
        BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        UpdateLayeredWindow(g_followBorderWnd, sdc, &org, &sz, mdc, &src, 0, &bf, ULW_ALPHA);
        SelectObject(mdc, ob);
        if (!IsWindowVisible(g_followBorderWnd)) ShowWindow(g_followBorderWnd, SW_SHOWNOACTIVATE);
        SetWindowPos(g_followBorderWnd, overlay_z_after(), 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (bmp) DeleteObject(bmp);
    DeleteDC(mdc);
    ReleaseDC(NULL, sdc);
}

static void follow_update(void) {
    static DWORD lastStep = 0;
    static char lastWkind[4] = "";
    static char lastFollowId[64] = "";
    static int lastCtx = -1;
    static int lastAppliedSnap = -1;
    DWORD now = GetTickCount();
    if (!g_followPeerId[0] || g_netState != NET_ON || !g_mainForm || IsIconic(g_mainForm)) {
        follow_border_update(0, 0);
        lastWkind[0] = 0; lastFollowId[0] = 0; lastCtx = -1; lastAppliedSnap = -1;
        return;
    }
    if (strcmp(lastFollowId, g_followPeerId) != 0) {
        strncpy_s(lastFollowId, sizeof(lastFollowId), g_followPeerId, _TRUNCATE);
        lastWkind[0] = 0; lastCtx = -1; lastAppliedSnap = -1;
    }
    // Pause automatically if local user interacts anywhere inside FL Studio (never fight local input)
    int isHud = (g_focusHwnd && g_netBar && (g_focusHwnd == g_netBar || IsChild(g_netBar, g_focusHwnd)));
    if (!isHud && g_lastInput && now - g_lastInput < 250 &&
        ((GetAsyncKeyState(VK_LBUTTON) < 0) || (GetAsyncKeyState(VK_RBUTTON) < 0) || (GetAsyncKeyState(VK_MBUTTON) < 0))) {
        g_followPeerId[0] = 0;
        follow_border_update(0, 0);
        fl_hint("Modo Seguir pausado (controle local)");
        return;
    }
    follow_border_update(1, cursor_color(g_followPeerId));
    if (now - lastStep < 33) return;
    lastStep = now;

    int i, found = 0, ctx = 0, tick = 0, track = 1;
    double peerZoom = 0.0, peerStartTick = 0.0;
    int hasStartTick = 0, peerSnap = -1, peerVs = 0, hasVs = 0, peerTrkH = 0, hasTrkH = 0;
    static DWORD lastZoomStep = 0;
    char wkind[4] = "", fwk[4] = "";
    int fp = -1, wnx = 0, wny = 0, hasWn = 0;
    EnterCriticalSection(&g_netTextLock);
    char pat[96];
    sprintf_s(pat, sizeof(pat), "\"id\":\"%s\"", g_followPeerId);
    if (!strstr(g_peersJson, pat)) {
        g_followPeerId[0] = 0;
        LeaveCriticalSection(&g_netTextLock);
        follow_border_update(0, 0);
        return;
    }
    for (i = 0; i < g_ncur; i++) {
        if (strcmp(g_cur[i].id, g_followPeerId) == 0 && (g_cur[i].w[0] || g_cur[i].fw[0]) && now - g_cur[i].at < CUR_STALE_MS) {
            wkind[0] = g_cur[i].w[0]; wkind[1] = g_cur[i].w[1]; wkind[2] = 0;
            ctx = g_cur[i].p;
            tick = g_cur[i].x;
            peerZoom = g_cur[i].zoom;
            peerStartTick = g_cur[i].startTick;
            hasStartTick = g_cur[i].hasStartTick;
            peerVs = g_cur[i].vs;
            hasVs = g_cur[i].hasVs;
            peerTrkH = g_cur[i].trkH;
            hasTrkH = g_cur[i].hasTrkH;
            peerSnap = g_cur[i].snapMode;
            fwk[0] = g_cur[i].fw[0]; fwk[1] = g_cur[i].fw[1]; fwk[2] = 0;
            fp = g_cur[i].fp;
            wnx = g_cur[i].wnx; wny = g_cur[i].wny; hasWn = g_cur[i].hasWinPos;
            track = (wkind[1] == 'l') ? (g_cur[i].y / 100) : 1;
            found = 1;
            break;
        }
    }
    LeaveCriticalSection(&g_netTextLock);
    if (!found) return;

    // Prefer the peer's actually FOCUSED window (prevents Playlist jumping to front when mouse brushes over it while choosing a Mixer plugin)
    const char *effKind = fwk[0] ? fwk : wkind;
    int effCtx = fwk[0] ? fp : ctx;

    // Real-time window position sync (proportional 0..10000 + clamped inside local FL mainForm)
    if (hasWn && fwk[0]) {
        HWND tgt = NULL;
        if (strcmp(fwk, "pg") == 0) tgt = find_plugin_form_by_hash_ex(fp, 1);
        else if (strcmp(fwk, "cr") == 0) tgt = find_form("TStepSeqForm");
        else if (strcmp(fwk, "mx") == 0) tgt = find_form("TFXForm");
        if (tgt) {
            if (IsIconic(tgt)) ShowWindow(tgt, SW_RESTORE);
            else if (!IsWindowVisible(tgt)) ShowWindow(tgt, SW_SHOWNA);
            apply_norm_window_pos(tgt, wnx, wny);
        }
    }

    int switched = (strcmp(effKind, lastWkind) != 0 || effCtx != lastCtx);
    if (switched) {
        if (strcmp(effKind, "pg") == 0) {
            HWND pf = find_plugin_form_by_hash_ex(effCtx, 1);
            if (!pf) {
                // Plugin still opening: do NOT lock lastWkind/lastCtx; retry on next tick!
                return;
            }
            if (IsIconic(pf)) ShowWindow(pf, SW_RESTORE);
            else if (!IsWindowVisible(pf)) ShowWindow(pf, SW_SHOWNA);
            if (hasWn && strcmp(fwk, "pg") == 0) apply_norm_window_pos(pf, wnx, wny);
            else SetWindowPos(pf, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            strncpy_s(lastWkind, sizeof(lastWkind), effKind, _TRUNCATE);
            lastCtx = effCtx;
            return;
        }
        strncpy_s(lastWkind, sizeof(lastWkind), effKind, _TRUNCATE);
        lastCtx = effCtx;
        if (strcmp(effKind, "mx") == 0) {
            flim_midi_bridge_focus_window(0);
            if (effCtx >= 0) flim_midi_bridge_focus_mixer(effCtx, -1);
            return;
        }
        if (strcmp(effKind, "cr") == 0) {
            flim_midi_bridge_focus_window(1);
            if (effCtx >= 0) flim_midi_bridge_focus_channel(effCtx, 0);
            return;
        }
        if (strcmp(effKind, "pr") == 0) {
            flim_midi_bridge_focus_window(3);
            if (effCtx >= 1) flim_midi_bridge_jump_pattern(effCtx);
        } else if (strcmp(effKind, "pl") == 0) {
            flim_midi_bridge_focus_window(2);
        }
    }
    if (wkind[0] != 'p' || (wkind[1] != 'l' && wkind[1] != 'r')) return;
    int pl = (wkind[1] == 'l') ? 1 : 0;
    if (pl == 0 && ctx != cur_pat()) return;
    if (pl == 1 && ctx != cur_arr()) return;
    if (peerSnap >= 0 && peerSnap != lastAppliedSnap) {
        lastAppliedSnap = peerSnap;
        flim_midi_bridge_set_snap_mode(peerSnap);
    }
    EdGeom g;
    if (!ed_geom(pl, &g) || g.tpp <= 0) return;
    int hzDir = 0, vzDir = 0;
    if (peerZoom > 0.01 && peerZoom < 5000.0 && fabs(peerZoom - g.tpp) > g.tpp * 0.08) {
        hzDir = (peerZoom < g.tpp) ? 1 : -1; // smaller tpp = zoom in
    }
    if (hasTrkH && peerTrkH > 0) {
        int curH = 0, top0 = 0;
        if (pl == 1) trk_rows(g.arr, 1, &top0, &curH);
        else curH = g.keyh;
        if (curH > 0 && abs(peerTrkH - curH) > 4) {
            vzDir = (peerTrkH > curH) ? 1 : -1;
        }
    }
    if ((hzDir || vzDir) && flim_midi_bridge_is_ready() && (now - lastZoomStep >= 120)) {
        lastZoomStep = now;
        flim_midi_bridge_zoom(hzDir, vzDir);
        return;
    }
    int zoomChanged = (hzDir == 0 && !flim_midi_bridge_is_ready() && peerZoom > 0.01 && peerZoom < 5000.0 && fabs(peerZoom - g.tpp) > g.tpp * 0.02);
    if (zoomChanged) g.tpp = peerZoom;
    // Anchor horizontal scroll on the peer's cursor tick so zoom stays centered on the mouse
    // even across different monitor aspect ratios (e.g. square monitor vs 1080p TV).
    int wantHs = (tick > 0) ? ((int)(tick / g.tpp) - g.W / 2)
               : (hasStartTick ? (int)(peerStartTick / g.tpp) : 0);
    if (wantHs < 0) wantHs = 0;
    int wantVs = g.vs;
    if (pl == 1 && hasVs) {
        wantVs = peerVs;
        if (wantVs < 0) wantVs = 0;
    } else if (pl == 1 && track >= 1 && track <= PL_TRK_MAX) {
        int top = 0, hh = 0;
        if (trk_rows(g.arr, track, &top, &hh)) {
            int py = top - g.vs;
            int marginY = g.H / 5;
            if (py < marginY || py + hh > g.H - marginY) {
                wantVs = top - g.H / 2;
                if (wantVs < 0) wantVs = 0;
            }
        }
    }
    int hsDiff = abs(wantHs - g.hs);
    int vsDiff = (pl == 1) ? abs(wantVs - g.vs) : 0;
    if (!zoomChanged && hsDiff <= 2 && vsDiff <= 2) return;
    __try {
        char *form = **(char ***)(g_flBase + ((pl ? PLFORM_VA : PRFORM_VA) - IMG_BASE));
        char *grid = form ? *(char **)(form + (pl ? PL_GRID : PR_GRID)) : NULL;
        if (form) {
            if (zoomChanged) *(double *)(form + ED_TICKSPERPX) = peerZoom;
            *(int *)(form + ED_HSCROLL) = wantHs;
            if (pl == 1 && grid && vsDiff > 2) {
                *(int *)(grid + GRID_VSCROLL) = wantVs;
            }
            if (pl == 0) InvalidateRect(g.h, NULL, FALSE);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (pl == 1) playlist_refresh();
}

static void fx_toggle_claim(void) {
    POINT pt;
    int ctx = 0, x = 0, y = 0;
    char msg[256];
    if (g_netState != NET_ON) return;
    if (GetCursorPos(&pt) && cur_from_screen(1, pt, &ctx, &x, &y)) {
        int bar = x >= 0 ? (x / 384) : 0;
        int b0 = (bar / 4) * 4 * 384;
        int b1 = b0 + 4 * 384;
        sprintf_s(msg, sizeof(msg),
                  "{\"t\":\"coop\",\"action\":\"zone.create\",\"data\":{\"scope\":\"pl_range\",\"arr\":%d,\"barStart\":%d,\"barEnd\":%d}}",
                  ctx, b0, b1);
        ws_send(msg);
        return;
    }
    int pat = cur_pat();
    if (pat < 1) { fl_hint("Abra um Pattern ou Ctrl+Alt+arraste na Playlist para travar uma Zona"); return; }
    sprintf_s(msg, sizeof(msg),
              "{\"t\":\"coop\",\"action\":\"zone.toggle_pat\",\"data\":{\"pat\":%d}}", pat);
    ws_send(msg);
}

// ---- Quick Input Popup: Cursor Chat (Ctrl+Alt+T) & Sticky Note (Ctrl+Alt+N) ----
static void qchat_submit(void) {
    wchar_t wbuf[128];
    char u8[220], esc[440], msg[600];
    if (!g_qchatEdit) return;
    GetWindowTextW(g_qchatEdit, wbuf, 128);
    WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, u8, sizeof(u8), NULL, NULL);
    if (u8[0] && g_netState == NET_ON) {
        json_esc(u8, esc, sizeof(esc));
        if (g_qchatMode == 1) {
            sprintf_s(msg, sizeof(msg),
                      "{\"t\":\"coop\",\"action\":\"note.add\",\"data\":{\"w\":\"%s\",\"p\":%d,\"x\":%d,\"y\":%d,\"text\":\"%s\"}}",
                      g_notePl ? "pl" : "pr", g_noteCtx, g_noteX, g_noteY, esc);
            ws_send(msg);
            fl_hint("Sticky Note fixada na grade!");
        } else {
            fx_set_cursor_chat("__self__", g_myName, g_myColorRgb, u8);
            sprintf_s(msg, sizeof(msg),
                      "{\"t\":\"coop\",\"action\":\"fx.cursor_chat\",\"data\":{\"text\":\"%s\"}}", esc);
            ws_send(msg);
        }
    }
    if (g_qchatWnd) { DestroyWindow(g_qchatWnd); g_qchatWnd = NULL; }
    if (g_mainForm) SetForegroundWindow(g_mainForm);
}

static LRESULT CALLBACK qchat_edit_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_KEYDOWN) {
        if (wp == VK_RETURN) { qchat_submit(); return 0; }
        if (wp == VK_ESCAPE) {
            if (g_qchatWnd) { DestroyWindow(g_qchatWnd); g_qchatWnd = NULL; }
            if (g_mainForm) SetForegroundWindow(g_mainForm);
            return 0;
        }
    }
    if (m == WM_CHAR && (wp == '\r' || wp == '\n' || wp == 27)) return 0;
    return CallWindowProcW(g_qchatOrigEditProc, h, m, wp, lp);
}

static LRESULT CALLBACK qchat_wnd_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_ACTIVATE && LOWORD(wp) == WA_INACTIVE) {
        DestroyWindow(h);
        if (g_qchatWnd == h) g_qchatWnd = NULL;
        return 0;
    }
    if (m == WM_CTLCOLOREDIT) {
        HDC dc = (HDC)wp;
        SetTextColor(dc, RGB(0xF0, 0xF2, 0xF5));
        SetBkColor(dc, RGB(0x26, 0x2D, 0x35));
        return (LRESULT)g_qchatBgBrush;
    }
    if (m == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        // Option 1: #1C2127 container, author-color 1px border, #262D35 input area, PIN/CHAT tag
        HBRUSH bg = CreateSolidBrush(RGB(0x1C, 0x21, 0x27));
        HPEN pen = CreatePen(PS_SOLID, 1, g_myColorRgb);
        HGDIOBJ ob = SelectObject(dc, bg), op = SelectObject(dc, pen);
        Rectangle(dc, 0, 0, rc.right, rc.bottom);
        SelectObject(dc, ob); SelectObject(dc, op);
        DeleteObject(bg); DeleteObject(pen);

        // Input field box (#262D35 with #3B4450 1px border)
        {
            HBRUSH fld = CreateSolidBrush(RGB(0x26, 0x2D, 0x35));
            HPEN fpen = CreatePen(PS_SOLID, 1, RGB(0x3B, 0x44, 0x50));
            HGDIOBJ ofb = SelectObject(dc, fld), ofp = SelectObject(dc, fpen);
            RoundRect(dc, 48, 5, rc.right - 6, rc.bottom - 5, 5, 5);
            SelectObject(dc, ofb); SelectObject(dc, ofp);
            DeleteObject(fld); DeleteObject(fpen);
        }

        // Badge pill on the left: "PIN" or "CHAT"
        {
            HBRUSH bdg = CreateSolidBrush(RGB(0x26, 0x2D, 0x35));
            HPEN bpen = CreatePen(PS_SOLID, 1, g_myColorRgb);
            HGDIOBJ obb = SelectObject(dc, bdg), obp = SelectObject(dc, bpen);
            HFONT bf = CreateFontW(-11, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET,
                                   OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                   DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
            HGDIOBJ obf = SelectObject(dc, bf);
            RECT br = { 6, 7, 42, rc.bottom - 7 };
            RoundRect(dc, br.left, br.top, br.right, br.bottom, 4, 4);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, g_myColorRgb);
            DrawTextW(dc, g_qchatMode == 1 ? L"PIN" : L"CHAT", -1, &br, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            SelectObject(dc, obb); SelectObject(dc, obp); SelectObject(dc, obf);
            DeleteObject(bdg); DeleteObject(bpen); DeleteObject(bf);
        }
        EndPaint(h, &ps);
        return 0;
    }
    if (m == WM_DESTROY) {
        if (g_qchatWnd == h) { g_qchatWnd = NULL; g_qchatEdit = NULL; }
        return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

static void fx_open_quick_input(int mode, const wchar_t *cue, int limit) {
    static int reg = 0;
    POINT pt;
    int x, y, w = 336, h = 38;
    if (g_netState != NET_ON || !g_mainForm) return;
    g_qchatMode = mode;
    if (g_qchatWnd) { DestroyWindow(g_qchatWnd); g_qchatWnd = NULL; }
    if (!reg) {
        WNDCLASSW wc; memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc = qchat_wnd_proc; wc.hInstance = g_hinst;
        wc.lpszClassName = L"FlimQuickChat"; wc.hCursor = LoadCursor(NULL, IDC_IBEAM);
        RegisterClassW(&wc);
        reg = 1;
    }
    if (!g_qchatFont)
        g_qchatFont = CreateFontW(-14, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                  OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                  DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    if (!g_qchatBgBrush)
        g_qchatBgBrush = CreateSolidBrush(RGB(0x26, 0x2D, 0x35));
    GetCursorPos(&pt);
    x = pt.x + 12; y = pt.y + 12;
    fx_clamp_popup(&x, &y, w, h);
    g_qchatWnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, L"FlimQuickChat", L"",
                                 WS_POPUP | WS_VISIBLE, x, y, w, h, g_mainForm, NULL, g_hinst, NULL);
    if (!g_qchatWnd) return;
    g_qchatEdit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                  54, 10, w - 66, 18, g_qchatWnd, (HMENU)1, g_hinst, NULL);
    SendMessageW(g_qchatEdit, WM_SETFONT, (WPARAM)g_qchatFont, TRUE);
    SendMessageW(g_qchatEdit, EM_LIMITTEXT, limit, 0);
    SendMessageW(g_qchatEdit, EM_SETCUEBANNER, TRUE, (LPARAM)cue);
    g_qchatOrigEditProc = (WNDPROC)SetWindowLongPtrW(g_qchatEdit, GWLP_WNDPROC, (LONG_PTR)qchat_edit_proc);
    SetForegroundWindow(g_qchatWnd);
    SetFocus(g_qchatEdit);
}

static void fx_open_cursor_chat(void) {
    fx_open_quick_input(0, L"Cursor Chat (Enter envia, Esc sai)", 80);
}

static void fx_open_sticky_note(void) {
    POINT pt;
    int pl, ctx = 0, x = 0, y = 0, ok = 0;
    if (g_netState != NET_ON || !g_mainForm) return;
    GetCursorPos(&pt);
    for (pl = 0; pl < 2 && !ok; pl++) {
        if (cur_from_screen(pl, pt, &ctx, &x, &y)) {
            g_notePl = pl; g_noteCtx = ctx; g_noteX = x; g_noteY = y;
            ok = 1;
        }
    }
    if (!ok) {
        fl_hint("Posicione o mouse na Playlist ou Piano Roll para fixar uma Sticky Note");
        return;
    }
    fx_open_quick_input(1, L"Sticky Note na grade (Enter fixa, Esc sai)", 120);
}

// ---- 60 FPS Click-Through Grid FX Overlay (Pings + Sticky Notes + Cursor Chat) ----
static COLORREF fx_soft_color(COLORREF c, COLORREF base, int pct) {
    int r = (GetRValue(c) * pct + GetRValue(base) * (100 - pct)) / 100;
    int g = (GetGValue(c) * pct + GetGValue(base) * (100 - pct)) / 100;
    int b = (GetBValue(c) * pct + GetBValue(base) * (100 - pct)) / 100;
    return RGB(r, g, b);
}

static HFONT fx_note_font(void) {
    if (!g_fxNoteFont) {
        g_fxNoteFont = CreateFontW(-12, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                   OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                   DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    }
    return g_fxNoteFont;
}

static LRESULT CALLBACK note_del_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (m == WM_SETCURSOR) { SetCursor(LoadCursor(NULL, IDC_HAND)); return TRUE; }
    if (m == WM_MOUSEMOVE) {
        if (!g_noteDelHover) {
            TRACKMOUSEEVENT t = { sizeof(t), TME_LEAVE, h, 0 };
            g_noteDelHover = 1;
            TrackMouseEvent(&t);
            InvalidateRect(h, NULL, FALSE);
        }
        return 0;
    }
    if (m == WM_MOUSELEAVE) {
        g_noteDelHover = 0;
        InvalidateRect(h, NULL, FALSE);
        return 0;
    }
    if (m == WM_LBUTTONDOWN) {
        if (g_noteDelId > 0 && g_netState == NET_ON) {
            char msg[96];
            sprintf_s(msg, sizeof(msg), "{\"t\":\"coop\",\"action\":\"note.del\",\"data\":{\"id\":%d}}", g_noteDelId);
            ws_send(msg);
        }
        g_noteHoverId[0] = g_noteHoverId[1] = -1;
        g_noteDelWantId[0] = g_noteDelWantId[1] = -1;
        g_noteDelId = -1;
        g_noteDelHover = 0;
        ShowWindow(h, SW_HIDE);
        return 0;
    }
    if (m == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        HBRUSH br = CreateSolidBrush(g_noteDelHover ? RGB(0x46, 0x26, 0x2B) : RGB(0x1C, 0x21, 0x27));
        HPEN pen = CreatePen(PS_SOLID, 1, g_noteDelHover ? RGB(0xE0, 0x6C, 0x75) : RGB(0x1C, 0x21, 0x27));
        HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
        RoundRect(dc, 0, 0, rc.right, rc.bottom, 4, 4);
        SelectObject(dc, ob); SelectObject(dc, op);
        DeleteObject(br); DeleteObject(pen);
        {
            HPEN xp = CreatePen(PS_SOLID, 1, g_noteDelHover ? RGB(0xFF, 0xD8, 0xDC) : RGB(0x9A, 0xA5, 0xB4));
            HGDIOBJ ox = SelectObject(dc, xp);
            MoveToEx(dc, 5, 5, NULL); LineTo(dc, rc.right - 4, rc.bottom - 4);
            MoveToEx(dc, rc.right - 5, 5, NULL); LineTo(dc, 4, rc.bottom - 4);
            SelectObject(dc, ox);
            DeleteObject(xp);
        }
        EndPaint(h, &ps);
        return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

static HWND note_del_window(void) {
    static int reg = 0;
    if (!reg) {
        WNDCLASSW wc; memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc = note_del_proc; wc.hInstance = g_hinst; wc.lpszClassName = L"FlimNoteDel";
        RegisterClassW(&wc);
        reg = 1;
    }
    if (!g_noteDelWnd) {
        g_noteDelWnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                       L"FlimNoteDel", L"", WS_POPUP, 0, 0, 16, 16,
                                       g_mainForm, NULL, g_hinst, NULL);
        if (g_noteDelWnd) SetLayeredWindowAttributes(g_noteDelWnd, 0, 220, LWA_ALPHA);
    }
    return g_noteDelWnd;
}

static LRESULT CALLBACK zone_del_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (m == WM_SETCURSOR) { SetCursor(LoadCursor(NULL, IDC_HAND)); return TRUE; }
    if (m == WM_MOUSEMOVE) {
        if (!g_zoneDelHover) {
            TRACKMOUSEEVENT t = { sizeof(t), TME_LEAVE, h, 0 };
            g_zoneDelHover = 1;
            TrackMouseEvent(&t);
            InvalidateRect(h, NULL, FALSE);
        }
        return 0;
    }
    if (m == WM_MOUSELEAVE) {
        g_zoneDelHover = 0;
        InvalidateRect(h, NULL, FALSE);
        return 0;
    }
    if (m == WM_LBUTTONDOWN) {
        if (g_zoneDelId > 0 && g_netState == NET_ON) {
            char msg[96];
            sprintf_s(msg, sizeof(msg), "{\"t\":\"coop\",\"action\":\"zone.release\",\"data\":{\"id\":%d}}", g_zoneDelId);
            ws_send(msg);
        }
        g_zoneDelWantId[0] = g_zoneDelWantId[1] = -1;
        g_zoneDelId = -1;
        g_zoneDelHover = 0;
        ShowWindow(h, SW_HIDE);
        return 0;
    }
    if (m == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        HBRUSH br = CreateSolidBrush(g_zoneDelHover ? RGB(0x48, 0x26, 0x2A) : RGB(0x22, 0x28, 0x32));
        HPEN pen = CreatePen(PS_SOLID, 1, g_zoneDelHover ? RGB(0xE0, 0x6C, 0x75) : RGB(0x4A, 0x55, 0x68));
        HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
        RoundRect(dc, 0, 0, rc.right, rc.bottom, 4, 4);
        SelectObject(dc, ob); SelectObject(dc, op);
        DeleteObject(br); DeleteObject(pen);
        {
            HPEN xp = CreatePen(PS_SOLID, 1, g_zoneDelHover ? RGB(0xFF, 0xD8, 0xDC) : RGB(0xC8, 0xD0, 0xD8));
            HGDIOBJ ox = SelectObject(dc, xp);
            MoveToEx(dc, 5, 5, NULL); LineTo(dc, rc.right - 4, rc.bottom - 4);
            MoveToEx(dc, rc.right - 5, 5, NULL); LineTo(dc, 4, rc.bottom - 4);
            SelectObject(dc, ox);
            DeleteObject(xp);
        }
        EndPaint(h, &ps);
        return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

static HWND zone_del_window(void) {
    static int reg = 0;
    if (!reg) {
        WNDCLASSW wc; memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc = zone_del_proc; wc.hInstance = g_hinst; wc.lpszClassName = L"FlimZoneDel";
        RegisterClassW(&wc);
        reg = 1;
    }
    if (!g_zoneDelWnd) {
        g_zoneDelWnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                       L"FlimZoneDel", L"", WS_POPUP, 0, 0, 16, 16,
                                       g_mainForm, NULL, g_hinst, NULL);
        if (g_zoneDelWnd) SetLayeredWindowAttributes(g_zoneDelWnd, 0, 230, LWA_ALPHA);
    }
    return g_zoneDelWnd;
}

static LRESULT CALLBACK zone_fill_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_NCHITTEST) return HTTRANSPARENT;
    if (m == WM_ERASEBKGND) return 1;
    return DefWindowProcW(h, m, wp, lp);
}

static HWND zone_fill_window(void) {
    static int reg = 0;
    if (!reg) {
        WNDCLASSW wc; memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc = zone_fill_proc; wc.hInstance = g_hinst; wc.lpszClassName = L"FlimZoneFill";
        RegisterClassW(&wc);
        reg = 1;
    }
    if (!g_zoneFillWnd) {
        g_zoneFillWnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                        L"FlimZoneFill", L"", WS_POPUP, 0, 0, 1, 1,
                                        g_mainForm, NULL, g_hinst, NULL);
    }
    return g_zoneFillWnd;
}

static void zone_fill_rect_px(uint32_t *bits, int W, int H, int x0, int y0, int x1, int y1, COLORREF clr, int alpha) {
    int x, y;
    uint32_t r = GetRValue(clr), g = GetGValue(clr), b = GetBValue(clr), a = (uint32_t)alpha;
    uint32_t px = (a << 24) | (((r * a) / 255) << 16) | (((g * a) / 255) << 8) | ((b * a) / 255);
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 > W) x1 = W; if (y1 > H) y1 = H;
    for (y = y0; y < y1; y++) {
        uint32_t *row = bits + (size_t)y * (size_t)W;
        for (x = x0; x < x1; x++) row[x] = px;
    }
}

static void zone_fill_update(DWORD now) {
    EdGeom g;
    FlimZoneDraw zones[32];
    int nZones, i, any = 0;
    int ctx = cur_arr();
    if (g_netState != NET_ON || !g_mainForm || IsIconic(g_mainForm) || !ed_geom(1, &g)) {
        if (g_zoneFillWnd && IsWindowVisible(g_zoneFillWnd)) ShowWindow(g_zoneFillWnd, SW_HIDE);
        return;
    }
    nZones = flim_imgui_get_zones(zones, 32, g_myId, g_isLeader ? 1 : 0);
    for (i = 0; i < nZones; i++) {
        if (zones[i].scope != FLIM_ZONE_PAT && zones[i].arr == ctx) { any = 1; break; }
    }
    if (!any && g_zoneDrag.active && g_zoneDrag.dragging && g_zoneDrag.arr == ctx) any = 1;
    if (!any) {
        if (g_zoneFillWnd && IsWindowVisible(g_zoneFillWnd)) ShowWindow(g_zoneFillWnd, SW_HIDE);
        return;
    }
    HWND w = zone_fill_window();
    if (!w) return;
    int W = g.W, H = g.H;
    if (!g_zoneFillDC || !g_zoneFillBmp || g_zoneFillW != W || g_zoneFillH != H) {
        HDC sdc = GetDC(NULL);
        if (!g_zoneFillDC) g_zoneFillDC = CreateCompatibleDC(sdc);
        if (g_zoneFillBmp) { DeleteObject(g_zoneFillBmp); g_zoneFillBmp = NULL; g_zoneFillBits = NULL; }
        BITMAPINFO bi; memset(&bi, 0, sizeof(bi));
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = W;
        bi.bmiHeader.biHeight = -H;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        g_zoneFillBmp = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, (void **)&g_zoneFillBits, NULL, 0);
        ReleaseDC(NULL, sdc);
        g_zoneFillW = W; g_zoneFillH = H;
    }
    if (!g_zoneFillBits) return;
    memset(g_zoneFillBits, 0, (size_t)W * (size_t)H * 4);

    LONG flashId = g_zoneFlashId;
    int flashActive = (flashId > 0 && (LONG)(g_zoneFlashUntil - now) > 0);
    for (i = 0; i < nZones; i++) {
        FlimZoneDraw *zn = &zones[i];
        int x0, x1, y0 = 0, y1 = H;
        if (zn->scope == FLIM_ZONE_PAT || zn->arr != ctx) continue;
        x0 = (int)(zn->barStart / g.tpp) - g.hs;
        x1 = (int)(zn->barEnd / g.tpp) - g.hs;
        if (x1 <= 0 || x0 >= W) continue;
        if (zn->scope == FLIM_ZONE_PL_RECT) {
            int tTop = 0, tH = 0, bTop = 0, bH = 0;
            if (!trk_rows(g.arr, zn->trackStart, &tTop, &tH)) continue;
            if (!trk_rows(g.arr, zn->trackEnd, &bTop, &bH)) { bTop = tTop; bH = tH; }
            y0 = tTop - g.vs;
            y1 = bTop + bH - g.vs;
            if (y1 <= 0 || y0 >= H) continue;
        }
        int isFlash = (flashActive && zn->id == (int)flashId);
        COLORREF clr = isFlash ? RGB(0xFF, 0x45, 0x45) : zn->color;
        int alpha = isFlash ? 90 : (zn->isMine ? 24 : 48); // ~9% own, ~19% peer, ~35% blocked flash
        zone_fill_rect_px(g_zoneFillBits, W, H, x0, y0, x1, y1, clr, alpha);
    }

    if (g_zoneDrag.active && g_zoneDrag.dragging && g_zoneDrag.arr == ctx) {
        int t0 = g_zoneDrag.startTick < g_zoneDrag.curTick ? g_zoneDrag.startTick : g_zoneDrag.curTick;
        int t1 = g_zoneDrag.startTick > g_zoneDrag.curTick ? g_zoneDrag.startTick : g_zoneDrag.curTick;
        int b0 = (t0 / 384) * 384;
        int b1 = ((t1 + 383) / 384) * 384;
        if (b1 <= b0) b1 = b0 + 384;
        int x0 = (int)(b0 / g.tpp) - g.hs;
        int x1 = (int)(b1 / g.tpp) - g.hs;
        int y0 = 0, y1 = H;
        if (!g_zoneDrag.isRuler) {
            int tr0 = g_zoneDrag.startTrack < g_zoneDrag.curTrack ? g_zoneDrag.startTrack : g_zoneDrag.curTrack;
            int tr1 = g_zoneDrag.startTrack > g_zoneDrag.curTrack ? g_zoneDrag.startTrack : g_zoneDrag.curTrack;
            int top0 = 0, h0 = 0, top1 = 0, h1 = 0;
            if (trk_rows(g.arr, tr0, &top0, &h0) && trk_rows(g.arr, tr1, &top1, &h1)) {
                y0 = top0 - g.vs;
                y1 = top1 + h1 - g.vs;
            }
        }
        zone_fill_rect_px(g_zoneFillBits, W, H, x0, y0, x1, y1, g_myColorRgb, 32);
    }

    POINT org = { g.L, g.T }, src = { 0, 0 };
    SIZE sz = { W, H };
    BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    ClientToScreen(g.h, &org);
    HGDIOBJ ob = SelectObject(g_zoneFillDC, g_zoneFillBmp);
    UpdateLayeredWindow(w, NULL, &org, &sz, g_zoneFillDC, &src, 0, &bf, ULW_ALPHA);
    SelectObject(g_zoneFillDC, ob);
    SetWindowPos(w, overlay_z_after(), org.x, org.y, W, H, SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE);
    overlay_clip_for_editor(w, g.h, org.x, org.y, W, H);
}

static void fx_draw_pill(HDC dc, HFONT f, int cx, int bottomY, const wchar_t *txt, COLORREF borderClr, COLORREF textClr) {
    SIZE ts;
    RECT r;
    HBRUSH br = CreateSolidBrush(RGB(0x1C, 0x21, 0x27));
    HPEN pen = CreatePen(PS_SOLID, 1, borderClr);
    HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen), of = SelectObject(dc, f);
    int n = (int)wcslen(txt);
    GetTextExtentPoint32W(dc, txt, n, &ts);
    r.left = cx - (ts.cx + 12) / 2;
    r.right = r.left + ts.cx + 12;
    r.bottom = bottomY;
    r.top = bottomY - (ts.cy + 6);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, 6, 6);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, textClr);
    TextOutW(dc, r.left + 6, r.top + 3, txt, n);
    SelectObject(dc, ob); SelectObject(dc, op); SelectObject(dc, of);
    DeleteObject(br); DeleteObject(pen);
}

// ---------------- Phase 5: Per-pixel alpha anti-aliased Pins & Ping layer ----------------
static LRESULT CALLBACK pp_wnd_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_NCHITTEST) return HTTRANSPARENT;
    if (m == WM_ERASEBKGND) return 1;
    return DefWindowProcW(h, m, wp, lp);
}

static HWND pp_window(int pl) {
    static int reg = 0;
    if (!reg) {
        WNDCLASSW wc; memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc = pp_wnd_proc; wc.hInstance = g_hinst; wc.lpszClassName = L"FlimPinPing";
        RegisterClassW(&wc);
        reg = 1;
    }
    if (!g_ppWnd[pl]) {
        g_ppWnd[pl] = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                      L"FlimPinPing", L"", WS_POPUP, 0, 0, 1, 1,
                                      g_mainForm, NULL, g_hinst, NULL);
    }
    return g_ppWnd[pl];
}

static void pp_blend_px(uint32_t *bits, int W, int H, int x, int y, uint32_t sr, uint32_t sg, uint32_t sb, uint32_t sa) {
    if (x < 0 || y < 0 || x >= W || y >= H || sa == 0) return;
    uint32_t *dst = bits + (size_t)y * (size_t)W + x;
    if (sa >= 255) {
        *dst = (255u << 24) | (sr << 16) | (sg << 8) | sb;
        return;
    }
    uint32_t d = *dst;
    uint32_t da = (d >> 24) & 0xFF, dr = (d >> 16) & 0xFF, dg = (d >> 8) & 0xFF, db = d & 0xFF;
    uint32_t inv = 255 - sa;
    uint32_t oa = sa + (da * inv + 127) / 255;
    uint32_t or_ = (sr * sa + dr * inv + 127) / 255;
    uint32_t og = (sg * sa + dg * inv + 127) / 255;
    uint32_t ob = (sb * sa + db * inv + 127) / 255;
    if (oa > 255) oa = 255;
    if (or_ > oa) or_ = oa;
    if (og > oa) og = oa;
    if (ob > oa) ob = oa;
    *dst = (oa << 24) | (or_ << 16) | (og << 8) | ob;
}

static void pp_fill_circle_aa(uint32_t *bits, int W, int H, float cx, float cy, float radius, COLORREF clr, int alpha) {
    int x0 = (int)(cx - radius - 2.0f), x1 = (int)(cx + radius + 2.0f);
    int y0 = (int)(cy - radius - 2.0f), y1 = (int)(cy + radius + 2.0f);
    uint32_t r = GetRValue(clr), g = GetGValue(clr), b = GetBValue(clr);
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 >= W) x1 = W - 1; if (y1 >= H) y1 = H - 1;
    for (int y = y0; y <= y1; y++) {
        float dy = ((float)y + 0.5f) - cy;
        for (int x = x0; x <= x1; x++) {
            float dx = ((float)x + 0.5f) - cx;
            float dist = sqrtf(dx * dx + dy * dy);
            float cov = radius + 0.5f - dist;
            if (cov <= 0.0f) continue;
            if (cov > 1.0f) cov = 1.0f;
            pp_blend_px(bits, W, H, x, y, r, g, b, (uint32_t)(cov * (float)alpha + 0.5f));
        }
    }
}

static void pp_stroke_ring_aa(uint32_t *bits, int W, int H, float cx, float cy, float radius, float thickness, COLORREF clr, int alpha) {
    float halfT = thickness * 0.5f;
    int x0 = (int)(cx - radius - halfT - 2.0f), x1 = (int)(cx + radius + halfT + 2.0f);
    int y0 = (int)(cy - radius - halfT - 2.0f), y1 = (int)(cy + radius + halfT + 2.0f);
    uint32_t r = GetRValue(clr), g = GetGValue(clr), b = GetBValue(clr);
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 >= W) x1 = W - 1; if (y1 >= H) y1 = H - 1;
    for (int y = y0; y <= y1; y++) {
        float dy = ((float)y + 0.5f) - cy;
        for (int x = x0; x <= x1; x++) {
            float dx = ((float)x + 0.5f) - cx;
            float dist = sqrtf(dx * dx + dy * dy);
            float diff = dist - radius;
            float d = diff < 0.0f ? -diff : diff;
            float cov = halfT + 0.5f - d;
            if (cov <= 0.0f) continue;
            if (cov > 1.0f) cov = 1.0f;
            pp_blend_px(bits, W, H, x, y, r, g, b, (uint32_t)(cov * (float)alpha + 0.5f));
        }
    }
}

static void pp_fill_roundrect_aa(uint32_t *bits, int W, int H, int x0, int y0, int x1, int y1, float rad,
                                 COLORREF fillClr, COLORREF borderClr, int alpha, COLORREF accentClr, int accentW) {
    float hw = (float)(x1 - x0) * 0.5f;
    float hh = (float)(y1 - y0) * 0.5f;
    float cx = (float)x0 + hw, cy = (float)y0 + hh;
    if (rad > hw) rad = hw;
    if (rad > hh) rad = hh;
    int rx0 = x0 - 1, ry0 = y0 - 1, rx1 = x1 + 1, ry1 = y1 + 1;
    if (rx0 < 0) rx0 = 0; if (ry0 < 0) ry0 = 0;
    if (rx1 > W) rx1 = W; if (ry1 > H) ry1 = H;
    uint32_t fr = GetRValue(fillClr), fg = GetGValue(fillClr), fb = GetBValue(fillClr);
    uint32_t br = GetRValue(borderClr), bg = GetGValue(borderClr), bb = GetBValue(borderClr);
    uint32_t ar = GetRValue(accentClr), ag = GetGValue(accentClr), ab = GetBValue(accentClr);
    for (int y = ry0; y < ry1; y++) {
        float py = fabsf(((float)y + 0.5f) - cy) - (hh - rad);
        for (int x = rx0; x < rx1; x++) {
            float px = fabsf(((float)x + 0.5f) - cx) - (hw - rad);
            float qx = px > 0.0f ? px : 0.0f;
            float qy = py > 0.0f ? py : 0.0f;
            float outside = sqrtf(qx * qx + qy * qy);
            float inside = (px > py ? px : py);
            if (inside > 0.0f) inside = 0.0f;
            float sdf = outside + inside - rad; // < 0 inside
            float cov = 0.5f - sdf;
            if (cov <= 0.0f) continue;
            if (cov > 1.0f) cov = 1.0f;
            uint32_t cr = fr, cg = fg, cb = fb;
            if (sdf > -1.15f) {
                cr = br; cg = bg; cb = bb;
            } else if (accentW > 0 && x >= x0 + 1 && x < x0 + 1 + accentW) {
                cr = ar; cg = ag; cb = ab;
            }
            pp_blend_px(bits, W, H, x, y, cr, cg, cb, (uint32_t)(cov * (float)alpha + 0.5f));
        }
    }
}

static void pp_ensure_fonts(void) {
    if (!g_ppMetaFont) {
        g_ppMetaFont = CreateFontW(-11, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET,
                                   OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                   DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    }
    if (!g_ppBodyFont) {
        g_ppBodyFont = CreateFontW(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                   OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                   DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    }
}

// Draw crisp Segoe UI text directly on an opaque card region in the 32-bit DIB and fix alpha to 255.
static void pp_draw_card_text(HDC dc, uint32_t *bits, int W, int H, HFONT font,
                              int x, int y, int maxW, int maxH, const wchar_t *txt, COLORREF clr, int cardAlpha) {
    if (!txt || !txt[0] || maxW <= 2 || maxH <= 2) return;
    RECT tr = { x, y, x + maxW, y + maxH };
    HGDIOBJ of = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, clr);
    DrawTextW(dc, txt, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(dc, of);
    int rx0 = x < 0 ? 0 : x, ry0 = y < 0 ? 0 : y;
    int rx1 = (x + maxW) > W ? W : (x + maxW);
    int ry1 = (y + maxH) > H ? H : (y + maxH);
    uint32_t a = (uint32_t)cardAlpha;
    for (int py = ry0; py < ry1; py++) {
        uint32_t *row = bits + (size_t)py * (size_t)W;
        for (int px = rx0; px < rx1; px++) {
            uint32_t v = row[px];
            if ((v >> 24) == 0 && (v & 0x00FFFFFFu) != 0) {
                uint32_t r = (v >> 16) & 0xFF, g = (v >> 8) & 0xFF, b = v & 0xFF;
                row[px] = (a << 24) | (((r * a) / 255) << 16) | (((g * a) / 255) << 8) | ((b * a) / 255);
            }
        }
    }
}

static void pin_ping_update(int pl, DWORD now) {
    EdGeom g;
    int ctx = pl ? cur_arr() : cur_pat();
    int i, hasPings = 0, nNotes = 0;
    FlimNoteDraw notes[32];

    g_noteDelWantId[pl] = -1;
    SetRectEmpty(&g_noteDelWantRc[pl]);

    if (g_netState != NET_ON || !g_mainForm || IsIconic(g_mainForm) || !ed_geom(pl, &g)) {
        if (g_ppWnd[pl] && IsWindowVisible(g_ppWnd[pl])) ShowWindow(g_ppWnd[pl], SW_HIDE);
        g_noteHoverId[pl] = -1;
        return;
    }

    EnterCriticalSection(&g_netTextLock);
    for (i = 0; i < g_nFxPings; i++) {
        if (g_fxPings[i].pl == pl && g_fxPings[i].ctx == ctx && now - g_fxPings[i].at < g_fxPings[i].dur) {
            hasPings = 1; break;
        }
    }
    LeaveCriticalSection(&g_netTextLock);

    if (g_showGridNotes) {
        nNotes = flim_imgui_get_notes(notes, 32, g_myId, g_isLeader ? 1 : 0);
        int visibleNotes = 0;
        for (i = 0; i < nNotes; i++) if (notes[i].pl == pl && notes[i].p == ctx) visibleNotes++;
        if (visibleNotes == 0) nNotes = 0;
    }

    if (!hasPings && nNotes == 0) {
        if (g_ppWnd[pl] && IsWindowVisible(g_ppWnd[pl])) ShowWindow(g_ppWnd[pl], SW_HIDE);
        g_noteHoverId[pl] = -1;
        return;
    }

    HWND w = pp_window(pl);
    if (!w) return;
    int W = g.W, H = g.H;
    if (W <= 0 || H <= 0) return;

    if (!g_ppDC[pl] || !g_ppBmp[pl] || g_ppW[pl] != W || g_ppH[pl] != H) {
        HDC sdc = GetDC(NULL);
        if (!g_ppDC[pl]) g_ppDC[pl] = CreateCompatibleDC(sdc);
        if (g_ppBmp[pl]) { DeleteObject(g_ppBmp[pl]); g_ppBmp[pl] = NULL; g_ppBits[pl] = NULL; }
        BITMAPINFO bi; memset(&bi, 0, sizeof(bi));
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = W;
        bi.bmiHeader.biHeight = -H;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        g_ppBmp[pl] = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, (void **)&g_ppBits[pl], NULL, 0);
        ReleaseDC(NULL, sdc);
        g_ppW[pl] = W; g_ppH[pl] = H;
    }
    if (!g_ppBits[pl]) return;
    memset(g_ppBits[pl], 0, (size_t)W * (size_t)H * 4);
    pp_ensure_fonts();

    HGDIOBJ oldBmp = SelectObject(g_ppDC[pl], g_ppBmp[pl]);
    uint32_t *bits = g_ppBits[pl];

    // 1. Visual Pings (Ctrl+Alt+Click, 2.5s): AA ease-out waves + center dot with thin ring + Option 1 Segoe UI pill (no [!], no cross)
    if (hasPings) {
        EnterCriticalSection(&g_netTextLock);
        for (i = 0; i < g_nFxPings; i++) {
            FxPing *pg = &g_fxPings[i];
            DWORD dt = now - pg->at;
            int sx, sy;
            if (pg->pl != pl || pg->ctx != ctx || dt >= pg->dur) continue;
            sx = (int)(pg->x / g.tpp) - g.hs;
            if (!pl) sy = (int)(((double)g.topkey - pg->y / 100.0) * g.keyh) - g.vs;
            else {
                int t = pg->y / 100, top, hh;
                if (t < 1 || t > PL_TRK_MAX || !trk_rows(g.arr, t, &top, &hh)) continue;
                sy = top - g.vs + hh * (pg->y % 100) / 100;
            }
            if (sx < -60 || sy < -60 || sx > W + 60 || sy > H + 60) continue;

            float frac = (float)dt / (float)pg->dur;
            float fadeAll = frac > 0.72f ? (1.0f - (frac - 0.72f) / 0.28f) : 1.0f;
            if (fadeAll < 0.0f) fadeAll = 0.0f;

            // Two staggered expanding ease-out rings
            for (int wave = 0; wave < 2; wave++) {
                DWORD wdt = (dt + (wave ? 450 : 0)) % 950;
                float p = (float)wdt / 950.0f;
                float ease = 1.0f - (1.0f - p) * (1.0f - p);
                float rad = 8.0f + ease * 36.0f;
                int a = (int)((1.0f - p) * fadeAll * 215.0f);
                if (a > 2) pp_stroke_ring_aa(bits, W, H, (float)sx, (float)sy, rad, 1.8f, pg->c, a);
            }

            // Center dot + thin ring in author color (no thick cross)
            int coreA = (int)(fadeAll * 245.0f);
            pp_stroke_ring_aa(bits, W, H, (float)sx, (float)sy, 7.5f, 1.4f, pg->c, (int)(fadeAll * 210.0f));
            pp_fill_circle_aa(bits, W, H, (float)sx, (float)sy, 3.6f, pg->c, coreA);

            // Option 1 Segoe UI pill: #1C2127 bg, #3B4450 1px border, colored dot + author name (no [!])
            wchar_t wby[64];
            SIZE ts = { 48, 14 };
            MultiByteToWideChar(CP_UTF8, 0, pg->by, -1, wby, 64);
            HGDIOBJ of = SelectObject(g_ppDC[pl], g_ppMetaFont);
            GetTextExtentPoint32W(g_ppDC[pl], wby, (int)wcslen(wby), &ts);
            SelectObject(g_ppDC[pl], of);

            int pw = ts.cx + 26;
            int ph = 22;
            int px0 = sx - pw / 2;
            int py0 = sy - 16 - ph;
            if (px0 < 6) px0 = 6;
            if (px0 + pw > W - 6) px0 = W - 6 - pw;
            if (py0 < 6) py0 = sy + 16;
            int pillA = (int)(fadeAll * 245.0f);
            pp_fill_roundrect_aa(bits, W, H, px0, py0, px0 + pw, py0 + ph, 6.0f,
                                 RGB(0x1C, 0x21, 0x27), RGB(0x3B, 0x44, 0x50), pillA, 0, 0);
            pp_fill_circle_aa(bits, W, H, (float)(px0 + 10), (float)(py0 + ph / 2), 3.2f, pg->c, pillA);
            pp_draw_card_text(g_ppDC[pl], bits, W, H, g_ppMetaFont,
                              px0 + 18, py0 + 3, pw - 22, ph - 6, wby, RGB(0xF0, 0xF2, 0xF5), pillA);
        }
        LeaveCriticalSection(&g_netTextLock);
    }

    // 2. Sticky Notes / Pins (Ctrl+Alt+N): 10px AA dot + 1.5px #1C2127 ring; Option 1 hover card with 3px accent bar & integrated X
    if (nNotes > 0) {
        POINT mpt = { -9999, -9999 };
        int hoverIdx = -1, hoverSx = 0, hoverSy = 0, bestDist2 = 28 * 28;
        int prevIdx = -1, prevSx = 0, prevSy = 0;
        if (GetCursorPos(&mpt)) {
            POINT org = { g.L, g.T };
            ClientToScreen(g.h, &org);
            mpt.x -= org.x; mpt.y -= org.y;
        }

        for (i = 0; i < nNotes; i++) {
            FlimNoteDraw *nt = &notes[i];
            int sx, sy, dx, dy, d2;
            if (nt->pl != pl || nt->p != ctx) continue;
            sx = (int)(nt->x / g.tpp) - g.hs;
            if (!pl) sy = (int)(((double)g.topkey - nt->y / 100.0) * g.keyh) - g.vs;
            else {
                int t = nt->y / 100, top, hh;
                if (t < 1 || t > PL_TRK_MAX || !trk_rows(g.arr, t, &top, &hh)) continue;
                sy = top - g.vs + hh * (nt->y % 100) / 100;
            }
            if (sx < -20 || sy < -20 || sx > W + 20 || sy > H + 20) continue;

            // Closed pin: 10px diameter (r=5.0) in author color + 1.5px #1C2127 outer ring
            pp_fill_circle_aa(bits, W, H, (float)sx, (float)sy, 6.5f, RGB(0x1C, 0x21, 0x27), 245);
            pp_fill_circle_aa(bits, W, H, (float)sx, (float)sy, 5.0f, nt->color, 255);

            if (nt->id == g_noteHoverId[pl]) { prevIdx = i; prevSx = sx; prevSy = sy; }
            dx = mpt.x - sx; dy = mpt.y - sy;
            d2 = dx * dx + dy * dy;
            if (d2 <= bestDist2) { bestDist2 = d2; hoverIdx = i; hoverSx = sx; hoverSy = sy; }
        }

        if (hoverIdx < 0 && prevIdx >= 0 && !IsRectEmpty(&g_noteTipRc[pl])) {
            RECT keepRc = g_noteTipRc[pl];
            InflateRect(&keepRc, 12, 14);
            if (PtInRect(&keepRc, mpt)) { hoverIdx = prevIdx; hoverSx = prevSx; hoverSy = prevSy; }
        }

        if (hoverIdx >= 0) {
            FlimNoteDraw *nt = &notes[hoverIdx];
            // Subtle highlight ring around hovered pin
            pp_stroke_ring_aa(bits, W, H, (float)hoverSx, (float)hoverSy, 8.5f, 1.4f, nt->color, 220);

            char meta[80];
            wchar_t wmeta[80], wbody[160];
            if (nt->time[0]) sprintf_s(meta, sizeof(meta), "%s \xC2\xB7 %s", nt->by, nt->time);
            else strncpy_s(meta, sizeof(meta), nt->by, _TRUNCATE);
            MultiByteToWideChar(CP_UTF8, 0, meta, -1, wmeta, 80);
            MultiByteToWideChar(CP_UTF8, 0, nt->text, -1, wbody, 160);

            SIZE sm = { 60, 13 }, sb = { 90, 16 };
            HGDIOBJ of = SelectObject(g_ppDC[pl], g_ppMetaFont);
            GetTextExtentPoint32W(g_ppDC[pl], wmeta, (int)wcslen(wmeta), &sm);
            SelectObject(g_ppDC[pl], g_ppBodyFont);
            GetTextExtentPoint32W(g_ppDC[pl], wbody, (int)wcslen(wbody), &sb);
            SelectObject(g_ppDC[pl], of);

            int textW = sm.cx + (nt->canDel ? 22 : 0);
            if (sb.cx > textW) textW = sb.cx;
            if (textW < 96) textW = 96;
            if (textW > 260) textW = 260;
            int cw = textW + 22; // 3px accent bar + padding
            int ch = 44;
            int cx0 = hoverSx - cw / 2;
            int cy0 = hoverSy - 12 - ch;
            if (cx0 < 6) cx0 = 6;
            if (cx0 + cw > W - 6) cx0 = W - 6 - cw;
            if (cx0 < 6) cx0 = 6;
            if (cy0 < 6) cy0 = hoverSy + 14;

            pp_fill_roundrect_aa(bits, W, H, cx0, cy0, cx0 + cw, cy0 + ch, 6.0f,
                                 RGB(0x1C, 0x21, 0x27), RGB(0x3B, 0x44, 0x50), 252, nt->color, 3);
            pp_draw_card_text(g_ppDC[pl], bits, W, H, g_ppMetaFont,
                              cx0 + 11, cy0 + 5, cw - (nt->canDel ? 34 : 18), 15, wmeta, RGB(0x9A, 0xA5, 0xB4), 252);
            pp_draw_card_text(g_ppDC[pl], bits, W, H, g_ppBodyFont,
                              cx0 + 11, cy0 + 21, cw - 18, 18, wbody, RGB(0xF0, 0xF2, 0xF5), 252);

            g_noteHoverId[pl] = nt->id;
            SetRect(&g_noteTipRc[pl], cx0, cy0, cx0 + cw, cy0 + ch);
            if (nt->canDel) {
                POINT org = { g.L, g.T };
                ClientToScreen(g.h, &org);
                int dx0 = cx0 + cw - 20, dy0 = cy0 + 5;
                g_noteDelWantId[pl] = nt->id;
                SetRect(&g_noteDelWantRc[pl], org.x + dx0, org.y + dy0, org.x + dx0 + 16, org.y + dy0 + 16);
            }
        } else {
            g_noteHoverId[pl] = -1;
            SetRectEmpty(&g_noteTipRc[pl]);
        }
    } else {
        g_noteHoverId[pl] = -1;
        SetRectEmpty(&g_noteTipRc[pl]);
    }

    POINT org = { g.L, g.T }, src = { 0, 0 };
    SIZE sz = { W, H };
    BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    ClientToScreen(g.h, &org);
    UpdateLayeredWindow(w, NULL, &org, &sz, g_ppDC[pl], &src, 0, &bf, ULW_ALPHA);
    SelectObject(g_ppDC[pl], oldBmp);
    SetWindowPos(w, overlay_z_after(), org.x, org.y, W, H, SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE);
}

static LRESULT CALLBACK fx_wnd_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_NCHITTEST) return HTTRANSPARENT;
    if (m == WM_ERASEBKGND) return 1;
    if (m == WM_PAINT) {
        int pl = (int)(intptr_t)GetWindowLongPtrW(h, GWLP_USERDATA);
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        EdGeom g;
        DWORD now = GetTickCount();
        int ctx = pl ? cur_arr() : cur_pat();
        int i, W, H;
        GetClientRect(h, &rc);
        W = rc.right; H = rc.bottom;
        if (W <= 0 || H <= 0 || !ed_geom(pl, &g)) { EndPaint(h, &ps); return 0; }

        if (!g_fxMemDC[pl] || !g_fxMemBmp[pl] || g_fxMemW[pl] != W || g_fxMemH[pl] != H) {
            if (g_fxMemBmp[pl]) DeleteObject(g_fxMemBmp[pl]);
            if (!g_fxMemDC[pl]) g_fxMemDC[pl] = CreateCompatibleDC(dc);
            g_fxMemBmp[pl] = CreateCompatibleBitmap(dc, W, H);
            g_fxMemW[pl] = W; g_fxMemH[pl] = H;
        }
        HDC mem = g_fxMemDC[pl];
        HGDIOBJ oldBmp = SelectObject(mem, g_fxMemBmp[pl]);
        HBRUSH keyBr = CreateSolidBrush(CUR_KEY);
        HFONT font = cursor_font(100);
        FillRect(mem, &rc, keyBr);
        DeleteObject(keyBr);

        // 0. Phase 2: Unified Locked Zones (click-through overlay + clickable [x] button)
        g_zoneDelWantId[pl] = -1;
        SetRectEmpty(&g_zoneDelWantRc[pl]);
        {
            FlimZoneDraw zones[32];
            int nZones = flim_imgui_get_zones(zones, 32, g_myId, g_isLeader ? 1 : 0);
            POINT mptZ = { -9999, -9999 };
            if (GetCursorPos(&mptZ)) ScreenToClient(h, &mptZ);
            LONG flashId = g_zoneFlashId;
            int flashActive = (flashId > 0 && (LONG)(g_zoneFlashUntil - now) > 0);
            int bestDelDist = 999999;

            for (i = 0; i < nZones; i++) {
                FlimZoneDraw *zn = &zones[i];
                int x0 = 0, x1 = W, y0 = 0, y1 = H;
                if (pl == 1) {
                    if (zn->scope == FLIM_ZONE_PAT || zn->arr != ctx) continue;
                    x0 = (int)(zn->barStart / g.tpp) - g.hs;
                    x1 = (int)(zn->barEnd / g.tpp) - g.hs;
                    if (x1 <= 0 || x0 >= W) continue;
                    if (zn->scope == FLIM_ZONE_PL_RECT) {
                        int tTop = 0, tH = 0, bTop = 0, bH = 0;
                        if (!trk_rows(g.arr, zn->trackStart, &tTop, &tH)) continue;
                        if (!trk_rows(g.arr, zn->trackEnd, &bTop, &bH)) { bTop = tTop; bH = tH; }
                        y0 = tTop - g.vs;
                        y1 = bTop + bH - g.vs;
                        if (y1 <= 0 || y0 >= H) continue;
                    }
                } else {
                    if (zn->scope != FLIM_ZONE_PAT || zn->pat != ctx) continue;
                    x0 = 2; x1 = W - 2; y0 = 2; y1 = H - 2;
                }
                int cx0 = x0 < 0 ? 0 : x0;
                int cx1 = x1 > W ? W : x1;
                int cy0 = y0 < 0 ? 0 : y0;
                int cy1 = y1 > H ? H : y1;
                if (cx1 <= cx0 + 2 || cy1 <= cy0 + 2) continue;

                int isFlash = (flashActive && zn->id == (int)flashId);
                COLORREF borderClr = isFlash ? RGB(0xFF, 0x55, 0x55)
                                   : (zn->idle ? fx_soft_color(zn->color, RGB(0x60, 0x68, 0x74), 45) : zn->color);

                // Crisp border + top accent strip (translucent fill is rendered by FlimZoneFill with per-pixel alpha)
                {
                    int bw = isFlash ? 3 : (zn->isMine ? 1 : 2);
                    HPEN bp = CreatePen(zn->idle ? PS_DASH : PS_SOLID, bw, borderClr);
                    HBRUSH nb = (HBRUSH)GetStockObject(NULL_BRUSH);
                    HGDIOBJ op = SelectObject(mem, bp), ob = SelectObject(mem, nb);
                    Rectangle(mem, cx0, cy0, cx1, cy1);
                    SelectObject(mem, op); SelectObject(mem, ob);
                    DeleteObject(bp);

                    HBRUSH topBr = CreateSolidBrush(borderClr);
                    RECT topStrip = { cx0, cy0, cx1, cy0 + 5 };
                    FillRect(mem, &topStrip, topBr);
                    DeleteObject(topBr);
                }

                // Tag pill in top-left corner of zone: "Nome · c.X-Y [x]"
                {
                    char lbl[96];
                    wchar_t wlbl[96];
                    SIZE ts;
                    HFONT zf = fx_note_font();
                    HGDIOBJ of = SelectObject(mem, zf);
                    if (zn->scope == FLIM_ZONE_PAT) {
                        sprintf_s(lbl, sizeof(lbl), "%s · Pattern %d%s", zn->ownerName, zn->pat, zn->idle ? " (ociosa)" : "");
                    } else {
                        int b0 = zn->barStart / 384 + 1;
                        int b1 = (zn->barEnd + 383) / 384;
                        if (b1 < b0) b1 = b0;
                        if (zn->scope == FLIM_ZONE_PL_RECT)
                            sprintf_s(lbl, sizeof(lbl), "%s · T%d-%d · c.%d-%d%s", zn->ownerName, zn->trackStart, zn->trackEnd, b0, b1, zn->idle ? " (ociosa)" : "");
                        else
                            sprintf_s(lbl, sizeof(lbl), "%s · c.%d-%d%s", zn->ownerName, b0, b1, zn->idle ? " (ociosa)" : "");
                    }
                    MultiByteToWideChar(CP_UTF8, 0, lbl, -1, wlbl, 96);
                    int n = (int)wcslen(wlbl);
                    GetTextExtentPoint32W(mem, wlbl, n, &ts);
                    int delExtra = zn->canRelease ? 20 : 0;
                    int tw = ts.cx + 14 + delExtra;
                    int th = ts.cy + 6;
                    if (th < 20) th = 20;
                    RECT tr = { cx0 + 4, cy0 + 7, cx0 + 4 + tw, cy0 + 7 + th };
                    if (tr.right > W - 4) { tr.right = W - 4; tr.left = tr.right - tw; if (tr.left < 4) tr.left = 4; }
                    HBRUSH tb = CreateSolidBrush(RGB(0x1C, 0x21, 0x27));
                    HPEN tp = CreatePen(PS_SOLID, 1, borderClr);
                    HGDIOBJ ob = SelectObject(mem, tb), op = SelectObject(mem, tp);
                    RoundRect(mem, tr.left, tr.top, tr.right, tr.bottom, 5, 5);
                    SetBkMode(mem, TRANSPARENT);
                    SetTextColor(mem, RGB(0xE8, 0xEC, 0xF2));
                    TextOutW(mem, tr.left + 7, tr.top + (th - ts.cy) / 2, wlbl, n);
                    SelectObject(mem, ob); SelectObject(mem, op); SelectObject(mem, of);
                    DeleteObject(tb); DeleteObject(tp);

                    if (zn->canRelease) {
                        int dy = tr.top + (th - 16) / 2;
                        RECT delRc = { tr.right - 19, dy, tr.right - 3, dy + 16 };
                        int dx = mptZ.x - (delRc.left + 8);
                        int ddy = mptZ.y - (delRc.top + 8);
                        int dist = dx * dx + ddy * ddy;
                        RECT hitTag = tr;
                        InflateRect(&hitTag, 24, 16);
                        if (PtInRect(&hitTag, mptZ) && dist < bestDelDist) {
                            POINT tl = { delRc.left, delRc.top };
                            ClientToScreen(h, &tl);
                            bestDelDist = dist;
                            g_zoneDelWantId[pl] = zn->id;
                            SetRect(&g_zoneDelWantRc[pl], tl.x, tl.y, tl.x + 16, tl.y + 16);
                        }
                    }
                }
            }

            // Live Ctrl+Alt+Drag preview on Playlist
            if (pl == 1 && g_zoneDrag.active && g_zoneDrag.dragging && g_zoneDrag.arr == ctx) {
                int t0 = g_zoneDrag.startTick < g_zoneDrag.curTick ? g_zoneDrag.startTick : g_zoneDrag.curTick;
                int t1 = g_zoneDrag.startTick > g_zoneDrag.curTick ? g_zoneDrag.startTick : g_zoneDrag.curTick;
                int b0 = (t0 / 384) * 384;
                int b1 = ((t1 + 383) / 384) * 384;
                if (b1 <= b0) b1 = b0 + 384;
                int x0 = (int)(b0 / g.tpp) - g.hs;
                int x1 = (int)(b1 / g.tpp) - g.hs;
                int y0 = 0, y1 = H;
                if (!g_zoneDrag.isRuler) {
                    int tr0 = g_zoneDrag.startTrack < g_zoneDrag.curTrack ? g_zoneDrag.startTrack : g_zoneDrag.curTrack;
                    int tr1 = g_zoneDrag.startTrack > g_zoneDrag.curTrack ? g_zoneDrag.startTrack : g_zoneDrag.curTrack;
                    int top0 = 0, h0 = 0, top1 = 0, h1 = 0;
                    if (trk_rows(g.arr, tr0, &top0, &h0) && trk_rows(g.arr, tr1, &top1, &h1)) {
                        y0 = top0 - g.vs;
                        y1 = top1 + h1 - g.vs;
                    }
                }
                if (x0 < 0) x0 = 0; if (x1 > W) x1 = W;
                if (y0 < 0) y0 = 0; if (y1 > H) y1 = H;
                if (x1 > x0 + 2 && y1 > y0 + 2) {
                    HPEN pp = CreatePen(PS_DASH, 2, g_myColorRgb);
                    HBRUSH nb = (HBRUSH)GetStockObject(NULL_BRUSH);
                    HGDIOBJ op = SelectObject(mem, pp), ob = SelectObject(mem, nb);
                    Rectangle(mem, x0, y0, x1, y1);
                    SelectObject(mem, op); SelectObject(mem, ob);
                    DeleteObject(pp);
                }
            }
        }

        // 0.5 Floating author tags above recently edited/removed glow clusters (1.5 s)
        if (g_visualMode != 2) {
            typedef struct { char by[32]; COLORREF c; int minX, minY, count, ghostOnly; } GlowTag;
            GlowTag tags[8];
            int nTags = 0, ti;
            EnterCriticalSection(&g_netTextLock);
            for (i = 0; i < g_nglow; i++) {
                Glow *e = &g_glow[i];
                DWORD age = now - e->at;
                if (e->pl != pl || e->ctx != ctx || age >= GLOW_TAG_MS || !e->by[0]) continue;
                int x0 = (int)(e->x0 / g.tpp) - g.hs;
                int y0;
                if (!pl) y0 = (int)(((double)g.topkey - e->y) * g.keyh) - g.vs;
                else { int top, hh; if (!trk_rows(g.arr, e->y, &top, &hh)) continue; y0 = top - g.vs; }
                if (x0 < -40 || x0 > W + 40 || y0 < -40 || y0 > H + 40) continue;
                for (ti = 0; ti < nTags && strcmp(tags[ti].by, e->by) != 0; ti++) {}
                if (ti == nTags && nTags < 8) {
                    strncpy_s(tags[ti].by, sizeof(tags[ti].by), e->by, _TRUNCATE);
                    tags[ti].c = e->c;
                    tags[ti].minX = x0;
                    tags[ti].minY = y0;
                    tags[ti].count = 1;
                    tags[ti].ghostOnly = e->kind ? 1 : 0;
                    nTags++;
                } else if (ti < nTags) {
                    if (x0 < tags[ti].minX) tags[ti].minX = x0;
                    if (y0 < tags[ti].minY) tags[ti].minY = y0;
                    tags[ti].count++;
                    if (!e->kind) tags[ti].ghostOnly = 0;
                }
            }
            LeaveCriticalSection(&g_netTextLock);
            for (ti = 0; ti < nTags; ti++) {
                char tb[64];
                wchar_t wtb[64];
                SIZE ts;
                if (tags[ti].ghostOnly) sprintf_s(tb, sizeof(tb), "%s \xC2\xB7 apagou", tags[ti].by);
                else if (tags[ti].count > 1) sprintf_s(tb, sizeof(tb), "%s (%d)", tags[ti].by, tags[ti].count);
                else strncpy_s(tb, sizeof(tb), tags[ti].by, _TRUNCATE);
                MultiByteToWideChar(CP_UTF8, 0, tb, -1, wtb, 64);
                HFONT f = fx_note_font();
                HGDIOBJ of = SelectObject(mem, f);
                GetTextExtentPoint32W(mem, wtb, (int)wcslen(wtb), &ts);
                int tx = tags[ti].minX;
                int ty = tags[ti].minY - ts.cy - 6;
                if (tx < 4) tx = 4;
                if (tx + ts.cx + 12 > W - 4) tx = W - ts.cx - 16;
                if (ty < 4) ty = tags[ti].minY + 4;
                HBRUSH bg = CreateSolidBrush(RGB(0x1C, 0x21, 0x27));
                HPEN pen = CreatePen(PS_SOLID, 1, tags[ti].c);
                HGDIOBJ ob = SelectObject(mem, bg), op = SelectObject(mem, pen);
                RoundRect(mem, tx, ty, tx + ts.cx + 12, ty + ts.cy + 4, 5, 5);
                SetBkMode(mem, TRANSPARENT);
                SetTextColor(mem, tags[ti].c);
                TextOutW(mem, tx + 6, ty + 2, wtb, (int)wcslen(wtb));
                SelectObject(mem, ob); SelectObject(mem, op); SelectObject(mem, of);
                DeleteObject(bg); DeleteObject(pen);
            }
        }

        // 1 & 2. Visual Pings and Sticky Notes are rendered on the 32-bit anti-aliased FlimPinPing layer.

        // 3. Ephemeral Cursor Chat bubbles (5.5s, anchored beside peer or self cursor)
        EnterCriticalSection(&g_netTextLock);
        for (i = 0; i < g_nFxCChats; i++) {
            FxCursorChat *cc = &g_fxCChats[i];
            int sx = -9999, sy = -9999, found = 0;
            if (now - cc->at >= FX_CCHAT_MS) continue;
            if (strcmp(cc->id, "__self__") == 0) {
                POINT pt;
                int myCtx = 0, mx = 0, my = 0;
                if (GetCursorPos(&pt) && cur_from_screen(pl, pt, &myCtx, &mx, &my) && myCtx == ctx) {
                    sx = (int)(mx / g.tpp) - g.hs;
                    if (!pl) sy = (int)(((double)g.topkey - my / 100.0) * g.keyh) - g.vs;
                    else {
                        int t = my / 100, top, hh;
                        if (t >= 1 && t <= PL_TRK_MAX && trk_rows(g.arr, t, &top, &hh))
                            sy = top - g.vs + hh * (my % 100) / 100;
                    }
                    found = (sx > -50 && sy > -50);
                }
            } else {
                int j;
                for (j = 0; j < g_ncur; j++) {
                    PeerCursor *c = &g_cur[j];
                    if (strcmp(c->id, cc->id) != 0 || !c->w[0]) continue;
                    if ((c->w[1] == 'l') != pl || c->p != ctx) continue;
                    sx = (int)(c->rx / g.tpp) - g.hs;
                    if (!pl) sy = (int)(((double)g.topkey - c->ry / 100.0) * g.keyh) - g.vs;
                    else {
                        int t = (int)(c->ry + 0.5) / 100, top, hh;
                        if (t >= 1 && t <= PL_TRK_MAX && trk_rows(g.arr, t, &top, &hh))
                            sy = top - g.vs + hh * ((int)(c->ry + 0.5) % 100) / 100;
                    }
                    found = 1;
                    break;
                }
            }
            if (found && sx >= -80 && sy >= -30 && sx <= W + 80 && sy <= H + 30) {
                char line[140];
                wchar_t wline[140];
                sprintf_s(line, sizeof(line), "%s: %s", cc->by, cc->text);
                MultiByteToWideChar(CP_UTF8, 0, line, -1, wline, 140);
                fx_draw_pill(mem, font, sx + 12, sy - 8, wline, cc->c, RGB(0xF0, 0xF2, 0xF5));
            }
        }
        LeaveCriticalSection(&g_netTextLock);

        BitBlt(dc, 0, 0, W, H, mem, 0, 0, SRCCOPY);
        DeleteObject(font);
        SelectObject(mem, oldBmp);
        EndPaint(h, &ps);
        return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

static HWND fx_window(int pl) {
    static int reg = 0;
    if (!reg) {
        WNDCLASSW wc; memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc = fx_wnd_proc; wc.hInstance = g_hinst; wc.lpszClassName = L"FlimFx";
        RegisterClassW(&wc);
        reg = 1;
    }
    if (!g_fxWnd[pl]) {
        g_fxWnd[pl] = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                      L"FlimFx", L"", WS_POPUP, 0, 0, 1, 1, g_mainForm, NULL, g_hinst, NULL);
        if (g_fxWnd[pl]) {
            SetLayeredWindowAttributes(g_fxWnd[pl], CUR_KEY, 180, LWA_COLORKEY | LWA_ALPHA);
            SetWindowLongPtrW(g_fxWnd[pl], GWLP_USERDATA, (LONG_PTR)pl);
        }
    }
    return g_fxWnd[pl];
}

static void fx_paint_ed(int pl, DWORD now) {
    EdGeom g;
    HWND w;
    POINT org = { 0, 0 };
    int ctx = pl ? cur_arr() : cur_pat();
    int i, any = 0;

    EnterCriticalSection(&g_netTextLock);
    for (i = 0; i < g_nFxPings && !any; i++)
        if (g_fxPings[i].pl == pl && g_fxPings[i].ctx == ctx && now - g_fxPings[i].at < g_fxPings[i].dur) any = 1;
    for (i = 0; i < g_nFxCChats && !any; i++)
        if (now - g_fxCChats[i].at < FX_CCHAT_MS) any = 1;
    LeaveCriticalSection(&g_netTextLock);

    if (!any && pl == 1 && g_zoneDrag.active && g_zoneDrag.dragging && g_zoneDrag.arr == ctx) any = 1;
    if (!any) {
        FlimZoneDraw zones[32];
        int nZones = flim_imgui_get_zones(zones, 32, g_myId, g_isLeader ? 1 : 0);
        for (i = 0; i < nZones; i++) {
            if ((pl == 1 && zones[i].scope != FLIM_ZONE_PAT && zones[i].arr == ctx) ||
                (pl == 0 && zones[i].scope == FLIM_ZONE_PAT && zones[i].pat == ctx)) {
                any = 1; break;
            }
        }
    }

    if (!any && g_visualMode != 2) {
        EnterCriticalSection(&g_netTextLock);
        for (i = 0; i < g_nglow; i++) {
            if (g_glow[i].pl == pl && g_glow[i].ctx == ctx && now - g_glow[i].at < GLOW_TAG_MS) { any = 1; break; }
        }
        LeaveCriticalSection(&g_netTextLock);
    }

    if (!any && g_showGridNotes) {
        FlimNoteDraw notes[32];
        int nNotes = flim_imgui_get_notes(notes, 32, g_myId, g_isLeader ? 1 : 0);
        for (i = 0; i < nNotes; i++) if (notes[i].pl == pl && notes[i].p == ctx) { any = 1; break; }
    }

    if (!any || !ed_geom(pl, &g) || g_netState != NET_ON || !g_mainForm || IsIconic(g_mainForm)) {
        if (g_fxWnd[pl] && IsWindowVisible(g_fxWnd[pl])) ShowWindow(g_fxWnd[pl], SW_HIDE);
        return;
    }
    if (!(w = fx_window(pl))) return;
    ClientToScreen(g.h, &org);
    org.x += g.L; org.y += g.T;
    SetWindowPos(w, overlay_z_after(), org.x, org.y, g.W, g.H, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    overlay_clip_for_editor(w, g.h, org.x, org.y, g.W, g.H);
    InvalidateRect(w, NULL, FALSE);
}

static void fx_update(void) {
    DWORD now = GetTickCount();
    int pick = -1;
    zone_fill_update(now);
    fx_paint_ed(0, now);
    fx_paint_ed(1, now);
    pin_ping_update(0, now);
    pin_ping_update(1, now);
    if (g_noteDelWantId[1] > 0) pick = 1;
    else if (g_noteDelWantId[0] > 0) pick = 0;
    if (pick >= 0 && g_netState == NET_ON && g_mainForm && !IsIconic(g_mainForm)) {
        HWND dw = note_del_window();
        if (dw) {
            RECT r = g_noteDelWantRc[pick];
            g_noteDelId = g_noteDelWantId[pick];
            SetWindowPos(dw, overlay_z_after(), r.left, r.top, r.right - r.left, r.bottom - r.top,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
    } else if (g_noteDelWnd && IsWindowVisible(g_noteDelWnd)) {
        g_noteDelId = -1;
        g_noteDelHover = 0;
        ShowWindow(g_noteDelWnd, SW_HIDE);
    }
    {
        int zpick = -1;
        if (g_zoneDelWantId[1] > 0) zpick = 1;
        else if (g_zoneDelWantId[0] > 0) zpick = 0;
        if (zpick >= 0 && g_netState == NET_ON && g_mainForm && !IsIconic(g_mainForm)) {
            EdGeom zg;
            RECT r = g_zoneDelWantRc[zpick];
            POINT cPt = { (r.left + r.right) / 2, (r.top + r.bottom) / 2 };
            HWND hit = WindowFromPoint(cPt);
            int visibleOnEd = ed_geom(zpick, &zg) &&
                              (hit == zg.h || IsChild(zg.h, hit) || is_flim_overlay_wnd(hit));
            if (visibleOnEd) {
                HWND zw = zone_del_window();
                if (zw) {
                    g_zoneDelId = g_zoneDelWantId[zpick];
                    SetWindowPos(zw, overlay_z_after(), r.left, r.top, r.right - r.left, r.bottom - r.top,
                                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
                }
            } else if (g_zoneDelWnd && IsWindowVisible(g_zoneDelWnd)) {
                g_zoneDelId = -1;
                g_zoneDelHover = 0;
                ShowWindow(g_zoneDelWnd, SW_HIDE);
            }
        } else if (g_zoneDelWnd && IsWindowVisible(g_zoneDelWnd)) {
            g_zoneDelId = -1;
            g_zoneDelHover = 0;
            ShowWindow(g_zoneDelWnd, SW_HIDE);
        }
    }
}

// Hooks for the notes / clips code ------------------------------------------------------
// A unit was replaced from outside (remote op / revert): that state is the agreed one.
static void unit_agreed(int isPat, int idx, const unsigned char *d, unsigned n) {
    EnterCriticalSection(&g_ulockLock);
    if (isPat) { if (idx >= 1 && idx < MAX_PAT) ustate_set(&g_patLast[idx], d, n, NOTE_SIZE); }
    else { if (idx >= 0 && idx < META_ARR_MAX) ustate_set(&g_clipLast[idx], d, n, CLIP_SIZE); }
    LeaveCriticalSection(&g_ulockLock);
}
// Baseline (start, project load, structural ops): the current state of every unit is agreed.
// Unlocked, SEH-guarded reads (as the hash scan does); selection bits cleared.
static void units_capture_all(void) {
    int p, arr;
    unsigned i;
    EnterCriticalSection(&g_ulockLock);
    for (p = 1; p < MAX_PAT; p++) {
        __try {
            char *a = pat_notes_arr(p);
            unsigned n = a ? *(unsigned *)(a + NOTES_COUNT) : 0;
            if (n > 1000000) n = 0;
            ustate_set(&g_patLast[p], n ? *(unsigned char **)(a + NOTES_DATA) : NULL, n, NOTE_SIZE);
            for (i = 0; i < n; i++) g_patLast[p].d[(size_t)i * NOTE_SIZE + NOTE_SEL_OFS] &= (unsigned char)~NOTE_SEL_BIT;
        } __except (EXCEPTION_EXECUTE_HANDLER) { g_patLast[p].known = 0; }
    }
    int narr = arr_count();
    for (arr = 0; arr < narr && arr < META_ARR_MAX; arr++) {
        __try {
            char *ca = arr_clips(arr);
            unsigned n = ca ? *(unsigned *)(ca + CLIPS_COUNT) : 0;
            if (n > 200000) n = 0;
            ustate_set(&g_clipLast[arr], n ? *(unsigned char **)(ca + CLIPS_DATA) : NULL, n, CLIP_SIZE);
            for (i = 0; i < n; i++) g_clipLast[arr].d[(size_t)i * CLIP_SIZE + CLIP_SEL_OFS] &= (unsigned char)~CLIP_SEL_BIT;
        } __except (EXCEPTION_EXECUTE_HANDLER) { g_clipLast[arr].known = 0; }
    }
    LeaveCriticalSection(&g_ulockLock);
}

// Diagnostics: which record offsets differ between the clips about to be sent and the last
// agreed list (both masked + sorted like the hash). Main thread.
static void clips_diff_log(const unsigned char *d, unsigned n) {
    unsigned char *a = NULL, *b = NULL;
    unsigned na = 0, i, k;
    unsigned char off[CLIP_SIZE] = { 0 };
    char line[400];
    int o, any = 0, arr = g_clipArr;
    EnterCriticalSection(&g_ulockLock);
    if (arr >= 0 && arr < META_ARR_MAX && g_clipLast[arr].known && g_clipLast[arr].n) {
        na = g_clipLast[arr].n;
        a = (unsigned char *)malloc((size_t)na * CLIP_SIZE);
        if (a) memcpy(a, g_clipLast[arr].d, (size_t)na * CLIP_SIZE);
    }
    LeaveCriticalSection(&g_ulockLock);
    o = sprintf_s(line, sizeof(line), "DIFF clips %u -> %u:", na, n);
    if (a && na == n && n) {
        b = (unsigned char *)malloc((size_t)n * CLIP_SIZE);
        memcpy(b, d, (size_t)n * CLIP_SIZE);
        clips_fnv(a, na); clips_fnv(b, n);                 // mask + sort both the same way
        for (i = 0; i < n; i++)
            for (k = 0; k < CLIP_SIZE; k++)
                if (a[(size_t)i * CLIP_SIZE + k] != b[(size_t)i * CLIP_SIZE + k]) off[k] = 1;
        for (k = 0; k < CLIP_SIZE && o < (int)sizeof(line) - 8; k++)
            if (off[k]) { o += sprintf_s(line + o, sizeof(line) - o, " %02x", k); any = 1; }
        if (!any) sprintf_s(line + o, sizeof(line) - o, " identical");
    }
    logmsg("%s", line);
    free(a); free(b);
}

// ---- finer units: a pattern's notes per rack channel, an arrangement's clips per playlist track ----
// Two people writing different instruments of one pattern (or on different playlist tracks) don't
// collide: a change locks, sends and replaces only its group ("pat:<p>:<channel>",
// "clips:<arr>:<track field>"); a remote group replaces only that group here, and unsent local edits
// in other groups are kept and sent. Groups: note record +6 (rack channel), clip record +12 (track).
#define GRP_MAX      512
static int g_grpOfs, g_grpSize;                 // qsort context (main thread only)

static unsigned grp_of(const unsigned char *r, int isPat) { return *(const uint16_t *)(r + (isPat ? NOTE_GRP_OFS : CLIP_GRP_OFS)); }

// Record order / equality ignoring a clip's per-instance id (FL's own numbering, differs per side).
static int rec_cmp(const void *x, const void *y, size_t sz) {
    int r;
    if (sz != CLIP_SIZE) return memcmp(x, y, sz);
    if ((r = memcmp(x, y, CLIP_ID_OFS)) != 0) return r;
    return memcmp((const char *)x + CLIP_ID_OFS + 4, (const char *)y + CLIP_ID_OFS + 4, sz - CLIP_ID_OFS - 4);
}

static int grp_cmp(const void *x, const void *y) {
    uint16_t a = *(const uint16_t *)((const char *)x + g_grpOfs), b = *(const uint16_t *)((const char *)y + g_grpOfs);
    if (a != b) return a < b ? -1 : 1;
    return rec_cmp(x, y, (size_t)g_grpSize);
}

// Copy without selection bits, sorted by group, then bytes (clip ids kept: FL needs them; compares skip them). NULL if n == 0.
static unsigned char *grp_sorted(const unsigned char *d, unsigned n, int isPat) {
    size_t sz = isPat ? NOTE_SIZE : CLIP_SIZE;
    unsigned i;
    unsigned char *c;
    if (!n || !d) return NULL;
    c = (unsigned char *)malloc((size_t)n * sz);
    memcpy(c, d, (size_t)n * sz);
    for (i = 0; i < n; i++) {
        unsigned char *r = c + (size_t)i * sz;
        if (isPat) r[NOTE_SEL_OFS] &= (unsigned char)~NOTE_SEL_BIT;
        else r[CLIP_SEL_OFS] &= (unsigned char)~CLIP_SEL_BIT;
    }
    g_grpOfs = isPat ? NOTE_GRP_OFS : CLIP_GRP_OFS; g_grpSize = (int)sz;
    qsort(c, n, sz, grp_cmp);
    return c;
}

// Groups whose records differ between two grp_sorted lists.
static int grp_changed(const unsigned char *L, unsigned nl, const unsigned char *G, unsigned ng, int isPat, uint16_t *out, int cap) {
    size_t sz = isPat ? NOTE_SIZE : CLIP_SIZE;
    unsigned i = 0, j = 0;
    int k = 0;
    while (i < nl || j < ng) {
        unsigned gl = i < nl ? grp_of(L + i * sz, isPat) : 0x10000, gg = j < ng ? grp_of(G + j * sz, isPat) : 0x10000;
        unsigned g = gl < gg ? gl : gg, i2 = i, j2 = j;
        while (i2 < nl && grp_of(L + i2 * sz, isPat) == g) i2++;
        while (j2 < ng && grp_of(G + j2 * sz, isPat) == g) j2++;
        int diff = i2 - i != j2 - j;
        unsigned q;
        for (q = 0; !diff && q < i2 - i; q++) diff = rec_cmp(L + (i + q) * sz, G + (j + q) * sz, sz) != 0;
        if (diff && k < cap) out[k++] = (uint16_t)g;
        i = i2; j = j2;
    }
    return k;
}

static int grp_in(unsigned g, const uint16_t *s, int n) { int i; for (i = 0; i < n; i++) if (s[i] == g) return 1; return 0; }

// Append the records of src whose group is (in = 1) / is not (in = 0) in s to *dst (realloc'd).
static void grp_take(unsigned char **dst, unsigned *nd, const unsigned char *src, unsigned n, int isPat, const uint16_t *s, int ns, int in) {
    size_t sz = isPat ? NOTE_SIZE : CLIP_SIZE;
    unsigned i;
    for (i = 0; i < n; i++) {
        const unsigned char *r = src + (size_t)i * sz;
        if (grp_in(grp_of(r, isPat), s, ns) != in) continue;
        *dst = (unsigned char *)realloc(*dst, (size_t)(*nd + 1) * sz);
        memcpy(*dst + (size_t)*nd * sz, r, sz);
        (*nd)++;
    }
}

// The user's last click / key went to the playlist, recently.
#define PL_INPUT_RECENT_MS 3000
static int user_in_playlist(void) {
    HWND h = g_focusHwnd;
    wchar_t t[64];
    if (!g_lastInput || GetTickCount() - g_lastInput > PL_INPUT_RECENT_MS) return 0;
    while (h && h != g_mainForm && !is_fl_form(h)) h = GetParent(h);
    if (!h || h == g_mainForm) return 0;
    InternalGetWindowText(h, t, 64);
    return wcsstr(t, L"Playlist") != NULL;
}

// Clip groups that changed only in their length field (+8): FL stretches the clips of a pattern
// when the pattern grows (a note past its end), on every side at once. Not an edit unless the user
// is working in the playlist: those groups are dropped from ch[] (they become agreed as they are).
static int clips_drop_derived(const unsigned char *L, unsigned nl, const unsigned char *G, unsigned ng, uint16_t *ch, int nc) {
    unsigned char *l2 = NULL, *g2 = NULL;
    unsigned i;
    uint16_t real[GRP_MAX];
    int nr, k, o = 0;
    if (nl) { l2 = (unsigned char *)malloc((size_t)nl * CLIP_SIZE); memcpy(l2, L, (size_t)nl * CLIP_SIZE); }
    if (ng) { g2 = (unsigned char *)malloc((size_t)ng * CLIP_SIZE); memcpy(g2, G, (size_t)ng * CLIP_SIZE); }
    for (i = 0; i < nl; i++) memset(l2 + (size_t)i * CLIP_SIZE + 8, 0, 4);
    for (i = 0; i < ng; i++) memset(g2 + (size_t)i * CLIP_SIZE + 8, 0, 4);
    g_grpOfs = CLIP_GRP_OFS; g_grpSize = CLIP_SIZE;
    if (nl) qsort(l2, nl, CLIP_SIZE, grp_cmp);
    if (ng) qsort(g2, ng, CLIP_SIZE, grp_cmp);
    nr = grp_changed(l2, nl, g2, ng, 0, real, GRP_MAX);
    for (k = 0; k < nc; k++)
        if (grp_in(ch[k], real, nr)) ch[o++] = ch[k];
        else logmsg("CLIPS track group %u: only clip lengths moved (pattern grew), not sent", ch[k]);
    free(l2); free(g2);
    return o;
}

static void grp_key(char *key, int cap, int isPat, int idx, unsigned g) {
    if (isPat) sprintf_s(key, cap, "pat:%d:%u", idx, g); else sprintf_s(key, cap, "clips:%d:%u", idx, g);
}

static unsigned char *agreed_copy(int isPat, int idx, unsigned *n) {
    unsigned char *d = NULL;
    size_t sz = isPat ? NOTE_SIZE : CLIP_SIZE;
    *n = 0;
    if (isPat && (idx < 1 || idx >= MAX_PAT)) return NULL;
    if (!isPat && (idx < 0 || idx >= META_ARR_MAX)) return NULL;
    UState *s = isPat ? &g_patLast[idx] : &g_clipLast[idx];
    EnterCriticalSection(&g_ulockLock);
    if (s->known && s->n) {
        *n = s->n;
        d = (unsigned char *)malloc((size_t)s->n * sz);
        if (d) memcpy(d, s->d, (size_t)s->n * sz);
        else *n = 0;
    }
    LeaveCriticalSection(&g_ulockLock);
    return d;
}

static uint64_t grp_hash(unsigned char *d, unsigned n, int isPat) {
    if (!n) return 0;
    if (isPat) return notes_fnv(d, n);
    return clips_fnv(d, n);                       // sorts d in place (fine: a private copy)
}

static int zone_check_pat(int pat, FlimZoneDraw *hitOut) {
    FlimZoneDraw zones[32];
    int n = flim_imgui_get_zones(zones, 32, g_myId, g_isLeader ? 1 : 0);
    int i;
    for (i = 0; i < n; i++) {
        if (!zones[i].isMine && zones[i].scope == FLIM_ZONE_PAT && zones[i].pat == pat) {
            if (hitOut) *hitOut = zones[i];
            return 1;
        }
    }
    return 0;
}

static int zone_check_clip(int arr, unsigned grp, int t0, int t1, FlimZoneDraw *hitOut) {
    FlimZoneDraw zones[32];
    int n = flim_imgui_get_zones(zones, 32, g_myId, g_isLeader ? 1 : 0);
    int trk = 500 - (int)grp;
    int i;
    for (i = 0; i < n; i++) {
        if (zones[i].isMine || zones[i].scope == FLIM_ZONE_PAT || zones[i].arr != arr) continue;
        if (zones[i].scope == FLIM_ZONE_PL_RECT && (trk < zones[i].trackStart || trk > zones[i].trackEnd)) continue;
        if (t0 < t1) {
            if (t0 < zones[i].barEnd && t1 > zones[i].barStart) {
                if (hitOut) *hitOut = zones[i];
                return 1;
            }
        } else {
            if (t0 >= zones[i].barStart && t0 < zones[i].barEnd) {
                if (hitOut) *hitOut = zones[i];
                return 1;
            }
        }
    }
    return 0;
}

static void zone_flash_hint(const FlimZoneDraw *hit) {
    char hb[128];
    if (!hit) return;
    InterlockedExchange(&g_zoneFlashId, hit->id);
    g_zoneFlashUntil = GetTickCount() + 650;
    sprintf_s(hb, sizeof(hb), "Bloqueado: zona travada por %s", hit->ownerName[0] ? hit->ownerName : "outro participante");
    fl_hint(hb);
}

// Main thread: our pattern / arrangement changed (cur = FL's records now). Sends each changed group
// under its own lock; groups someone else holds are put back to the agreed state.
// fixup = 1: right after a remote apply (FL finishing it): length-only changes are absorbed even while
// the user works in the playlist; real edits made in that moment still go out.
static void grp_local_change(int isPat, int idx, const unsigned char *cur, unsigned n, int fixup) {
    size_t sz = isPat ? NOTE_SIZE : CLIP_SIZE;
    unsigned ng = 0, nm = 0, nagr = 0, i;
    unsigned char *G = agreed_copy(isPat, idx, &ng);
    unsigned char *Ls = grp_sorted(cur, n, isPat), *Gs = grp_sorted(G, ng, isPat), *agr = NULL;
    uint16_t ch[GRP_MAX], held[GRP_MAX], sent[GRP_MAX];
    int nc = grp_changed(Ls, n, Gs, ng, isPat, ch, GRP_MAX), nh = 0, ns = 0, k;
    int zoneBlocked = 0;
    FlimZoneDraw zoneHit;
    memset(&zoneHit, 0, sizeof(zoneHit));
    free(G);
    if (isPat && nc > 0 && zone_check_pat(idx, &zoneHit)) {
        zone_flash_hint(&zoneHit);
        notes_apply(idx, Gs, ng);
        g_patHash[idx] = grp_hash(Gs, ng, 1);
        logmsg("ZONE pat:%d held by %s: local change reverted", idx, zoneHit.ownerName);
        free(Ls); free(Gs);
        return;
    }
    uint16_t take[GRP_MAX];                       // groups whose local records become agreed
    int nt = 0, nall = nc;
    memcpy(take, ch, sizeof(uint16_t) * (size_t)nc);
    if (!isPat && nc && (fixup || !user_in_playlist())) nc = clips_drop_derived(Ls, n, Gs, ng, ch, nc);
    // Structural playlist shift (Insert one / Clone / Delete / Move track / Consolidate group):
    // send one atomic clips.set instead of dozens of separate clips.part ops so a single peer lock
    // cannot tear the arrangement in half (unless a peer zone covers this arrangement).
    if (!isPat && nc >= 6) {
        int anyPeerZone = 0, zi;
        FlimZoneDraw zones[32];
        int nz = flim_imgui_get_zones(zones, 32, g_myId, g_isLeader ? 1 : 0);
        for (zi = 0; zi < nz; zi++) {
            if (!zones[zi].isMine && zones[zi].scope != FLIM_ZONE_PAT && zones[zi].arr == idx) { anyPeerZone = 1; break; }
        }
        if (!anyPeerZone) {
            size_t cap = 160 + ((size_t)n * CLIP_SIZE + 2) / 3 * 4;
            char *m = (char *)malloc(cap);
            if (m) {
                int o = sprintf_s(m, cap, "{\"t\":\"op\",\"op\":{\"kind\":\"clips.set\",\"arr\":%d,\"data\":\"", idx);
                b64enc(Ls ? Ls : (const unsigned char *)"", (int)(n * CLIP_SIZE), m + o);
                strcat_s(m, cap, "\"}}");
                ws_send(m);
                free(m);
                logmsg("CLIPS sent atomic clips.set arrangement %d (%u records, %d track groups changed)", idx, n, nc);
            }
            EnterCriticalSection(&g_ulockLock);
            if (idx >= 0 && idx < META_ARR_MAX) ustate_set(&g_clipLast[idx], Ls, n, CLIP_SIZE);
            LeaveCriticalSection(&g_ulockLock);
            g_clipHash = grp_hash(Ls, n, 0);
            free(Ls); free(Gs);
            return;
        }
    }
    for (k = 0; k < nall; k++) if (!grp_in(take[k], ch, nc)) take[nt++] = take[k];   // derived: as they are
    for (k = 0; k < nc; k++) {
        char key[40];
        int already;
        if (!isPat) {
            unsigned char *pNew = NULL, *pOld = NULL;
            unsigned nNew = 0, nOld = 0, ci;
            int zt0 = INT_MAX, zt1 = 0;
            FlimZoneDraw zh;
            grp_take(&pNew, &nNew, Ls, n, 0, &ch[k], 1, 1);
            grp_take(&pOld, &nOld, Gs, ng, 0, &ch[k], 1, 1);
            for (ci = 0; ci < nNew; ci++) {
                const unsigned char *r = pNew + (size_t)ci * CLIP_SIZE;
                int pos = *(const int32_t *)(r + 0), len = *(const int32_t *)(r + 8);
                if (len < 1) len = 1;
                if (pos < zt0) zt0 = pos;
                if (pos + len > zt1) zt1 = pos + len;
            }
            for (ci = 0; ci < nOld; ci++) {
                const unsigned char *r = pOld + (size_t)ci * CLIP_SIZE;
                int pos = *(const int32_t *)(r + 0), len = *(const int32_t *)(r + 8);
                if (len < 1) len = 1;
                if (pos < zt0) zt0 = pos;
                if (pos + len > zt1) zt1 = pos + len;
            }
            free(pNew); free(pOld);
            if (zt0 < zt1 && zone_check_clip(idx, ch[k], zt0, zt1, &zh)) {
                held[nh++] = ch[k];
                if (!zoneBlocked) { zoneBlocked = 1; zoneHit = zh; }
                continue;
            }
        }
        grp_key(key, sizeof(key), isPat, idx, ch[k]);
        if (ulock_local(key, &already)) sent[ns++] = ch[k]; else held[nh++] = ch[k];
    }
    for (k = 0; k < ns; k++) {                    // one op per group: the server checks its key
        unsigned char *part = NULL;
        unsigned np = 0;
        char key[40], *m;
        size_t cap;
        int o;
        int t0 = INT_MAX, t1 = 0;
        grp_take(&part, &np, Ls, n, isPat, &sent[k], 1, 1);
        if (!isPat) {
            unsigned char *oldPart = NULL;
            unsigned nOld = 0, ci;
            grp_take(&oldPart, &nOld, Gs, ng, 0, &sent[k], 1, 1);
            for (ci = 0; ci < np; ci++) {
                const unsigned char *r = part + (size_t)ci * CLIP_SIZE;
                int pos = *(const int32_t *)(r + 0);
                int len = *(const int32_t *)(r + 8);
                if (len < 1) len = 1;
                if (pos < t0) t0 = pos;
                if (pos + len > t1) t1 = pos + len;
            }
            for (ci = 0; ci < nOld; ci++) {
                const unsigned char *r = oldPart + (size_t)ci * CLIP_SIZE;
                int pos = *(const int32_t *)(r + 0);
                int len = *(const int32_t *)(r + 8);
                if (len < 1) len = 1;
                if (pos < t0) t0 = pos;
                if (pos + len > t1) t1 = pos + len;
            }
            free(oldPart);
        }
        grp_key(key, sizeof(key), isPat, idx, sent[k]);
        cap = 200 + ((size_t)np * sz + 2) / 3 * 4;
        m = (char *)malloc(cap);
        if (!isPat && t0 < t1) {
            o = sprintf_s(m, cap, "{\"t\":\"op\",\"op\":{\"kind\":\"clips.part\",\"key\":\"%s\",\"arr\":%d,\"grp\":%u,\"t0\":%d,\"t1\":%d,\"data\":\"",
                          key, idx, sent[k], t0, t1);
        } else {
            o = sprintf_s(m, cap, "{\"t\":\"op\",\"op\":{\"kind\":\"%s\",\"key\":\"%s\",\"%s\":%d,\"grp\":%u,\"data\":\"",
                          isPat ? "notes.part" : "clips.part", key, isPat ? "pat" : "arr", idx, sent[k]);
        }
        b64enc(part ? part : (const unsigned char *)"", (int)(np * sz), m + o);
        strcat_s(m, cap, "\"}}");
        ws_send(m);
        free(m); free(part);
        logmsg("%s sent %s %d group %u (%u records)", isPat ? "NOTES" : "CLIPS", isPat ? "pattern" : "arrangement", idx, sent[k], np);
    }
    // agreed now: the agreed records of unchanged and held groups + ours of the groups we sent (or derived)
    for (k = 0; k < ns; k++) take[nt++] = sent[k];
    grp_take(&agr, &nagr, Gs, ng, isPat, take, nt, 0);
    grp_take(&agr, &nagr, Ls, n, isPat, take, nt, 1);
    EnterCriticalSection(&g_ulockLock);
    if (isPat) ustate_set(&g_patLast[idx], agr, nagr, NOTE_SIZE);
    else if (idx >= 0 && idx < META_ARR_MAX) ustate_set(&g_clipLast[idx], agr, nagr, CLIP_SIZE);
    LeaveCriticalSection(&g_ulockLock);
    if (nh) {
        // someone else is editing these groups: ours go back to the agreed records
        unsigned char *back = NULL;
        unsigned nb = 0;
        char key[40];
        grp_take(&back, &nb, Ls, n, isPat, held, nh, 0);
        grp_take(&back, &nb, Gs, ng, isPat, held, nh, 1);
        if (isPat) notes_apply(idx, back, nb); else clips_apply(idx, back, nb);
        EnterCriticalSection(&g_ulockLock);       // the apply stored "back" as agreed: put the real one back
        if (isPat) ustate_set(&g_patLast[idx], agr, nagr, NOTE_SIZE);
        else if (idx >= 0 && idx < META_ARR_MAX) ustate_set(&g_clipLast[idx], agr, nagr, CLIP_SIZE);
        grp_key(key, sizeof(key), isPat, idx, held[0]);
        ULock *l = ulock_get(key, 0);
        if (l) hint_locked(l);
        LeaveCriticalSection(&g_ulockLock);
        if (zoneBlocked) zone_flash_hint(&zoneHit);
        logmsg("LOCK %s held by another user: local change reverted (%d group%s)", key, nh, nh > 1 ? "s" : "");
        free(back);
    }
    {   // what is sent / agreed now is the new reference for the change scan
        unsigned nn = 0;
        unsigned char *now = isPat ? notes_copy(idx, &nn) : clips_copy(idx, &nn);
        uint64_t h = grp_hash(now, nn, isPat);
        if (isPat) g_patHash[idx] = h; else g_clipHash = h;
        free(now);
    }
    free(Ls); free(Gs); free(agr);
    (void)i; (void)nm;
}

// Main thread: a remote group arrived (recs = all its records). Replaces that group only.
static void grp_remote_apply(int isPat, int idx, unsigned g, const unsigned char *recs, unsigned n) {
    size_t sz = isPat ? NOTE_SIZE : CLIP_SIZE;
    unsigned nc = 0, ng = 0, nm = 0, nagr = 0;
    unsigned char *cur = isPat ? notes_copy(idx, &nc) : clips_copy(idx, &nc);
    unsigned char *G = agreed_copy(isPat, idx, &ng);
    unsigned char *Ls = grp_sorted(cur, nc, isPat), *Gs = grp_sorted(G, ng, isPat), *Rs = grp_sorted(recs, n, isPat);
    unsigned char *merged = NULL, *agr = NULL;
    uint16_t one = (uint16_t)g, ch[GRP_MAX];
    int nch = grp_changed(Ls, nc, Gs, ng, isPat, ch, GRP_MAX);
    char key[40];
    free(cur); free(G);
    grp_key(key, sizeof(key), isPat, idx, g);
    if (grp_in(g, ch, nch)) hint_if_held(key);    // our unsent edit of this group is replaced
    glow_changed(isPat, idx, g, Ls, nc, Rs, n);   // what they changed glows in their color
    grp_take(&merged, &nm, Ls, nc, isPat, &one, 1, 0);
    grp_take(&merged, &nm, Rs, n, isPat, &one, 1, 1);
    grp_take(&agr, &nagr, Gs, ng, isPat, &one, 1, 0);
    grp_take(&agr, &nagr, Rs, n, isPat, &one, 1, 1);
    if (isPat) notes_apply(idx, merged, nm); else clips_apply(idx, merged, nm);
    EnterCriticalSection(&g_ulockLock);
    if (isPat) ustate_set(&g_patLast[idx], agr, nagr, NOTE_SIZE);
    else if (idx >= 0 && idx < META_ARR_MAX) ustate_set(&g_clipLast[idx], agr, nagr, CLIP_SIZE);
    LeaveCriticalSection(&g_ulockLock);
    if (nch > (grp_in(g, ch, nch) ? 1 : 0)) {
        // unsent local edits in other groups survived the merge: let the change scan send them
        uint64_t h = grp_hash(agr, nagr, isPat);
        if (isPat) { g_patHash[idx] = h; g_patChangedAt[idx] = GetTickCount(); }
        else { g_clipHash = h; g_clipChangedAt = GetTickCount(); g_clipRebaseUntil = 0; }
    }
    logmsg("%s applied %s %d group %u (%u records, %u in all)", isPat ? "NOTES" : "CLIPS", isPat ? "pattern" : "arrangement", idx, g, n, nm);
    free(Ls); free(Gs); free(Rs); free(merged); free(agr);
}

// ---- note merge mode (the host's choice; the server tells everyone in the welcome) ----
// Instead of locking a pattern + channel, every note has an identity and both people's edits are
// kept (flim_notes_crdt.h). A local edit goes out as a delta (new notes + observed removals,
// "notes.merge"); a remote delta is merged after our own unsent edits got their identities. Each
// pattern's state starts from a seed every side computes the same way from the same notes (scope =
// hash of them). The host sends its full state on join; if a merge ever fails (different seed,
// size cap), the host re-sends that pattern's full state to everyone ("notes.mergefull").
static FncState g_fnc[MAX_PAT];
static CRITICAL_SECTION g_fncLock;

static int fnc_new_id(unsigned char out[16]) {
    int i, nz = 0;
    if (BCryptGenRandom(NULL, out, 16, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return 0;
    for (i = 0; i < 16; i++) nz |= out[i];
    return nz != 0;
}

static void fnc_scope_of(const unsigned char *notes, unsigned n, unsigned char scope[16]) {
    uint64_t a = fnv64(notes ? notes : (const unsigned char *)"", (size_t)n * NOTE_SIZE), b = fnv_add(a ^ 0x9e3779b97f4a7c15ull, "flim-notes", 10);
    memcpy(scope, &a, 8); memcpy(scope + 8, &b, 8);
}

// Seed pattern p from these notes (selection bits cleared here). Caller holds g_fncLock.
static int fnc_seed_notes(int p, const unsigned char *d, unsigned n) {
    unsigned char *c = n ? (unsigned char *)malloc((size_t)n * NOTE_SIZE) : NULL, scope[16];
    int r;
    if (n) { memcpy(c, d, (size_t)n * NOTE_SIZE); notes_clear_sel(c, n); qsort(c, n, NOTE_SIZE, fnc_notecmp); }
    fnc_scope_of(c, n, scope);
    r = fnc_seed(&g_fnc[p], c, n, scope);
    free(c);
    return r;
}

// Everything known so far is the new seed (session start, project load, structural ops).
static void notes_merge_reseed_all(void) {
    int p;
    if (!g_notesMerge) return;
    EnterCriticalSection(&g_fncLock);
    for (p = 1; p < MAX_PAT; p++) fnc_free(&g_fnc[p]);       // seeded again on first use, from the agreed notes
    LeaveCriticalSection(&g_fncLock);
}

// Pattern p's state, seeded from its agreed notes if needed. Caller holds g_fncLock.
static FncState *fnc_state(int p) {
    if (!g_fnc[p].known) {
        unsigned char *d = NULL;
        unsigned n = 0;
        EnterCriticalSection(&g_ulockLock);
        if (g_patLast[p].known && g_patLast[p].n) { n = g_patLast[p].n; d = (unsigned char *)malloc((size_t)n * NOTE_SIZE); memcpy(d, g_patLast[p].d, (size_t)n * NOTE_SIZE); }
        LeaveCriticalSection(&g_ulockLock);
        fnc_seed_notes(p, d, n);
        free(d);
    }
    return &g_fnc[p];
}

static void notes_merge_send(const char *kind, int p, const unsigned char *wire, unsigned bytes) {
    size_t cap = 96 + ((size_t)bytes + 2) / 3 * 4;
    char *m = (char *)malloc(cap);
    if (!m) { logmsg("NOTES merge_send out of memory (%zu bytes)", cap); return; }
    int o = sprintf_s(m, cap, "{\"t\":\"op\",\"op\":{\"kind\":\"%s\",\"pat\":%d,\"data\":\"", kind, p);
    b64enc(wire, (int)bytes, m + o);
    strcat_s(m, cap, "\"}}");
    ws_send(m);
    free(m);
}

// Host: (re)seed pattern p from what FL has now and send its whole state to everyone.
static void notes_merge_send_full(int p, int reseed) {
    unsigned n = 0, bytes = 0;
    unsigned char *d = notes_copy(p, &n), *wire;
    EnterCriticalSection(&g_fncLock);
    if (reseed) fnc_seed_notes(p, d, n);
    FncState *s = fnc_state(p);
    wire = fnc_pack(s, s->entries, s->count, &bytes);
    LeaveCriticalSection(&g_fncLock);
    free(d);
    if (wire) { notes_merge_send("notes.mergefull", p, wire, bytes); logmsg("NOTES merge: full state of pattern %d sent (%u bytes)", p, bytes); }
    free(wire);
}

// Out of step: the host's state wins (members ask for it).
static void notes_merge_repair(int p, const char *why) {
    logmsg("NOTES merge: pattern %d out of step (%s): %s", p, why, g_isLeader ? "sending ours to everyone" : "asking the host");
    if (g_isLeader) notes_merge_send_full(p, 1);
    else { char m[96]; sprintf_s(m, sizeof(m), "{\"t\":\"op\",\"op\":{\"kind\":\"notes.mergereq\",\"pat\":%d}}", p); ws_send(m); }
}

// Main thread: give our unsent edits of pattern p identities and send them. cur = FL's notes now.
static void notes_merge_capture(int p, const unsigned char *cur, unsigned n) {
    FncEntry *delta = NULL;
    unsigned cnt = 0, bytes = 0;
    unsigned char *wire = NULL;
    int ok;
    EnterCriticalSection(&g_fncLock);
    FncState *s = fnc_state(p);
    ok = fnc_capture(s, cur, n, fnc_new_id, &delta, &cnt, FNC_LIMIT);
    if (ok && cnt) wire = fnc_pack(s, delta, cnt, &bytes);
    LeaveCriticalSection(&g_fncLock);
    if (!ok) { notes_merge_repair(p, "too many edits to track"); return; }
    if (wire) { notes_merge_send("notes.merge", p, wire, bytes); logmsg("NOTES merge: sent pattern %d (%u changes)", p, cnt); }
    free(delta); free(wire);
}

// Main thread: local change of pattern p (merge mode).
static void notes_merge_local(int p) {
    FlimZoneDraw zhit;
    if (zone_check_pat(p, &zhit)) {
        unsigned ng = 0;
        unsigned char *G = agreed_copy(1, p, &ng);
        zone_flash_hint(&zhit);
        if (G || ng == 0) {
            notes_apply(p, G, ng);
            g_patHash[p] = ng ? notes_fnv(G, ng) : 0;
            free(G);
        }
        logmsg("ZONE pat:%d held by %s: local merge edit reverted", p, zhit.ownerName);
        return;
    }
    unsigned n = 0;
    unsigned char *d = notes_copy(p, &n);
    if (d) notes_clear_sel(d, n);
    notes_merge_capture(p, d, n);
    unit_agreed(1, p, d, n);
    g_patHash[p] = n ? notes_fnv(d, n) : 0;
    free(d);
}

// Main thread: a remote delta (full = 0) or the host's full state (full = 1) for pattern p.
static void notes_merge_remote(int p, const unsigned char *wire, unsigned bytes, int full) {
    unsigned char scope[16], *before = NULL, *after;
    const FncEntry *in;
    unsigned cnt, nb = 0, na = 0, i, j;
    int ok;
    if (!fnc_unpack(wire, bytes, scope, &in, &cnt)) { logmsg("NOTES merge: bad data for pattern %d", p); return; }
    before = notes_copy(p, &nb);
    if (before) notes_clear_sel(before, nb);
    notes_merge_capture(p, before, nb);             // our unsent edits first get identities (and go out)
    EnterCriticalSection(&g_fncLock);
    if (full) {
        FncState mine = g_fnc[p];                   // keep ours to merge our own edits back in
        FncEntry *copy = cnt ? (FncEntry *)malloc((size_t)cnt * sizeof(FncEntry)) : NULL;
        if (cnt && !copy) {
            LeaveCriticalSection(&g_fncLock);
            free(before);
            logmsg("NOTES merge_remote out of memory (%u entries)", cnt);
            notes_merge_repair(p, "out of memory");
            return;
        }
        if (cnt) memcpy(copy, in, (size_t)cnt * sizeof(FncEntry));
        memset(&g_fnc[p], 0, sizeof(FncState));
        memcpy(g_fnc[p].scope, scope, 16); g_fnc[p].entries = copy; g_fnc[p].count = cnt; g_fnc[p].known = 1;
        if (mine.known && memcmp(mine.scope, scope, 16) == 0) fnc_merge(&g_fnc[p], scope, mine.entries, mine.count);
        fnc_free(&mine);
        ok = 1;
    } else ok = fnc_merge(fnc_state(p), scope, in, cnt);
    after = ok ? fnc_materialize(&g_fnc[p], &na) : NULL;
    LeaveCriticalSection(&g_fncLock);
    if (!ok || na == UINT32_MAX) { free(before); free(after); notes_merge_repair(p, "merge failed"); return; }
    notes_apply(p, after, na);
    if (before && nb > 1) qsort(before, nb, NOTE_SIZE, fnc_notecmp);
    for (i = 0, j = 0; i < na; i++) {               // what they added glows (O(na + nb) two-pointer)
        const unsigned char *r = after + (size_t)i * NOTE_SIZE;
        while (j < nb && memcmp(before + (size_t)j * NOTE_SIZE, r, NOTE_SIZE) < 0) j++;
        if (j < nb && memcmp(before + (size_t)j * NOTE_SIZE, r, NOTE_SIZE) == 0) { j++; continue; }
        int pos = *(const int32_t *)r, len = *(const int32_t *)(r + 8);
        glow_add(0, p, pos, pos + (len > 0 ? len : 96), *(const uint16_t *)(r + 12), g_lastFrom);
    }
    logmsg("NOTES merge: applied %s for pattern %d (%u notes now)", full ? "the host's full state" : "a change", p, na);
    free(before); free(after);
}

// Host, join: every pattern's full state (patterns without notes start from the same empty seed).
static void notes_merge_send_all(void) {
    int p, cnt = 0;
    for (p = 1; p < MAX_PAT; p++) {
        int has;
        EnterCriticalSection(&g_fncLock);
        has = (g_fnc[p].known && g_fnc[p].count) || notes_hash(p);
        LeaveCriticalSection(&g_fncLock);
        if (has) { notes_merge_send_full(p, 0); cnt++; }
    }
    logmsg("NOTES merge: full state of %d patterns sent", cnt);
}

static void run_task(const QItem *it) {
    int remoteHeavy = it->type == T_LOAD || it->type == T_ADDCH || it->type == T_DELCH ||
                      it->type == T_FXCLEAR || it->type == T_PATOP;
    if (remoteHeavy) wguard_begin();
    run_task_inner(it);
    if (remoteHeavy) wguard_pass();
}

static void run_task_inner(const QItem *it) {
    switch (it->type) {
    case T_SNAP:   do_snap(it); break;
    case T_LOAD:   do_load(it); DeleteFileA(it->path); free(it->path); break;
    case T_ADDCH:  do_addch(it); break;      // hands it->path on to a T_LOAD
    case T_DELCH:  do_delch(it); break;
    case T_STRUCT: do_struct(); break;
    case T_FULL:   do_full(); break;
    case T_ORDER:  do_order(it); free(it->order); break;
    case T_FXCLEAR: do_fxclear(it); break;
    case T_FXSYNC: do_fxsync(it); free(it->order); break;
    case T_NOTESNAP: do_notesnap(it); break;
    case T_NOTES:  do_notes(it); free(it->order); break;
    case T_NOTESYNC: do_notesync(it); free(it->order); break;
    case T_PROJLOAD: do_projload(it); free(it->path); break;
    case T_PROJDONE: do_projdone(); break;
    case T_PROJSNAP: do_projsnap(); break;
    case T_CLIPSNAP: do_clipsnap(it); break;
    case T_CLIPS:  do_clips(it); free(it->order); break;
    case T_UNITREVERT: do_unitrevert(it); free(it->path); break;
    case T_HINT:   do_hint(it); free(it->path); break;
    case T_METASNAP: do_metasnap(it); break;
    case T_META:   do_meta(it); free(it->path); break;
    case T_PATOP:  do_patop(it); free(it->path); break;
    }
}

// ---------------- main-thread apply ----------------
static volatile LONG g_hookCalls = 0;

static void drain_queue_mainthread(void) {
    if (InterlockedExchange(&g_inHook, 1)) return;     // FL may pump messages inside a plugin load
    if (g_wguardUntil && GetTickCount() - g_wguardLast >= 30) wguard_pass();
    if (g_uiWanted && InterlockedExchange(&g_uiWanted, 0)) ui_create();
    for (;;) {
        QItem it;
        EnterCriticalSection(&g_qLock);
        if (g_qh == g_qt) { LeaveCriticalSection(&g_qLock); break; }
        it = g_q[g_qh]; g_qh = (g_qh + 1) % QCAP;
        LeaveCriticalSection(&g_qLock);

        if (g_projBusy && it.type != T_PROJLOAD && it.type != T_PROJDONE && it.type != T_PROJSNAP) {
            if (it.type == T_LOAD) { Unit *u = unit_ptr(it.unit, it.a, it.b); if (u) u->suppressUntil = GetTickCount(); }
            if (it.type == T_LOAD || it.type == T_ADDCH) { if (it.path) { DeleteFileA(it.path); free(it.path); } }
            else if (it.type == T_UNITREVERT || it.type == T_PROJLOAD || it.type == T_HINT || it.type == T_META || it.type == T_PATOP) free(it.path);
            else if (it.type == T_ORDER || it.type == T_FXSYNC || it.type == T_NOTES || it.type == T_NOTESYNC || it.type == T_CLIPS) free(it.order);
            continue;
        }

        if (it.type != T_PARAM) {
            DWORD t0 = GetTickCount();
            run_task(&it);
            DWORD dt = GetTickCount() - t0;
            if (dt > 50) logmsg("SLOW main-thread task type=%d unit=%d %d/%d took %lu ms", it.type, it.unit, it.a, it.b, dt);
            // one heavy FL call per tick; come back for the rest
            if (g_qh != g_qt && g_mainWnd) PostMessageW(g_mainWnd, WM_NULL, 0, 0);
            break;
        }
        if (it.id == REC_NONE) continue;
        {
            int puUnit, puA, puB;
            if (plug_param_unit(it.id, &puUnit, &puA, &puB)) {
                Unit *pu = unit_ptr(puUnit, puA, puB);
                if (pu && pu->dropRemoteUntil && (LONG)(GetTickCount() - pu->dropRemoteUntil) < 0) continue;
            }
        }
        Slot *s = slot_by_id(it.id);
        if (s && s->volatileParam) continue;
        if (s) {
            // Record the value before writing so the poller sees no change, and bump
            // gen so any poll that raced with this write is discarded.
            EnterCriticalSection(&g_slotLock);
            s->last = it.v;
            s->lastApplyAt = GetTickCount();
            s->lastAppliedVal = it.v;
            InterlockedIncrement(&s->gen);
            LeaveCriticalSection(&g_slotLock);
        }
        uint32_t r = write_value(it.id, it.v);
        if (s) InterlockedIncrement(&s->gen);
        if (it.mode) glow_param(it.id, (COLORREF)(it.mode & 0xFFFFFF));
        logmsg("APPLY id=0x%08x v=%u ret=%u", it.id, it.v, r);
    }
    InterlockedExchange(&g_inHook, 0);
}

static int is_playlist_or_pr_hwnd(HWND h) {
    wchar_t t[64];
    while (h && h != g_mainForm && !is_fl_form(h)) h = GetParent(h);
    if (!h || h == g_mainForm) return 0;
    t[0] = 0;
    InternalGetWindowText(h, t, 64);
    return wcsstr(t, L"Playlist") != NULL || wcsstr(t, L"Piano roll") != NULL;
}

static int is_preset_nav_key(WPARAM vk) {
    return vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT ||
           vk == VK_RETURN || vk == VK_PRIOR || vk == VK_NEXT || vk == VK_HOME || vk == VK_END;
}

static LRESULT CALLBACK getMsgHook(int code, WPARAM wp, LPARAM lp) {
    if (code >= 0 && lp) {
        MSG *msg = (MSG *)lp;
        // Deliver clipboard/selection shortcuts directly to our ImGui HUD before FL Studio's
        // VCL shortcut table can swallow Ctrl+V / Ctrl+C / Ctrl+X / Ctrl+A.
        if (wp == PM_REMOVE && msg->message == WM_KEYDOWN && g_imguiReady && g_netBar &&
            (msg->hwnd == g_netBar || GetFocus() == g_netBar) &&
            (GetKeyState(VK_CONTROL) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000) &&
            (msg->wParam == 'V' || msg->wParam == 'C' || msg->wParam == 'X' || msg->wParam == 'A')) {
            SendMessageW(g_netBar, WM_KEYDOWN, msg->wParam, msg->lParam);
            msg->message = WM_NULL;
        }
        switch (msg->message) {
        case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_KEYDOWN: {
            DWORD t = GetTickCount();
            int isHud = (g_netBar && (msg->hwnd == g_netBar || IsChild(g_netBar, msg->hwnd)));
            g_focusHwnd = msg->hwnd;
            g_lastInput = t;
            if (!isHud) {
                if (is_playlist_or_pr_hwnd(msg->hwnd)) g_lastPlInput = t;
                else if (msg->message != WM_KEYDOWN || is_preset_nav_key(msg->wParam)) {
                    g_lastPlugInput = t; g_lastPlugHwnd = msg->hwnd;
                }
            }
            if (msg->message == WM_KEYDOWN && msg->wParam == VK_SPACE && g_syncPlayEnabled && g_netState == NET_ON &&
                !flim_midi_bridge_is_ready() && !isHud &&
                !(msg->lParam & 0x40000000) && t > g_syncPlaySuppressUntil && t - g_syncPlayLastSend >= 300) {
                char cls[32] = "";
                GetClassNameA(msg->hwnd, cls, sizeof(cls));
                if (_stricmp(cls, "Edit") != 0 && _stricmp(cls, "TEdit") != 0 && _stricmp(cls, "TMemo") != 0) {
                    int nextPlay = !InterlockedCompareExchange(&g_syncPlayLocalState, 0, 0);
                    InterlockedExchange(&g_syncPlayLocalState, nextPlay);
                    g_syncPlayLastSend = t;
                    {
                        char sm[128];
                        sprintf_s(sm, sizeof(sm), "{\"t\":\"coop\",\"action\":\"transport.sync\",\"data\":{\"playing\":%s}}",
                                  nextPlay ? "true" : "false");
                        ws_send(sm);
                    }
                }
            }
            break;
        }
        case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MOUSEWHEEL: case WM_KEYUP:
        case WM_SYSKEYDOWN: case WM_LBUTTONDBLCLK: {
            DWORD t = GetTickCount();
            int isHud = (g_netBar && (msg->hwnd == g_netBar || IsChild(g_netBar, msg->hwnd)));
            g_lastInput = t;
            if (!isHud) {
                if (is_playlist_or_pr_hwnd(msg->hwnd)) g_lastPlInput = t;
                else if (msg->message != WM_KEYUP || is_preset_nav_key(msg->wParam)) {
                    g_lastPlugInput = t;
                    g_lastPlugUp = t;
                    g_lastPlugHwnd = msg->hwnd;
                }
            }
            break;
        }
        case WM_MOUSEMOVE:
            if (msg->wParam & (MK_LBUTTON | MK_RBUTTON)) {
                DWORD t = GetTickCount();
                int isHud = (g_netBar && (msg->hwnd == g_netBar || IsChild(g_netBar, msg->hwnd)));
                g_lastInput = t;
                if (!isHud) {
                    if (is_playlist_or_pr_hwnd(msg->hwnd)) g_lastPlInput = t;
                    else g_lastPlugInput = t;
                }
            }
            break;
        case WM_FL_OPENPROJ:
            if (msg->hwnd == g_mainForm) proj_begin("FL is opening a project");
            break;
        case WM_QUIT:
            g_closingUntil = GetTickCount() + 30000;
            proj_begin("FL is quitting");
            break;
        }
    }
    InterlockedIncrement(&g_hookCalls);
    if (g_mbAuto) patop_dialogs();
    if (code >= 0) drain_queue_mainthread();
    return CallNextHookEx(g_hook, code, wp, lp);
}

// Sent messages: closing FL (or Windows logoff) must never be broadcast as edits.
static HHOOK g_hookCwp = NULL;
static LRESULT CALLBACK callWndHook(int code, WPARAM wp, LPARAM lp) {
    if (code >= 0 && lp) {
        const CWPSTRUCT *c = (const CWPSTRUCT *)lp;
        if ((c->message == WM_CLOSE && (c->hwnd == g_mainForm || c->hwnd == g_mainWnd)) ||
            c->message == WM_QUERYENDSESSION || c->message == WM_ENDSESSION) {
            if (!closing_now()) logmsg("FL is closing (msg 0x%x): structural changes will not be sent", c->message);
            g_closingUntil = GetTickCount() + 30000;
            proj_begin("FL is closing");
        }
    }
    return CallNextHookEx(g_hookCwp, code, wp, lp);
}

static BOOL CALLBACK findMainWnd(HWND h, LPARAM lp) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(h) && GetWindow(h, GW_OWNER) == NULL) {
        *(HWND *)lp = h;
        return FALSE;
    }
    return TRUE;
}

static BOOL CALLBACK findMainForm(HWND h, LPARAM lp) {
    DWORD pid = 0;
    char c[64];
    GetWindowThreadProcessId(h, &pid);
    GetClassNameA(h, c, sizeof(c));
    if (pid == GetCurrentProcessId() && strcmp(c, "TFruityLoopsMainForm") == 0) { *(HWND *)lp = h; return FALSE; }
    return TRUE;
}

static int install_mainthread_hook(void) {
    HWND h = NULL;
    int tries;
    for (tries = 0; tries < 600 && !h; tries++) { EnumWindows(findMainWnd, (LPARAM)&h); if (!h) Sleep(100); }
    if (!h) { logmsg("main window not found"); return -1; }
    g_mainWnd = h;
    DWORD tid = GetWindowThreadProcessId(h, NULL);
    g_hook = SetWindowsHookExW(WH_GETMESSAGE, getMsgHook, g_hinst, tid);
    g_hookCwp = SetWindowsHookExW(WH_CALLWNDPROC, callWndHook, g_hinst, tid);
    char cls[128] = { 0 }; GetClassNameA(h, cls, sizeof(cls));
    logmsg("main window %p class=%s tid=%lu hook=%p", (void *)h, cls, tid, (void *)g_hook);
    return g_hook ? 0 : -1;
}

// ---------------- detect ----------------
static void send_lock(const char *t, uint32_t id) {
    char m[96];
    sprintf_s(m, sizeof(m), "{\"t\":\"%s\",\"key\":\"param:%u\"}", t, id);
    ws_send(m);
}

// Which "container" an id belongs to (a channel, a mixer track, one effect slot).
// Used to tell a project load (many containers change at once) from a knob
// tweak or a preset change (one container).
static uint32_t container_of(uint32_t id) {
    if (IS_MUTE_ID(id)) return 0x20000u | (id & 0xFFFF);
    if (id >= 0x70000000u) return 0x10000u | ((id - 0x70000000u) >> 16);
    return id >> 16;
}

#define BULK_MIN_CHANGES    24
#define BULK_MIN_CONTAINERS 4

// Poll thread. A value that keeps changing (scrolling the tempo 130 -> 140, dragging a knob) goes
// out at most once per PARAM_SEND_MS; the steps in between are dropped, never the newest value.
static void param_send(Slot *s, const char *key, uint32_t v, DWORD now) {
    char op[160];
    sprintf_s(op, sizeof(op),
        "{\"t\":\"op\",\"op\":{\"kind\":\"param.set\",\"key\":\"%s\",\"id\":%u,\"v\":%u}}", key, s->id, v);
    ws_send(op);
    s->lastSent = now;
    s->sendPending = 0;
}

static void param_send_pending(Slot *s, DWORD now) {
    char key[32];
    int unit, a, b;
    uint32_t v = s->last;
    Unit *pu = plug_param_unit(s->id, &unit, &a, &b) ? unit_ptr(unit, a, b) : NULL;
    if (pu && pu->burst) { s->sendPending = 0; return; }   // atomic .fst snapshot will sync the preset/replace
    if (s->lockedByPeer) { s->sendPending = 0; return; }   // lost it meanwhile: the holder's value wins
    sprintf_s(key, sizeof(key), "param:%u", s->id);
    param_send(s, key, v, now);
    logmsg("DETECT id=0x%08x -> %u (sent, coalesced)", s->id, v);
}

typedef struct { Slot *s; uint32_t prev, v; } Change;
static Change g_changes[MAX_SLOTS];

// True if FL's channel list no longer matches what the main thread last recorded.
static int chan_list_changed(void) {
    void **items; int n = chan_list(&items), i;
    if (g_nChKnown < 0 || !items) return 0;
    if (n != g_nChKnown) return 1;
    for (i = 0; i < n; i++) if (items[i] != g_chKnown[i]) return 1;
    return 0;
}

// Decide when units need a state snapshot (runs on the poll thread; the
// snapshots themselves are queued for the main thread).
static void schedule_units(DWORD now) {
    static DWORD lastSweep = 0, lastStruct = 0;
    static int sweepPos = 0;
    int i, t, s, nch = g_nChKnown, nm = mix_count();
    if (now - lastStruct >= STRUCT_MS) { enqueue_unit(T_STRUCT, 0, 0, 0, 0, NULL); lastStruct = now; }
    if (nch < 0) return;
    for (i = 0; i < nch + nm * MAX_FX_SLOTS; i++) {
        int unit = i < nch ? U_CH : U_FX;
        int a = i < nch ? i : (i - nch) / MAX_FX_SLOTS, b = i < nch ? 0 : (i - nch) % MAX_FX_SLOTS;
        Unit *u = unit_ptr(unit, a, b);
        if (!u) continue;
        if (unit == U_FX && !u->inst && !u->identAt) continue;
        if (u->addAt && now - u->addAt > SETTLE_IDENT_MS) {
            u->addAt = 0; u->identAt = 0; u->lastAct = 0;
            enqueue_unit(T_SNAP, unit, a, b, SNAP_ADD, NULL);
        } else if (!u->addPend && u->identAt && now - u->identAt > SETTLE_IDENT_MS) {
            u->identAt = 0; u->lastAct = 0;
            enqueue_unit(T_SNAP, unit, a, b, SNAP_FORCE, NULL);
        } else if (!u->addPend && !u->identAt && u->lastAct && now - u->lastAct > (DWORD)(u->burst ? SETTLE_BURST_MS : SETTLE_ACT_MS)) {
            // Preset switch (burst): save & send fast (~350ms).
            // Plain knob tweak on a VST plugin: already synced live via T_PARAM, do NOT freeze FL with SavePresetFile.
            if (u->burst) {
                enqueue_unit(T_SNAP, unit, a, b, SNAP_IF_DIFF, NULL);
            } else if (!u->inst) {
                enqueue_unit(T_SNAP, unit, a, b, SNAP_BASELINE, NULL);
            }
            u->lastAct = 0; u->burst = 0;
        } else if (u->baselineAt && (LONG)(now - u->baselineAt) >= 0) {
            u->baselineAt = 0;
            enqueue_unit(T_SNAP, unit, a, b, SNAP_BASELINE, NULL);
        }
    }
    // Fast edge-triggered focused-unit check (120 ms after WM_LBUTTONUP / WM_KEYUP / WM_MOUSEWHEEL):
    // coalesces rapid preset zapping (only checks once the user pauses >= 120 ms) and uses
    // in-memory TFruityPlug Save=1 with zero disk I/O and no 3000 ms backoff.
    {
        static DWORD lastFastUp = 0, lastFastAt = 0;
        DWORD plugUp = g_lastPlugUp;
        int mouseHeld = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
        if (!mouseHeld && plugUp && now - plugUp >= 120 && now - plugUp < INPUT_RECENT_MS &&
            (LONG)(plugUp - lastFastUp) > 0 && (!lastFastAt || now - lastFastAt >= 180)) {
            lastFastUp = plugUp;
            lastFastAt = now;
            enqueue_unit(T_SNAP, U_CH, 0, 0, SNAP_FOCUSED_FAST, NULL);
        }
    }
    // Round-robin sweep: catches non-param edits on light/native units once after input settles.
    // Heavy VSTs (lastSaveMs >= 60ms) are excluded from background sweeps to prevent "Saving..." freezes.
    {
        DWORD plugIn = g_lastPlugInput;
        int mouseHeld = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
        if (!mouseHeld && now - lastSweep >= SWEEP_MS && plugIn && now - plugIn >= 650 && now - plugIn < INPUT_RECENT_MS) {
            int total = nch + nm * MAX_FX_SLOTS, tries;
            lastSweep = now;
            for (tries = 0; tries < total; tries++) {
                int k = (sweepPos++) % (total ? total : 1);
                int unit = k < nch ? U_CH : U_FX;
                int a = k < nch ? k : (k - nch) / MAX_FX_SLOTS, b = k < nch ? 0 : (k - nch) % MAX_FX_SLOTS;
                Unit *u = unit_ptr(unit, a, b);
                if (!u || (unit == U_FX && !u->inst)) continue;
                if (u->inst && u->lastSaveMs >= 60) continue;
                if (u->lastAct || u->identAt || u->addAt || u->addPend || u->baselineAt || now < u->suppressUntil) continue;
                if ((LONG)(plugIn - u->lastSweepAt) <= 0) continue;
                u->lastSweepAt = now;
                enqueue_unit(T_SNAP, unit, a, b, u->hash ? SNAP_IF_DIFF : SNAP_BASELINE, NULL);
                break;
            }
        }
    }
    // Fast automation-clip / native-channel sweep while editing in the Playlist (no VSTs / FX).
    {
        static DWORD lastPlSweep = 0;
        static int plSweepPos = 0;
        if (nch > 0 && now - lastPlSweep >= 180 && g_lastPlInput && now - g_lastPlInput < 3000) {
            int tries;
            lastPlSweep = now;
            for (tries = 0; tries < nch; tries++) {
                int a = (plSweepPos++) % nch;
                Unit *u = unit_ptr(U_CH, a, 0);
                if (!u || u->inst) continue; // skip VST plugin channels to avoid stalls/popups
                if (u->lastAct || u->identAt || u->addAt || u->addPend || u->baselineAt || now < u->suppressUntil) continue;
                enqueue_unit(T_SNAP, U_CH, a, 0, u->hash ? SNAP_IF_DIFF : SNAP_BASELINE, NULL);
                break;
            }
        }
    }
    (void)t; (void)s;
}

// Lightweight FNV-1a domain digests for silent Drift Check (channels structure + mixer/params).
// Uses structural channel identity (count + plugin presence) instead of volatile .fst blob hashes
// so VST3 plugins with non-deterministic preset serialization (e.g. Pigments) never trigger reload loops.
static void compute_domain_digests(uint32_t *dCh, uint32_t *dMix, uint32_t *dPl) {
    uint32_t hCh = 2166136261u, hMix = 2166136261u;
    int i;
    hCh = (hCh ^ (uint32_t)(g_nChKnown > 0 ? g_nChKnown : 0)) * 16777619u;
    for (i = 0; i < g_nChKnown && i < MAX_CH; i++) {
        uint32_t tag = (g_chU[i].inst != NULL) ? 1u : 0u;
        hCh = (hCh ^ tag) * 16777619u;
    }
    EnterCriticalSection(&g_slotLock);
    // Order-independent commutative digest so differing slot insertion order never triggers false drift storms.
    uint32_t mixXor = 0, mixSum = 0;
    for (i = 0; i < g_nslot; i++) {
        uint32_t sid = g_slots[i].id;
        // Exclude VST/plugin params (>= REC_PLUG_FIRST): plugins sync via .fst snapshots,
        // and hashing/repairing them causes cross-plugin param corruption during Replace.
        if (!IS_MUTE_ID(sid) && (sid & 0xFFFFu) >= REC_PLUG_FIRST) continue;
        uint32_t sh = (sid * 2654435761u) ^ (g_slots[i].last * 2246822519u);
        sh ^= sh >> 16;
        mixXor ^= sh;
        mixSum += sh;
    }
    hMix = (hMix ^ mixXor) * 16777619u + mixSum;
    LeaveCriticalSection(&g_slotLock);
    if (dCh) *dCh = hCh;
    if (dMix) *dMix = hMix;
    if (dPl) *dPl = 0;
}

static DWORD WINAPI pollThread(LPVOID p) {
    (void)p;
    DWORD lastScan = GetTickCount(), lastBeat = GetTickCount();
    LONG seenGen = g_structGen;
    for (;;) {
        DWORD now = GetTickCount();
        if (now - lastBeat > 30000) {
            int depth = (g_qt - g_qh + QCAP) % QCAP;
            logmsg("BEAT queue=%d inHook=%ld hookCalls=%ld chanChanged=%d known=%d", depth, g_inHook,
                   InterlockedExchange(&g_hookCalls, 0), chan_list_changed(), g_nChKnown);
            lastBeat = now;
        }
        int i, n, nc = 0;
        LONG gen0 = g_structGen;
        ulock_release_idle(now);
        if (g_projBusy) { proj_poll(now); Sleep(POLL_MS); continue; }
        if (chan_list_changed()) {
            // A channel was added/removed and the main thread hasn't processed it yet:
            // REC ids of later channels have shifted, so diffs would be garbage.
            int k;
            for (k = 0; k < g_nslot; k++) g_slots[k].last = read_value(g_slots[k].id);
            schedule_units(now);
            Sleep(POLL_MS);
            continue;
        }
        if (gen0 != seenGen) {
            // channel indices shifted (delete): re-read everything silently
            int k;
            for (k = 0; k < g_nslot; k++) g_slots[k].last = read_value(g_slots[k].id);
            seenGen = gen0;
        }
        if (now - lastScan > RESCAN_MS) { rescan(); retry_pending(); lastScan = now; }
        scan_notes(now);
        scan_clips(now);
        scan_meta(now);
        focus_poll(now);
        cursor_poll(now);
        n = g_nslot;
        for (i = 0; i < n; i++) {
            Slot *s = &g_slots[i];
            if (s->volatileParam) continue;
            if (s->suppressUntil) {
                if ((int)(now - s->suppressUntil) < 0) continue;
                s->suppressUntil = 0;
                if (s->bridgeResync) {
                    uint32_t settled = read_value(s->id);
                    s->bridgeResync = 0;
                    if (settled != REC_NONE) {
                        EnterCriticalSection(&g_slotLock);
                        s->last = settled;
                        LeaveCriticalSection(&g_slotLock);
                    }
                    continue;
                }
            }
            LONG g0 = s->gen;
            uint32_t v = read_value(s->id);
            if (s->gen != g0) continue;                 // raced with an apply; re-read next tick
            EnterCriticalSection(&g_slotLock);
            uint32_t prev = s->last;
            if (v != prev) s->last = v;
            LeaveCriticalSection(&g_slotLock);
            if (v != prev && v != REC_NONE && prev != REC_NONE) {
                int unit, a, b;
                Unit *u = unit_of_id(s->id, &unit, &a, &b) ? unit_ptr(unit, a, b) : NULL;
                if (u && now < u->suppressUntil) continue;   // caused by a remote state load
                if ((s->id & 0xFFFFu) >= REC_PLUG_FIRST) {
                    // Quarantine VST3 unmapped/sentinel (-1.0f = 0xBF800000) or read-only params that bounce back right after APPLY.
                    if (v == 0xBF800000u || prev == 0xBF800000u) {
                        s->volatileParam = 1;
                        logmsg("PARAM quarantined id=0x%08x (sentinel -1.0f)", s->id);
                        continue;
                    }
                    if (s->lastApplyAt && (now - s->lastApplyAt) < 600 && v != s->lastAppliedVal) {
                        if (!s->oscWinStart || now - s->oscWinStart > 5000) {
                            s->oscWinStart = now;
                            s->oscCount = 1;
                        } else {
                            s->oscCount++;
                        }
                        if (s->oscCount >= 2) {
                            s->volatileParam = 1;
                            logmsg("PARAM quarantined id=0x%08x (plugin rejected apply)", s->id);
                        }
                        continue;
                    }
                }
                g_changes[nc].s = s; g_changes[nc].prev = prev; g_changes[nc].v = v; nc++;
            } else if (s->sendPending && now - s->lastSent >= PARAM_SEND_MS) {
                param_send_pending(s, now);                  // a coalesced change: its newest value
            }
            if (s->lockedByMe && now - s->lastTouch > LOCK_IDLE_MS) {
                send_lock("lock_release", s->id);
                s->lockedByMe = 0;
            }
        }
        if (g_structGen != gen0) { Sleep(POLL_MS); continue; }   // indices moved mid-tick

        // per-unit activity: remember it, and flag preset/replace bursts in O(nc)
        {
            struct { Unit *u; int unit, a, b, plugCnt; } touched[64];
            int nt = 0;
            for (i = 0; i < nc; i++) {
                int unit, a, b, j;
                Unit *u;
                if (!unit_of_id(g_changes[i].s->id, &unit, &a, &b) || !(u = unit_ptr(unit, a, b))) continue;
                int isPlug = plug_param_unit(g_changes[i].s->id, &unit, &a, &b);
                for (j = 0; j < nt && touched[j].u != u; j++) {}
                if (j == nt && nt < 64) {
                    touched[nt].u = u; touched[nt].unit = unit; touched[nt].a = a; touched[nt].b = b;
                    touched[nt].plugCnt = 0;
                    nt++;
                }
                if (j < nt && isPlug) touched[j].plugCnt++;
            }
            // Only treat as per-unit activity when it's not a multi-container project load
            if (nt < BULK_MIN_CONTAINERS) {
                for (i = 0; i < nt; i++) {
                    Unit *u = touched[i].u;
                    u->lastAct = now;
                    InterlockedExchange(&g_focusedUnit, touched[i].unit);
                    InterlockedExchange(&g_focusedA, touched[i].a);
                    InterlockedExchange(&g_focusedB, touched[i].b);
                    g_lastLocalEditAt = now;
                    if (touched[i].plugCnt >= BURST_PARAMS) {
                        u->burst = 1;
                        if (touched[i].plugCnt >= 64) {
                            // Large burst = plugin Replace or full reset: clear stale quarantine
                            // and discard any remote T_PARAM in flight for the old plugin.
                            unit_reset_volatile_params(touched[i].unit, touched[i].a, touched[i].b);
                            drop_queued_unit_params(touched[i].unit, touched[i].a, touched[i].b);
                            u->dropRemoteUntil = now + 3000;
                            logmsg("PLUG replace/burst (%d params) on %s %d/%d: suppressing param.set storm",
                                   touched[i].plugCnt, touched[i].unit == U_CH ? "ch" : "fx",
                                   touched[i].a, touched[i].b);
                        }
                    }
                }
            }
        }
        schedule_units(now);

        if (nc >= BULK_MIN_CHANGES) {
            uint32_t seen[BULK_MIN_CONTAINERS];
            int ns = 0, j;
            for (i = 0; i < nc && ns < BULK_MIN_CONTAINERS; i++) {
                uint32_t c = container_of(g_changes[i].s->id);
                for (j = 0; j < ns && seen[j] != c; j++) {}
                if (j == ns) seen[ns++] = c;
            }
            if (ns >= BULK_MIN_CONTAINERS) {
                if (fl_loading()) {
                    // Project load/new/revert: never broadcast as edits (see project sync).
                    logmsg("BULK local change (%d values, >=%d containers) during load", nc, ns);
                    proj_begin("bulk param change");
                } else {
                    // Play/seek with multiple automation clips can move >=24 params across >=4
                    // containers in one tick; do NOT pause sync or drop queued remote ops.
                    logmsg("BULK local change (%d values, >=%d containers) outside load: absorbed", nc, ns);
                }
                Sleep(POLL_MS);
                continue;
            }
        }

        for (i = 0; i < nc; i++) {
            Slot *s = g_changes[i].s;
            char key[32];
            int unit, a, b;
            Unit *pu = plug_param_unit(s->id, &unit, &a, &b) ? unit_ptr(unit, a, b) : NULL;
            if (pu && pu->burst) {
                // Preset switch or plugin Replace: never flood the network with hundreds/thousands
                // of individual param.set ops — the atomic .fst snapshot (T_SNAP) syncs everything.
                s->sendPending = 0;
                continue;
            }
            if (pu && plug_held_by_peer(unit, a, b, key, sizeof(key))) {
                // someone is replacing this plugin's whole state right now: snap back
                if (!plug_lock_param(unit, a, b, s, g_changes[i].prev, key, sizeof(key))) {
                    logmsg("LOCK %s held by another user: param 0x%08x snapped back", key, s->id);
                    enqueue_apply(s->id, g_changes[i].prev);
                    enqueue_hint(key);
                    continue;
                }
            } else {
                // a knob (channel, mixer or plugin): its own lock; two people can turn different
                // knobs of the same plugin at once
                if (s->lockedByPeer) {
                    // someone else holds this knob: snap our local edit back
                    enqueue_apply(s->id, g_changes[i].prev);
                    continue;
                }
                if (!s->lockedByMe) { send_lock("lock_acquire", s->id); s->lockedByMe = 1; }
                s->lastTouch = now;
                sprintf_s(key, sizeof(key), "param:%u", s->id);
            }
            if (now - s->lastSent < PARAM_SEND_MS) { s->sendPending = 1; continue; }   // coalesced (e.g. a BPM scroll)
            param_send(s, key, g_changes[i].v, now);
            g_lastLocalEditAt = now;
            logmsg("DETECT id=0x%08x %u -> %u (sent)", s->id, g_changes[i].prev, g_changes[i].v);
        }
        // Phase 1B: Silent Drift Check ("Raio-X silencioso") every 15s while idle (>=3s since last edit)
        {
            static DWORD lastDigest = 0;
            if (g_isLeader && g_netState == NET_ON && !g_projBusy && !closing_now() && !struct_sync_busy(now) &&
                now - lastDigest >= 15000 && (!g_lastLocalEditAt || now - g_lastLocalEditAt >= 3000)) {
                uint32_t dCh = 0, dMix = 0, dPl = 0;
                compute_domain_digests(&dCh, &dMix, &dPl);
                char dm[160];
                sprintf_s(dm, sizeof(dm), "{\"t\":\"op\",\"op\":{\"kind\":\"state.digest\",\"ch\":%u,\"mix\":%u,\"pl\":%u}}", dCh, dMix, dPl);
                ws_send(dm);
                lastDigest = now;
            }
        }
        Sleep(POLL_MS);
    }
}

// ---------------- inbound ----------------
static int jget_u32(const char *s, const char *name, uint32_t *out) {
    char pat[32]; sprintf_s(pat, sizeof(pat), "\"%s\":", name);
    const char *p = strstr(s, pat);
    if (!p) return 0;
    *out = (uint32_t)strtoul(p + strlen(pat), NULL, 10);
    return 1;
}
static int jget_paramkey(const char *s, uint32_t *id) {
    const char *p = strstr(s, "\"key\":\"param:");
    if (!p) return 0;
    *id = (uint32_t)strtoul(p + strlen("\"key\":\"param:"), NULL, 10);
    return 1;
}

// Leader: send native Mixer/Channel/Global values so a joining/drifted member converges
// without overwriting VST plugin params (plugins sync atomically via .fst snapshots).
static void send_full_state(void) {
    int i, n = 0, ns;
    EnterCriticalSection(&g_slotLock);
    ns = g_nslot;
    size_t cap = 64 + (size_t)ns * 28;
    char *buf = (char *)malloc(cap);
    if (!buf) { LeaveCriticalSection(&g_slotLock); logmsg("STATE send_full_state out of memory (%zu bytes)", cap); return; }
    int o = sprintf_s(buf, cap, "{\"t\":\"op\",\"op\":{\"kind\":\"state.full\",\"vals\":[");
    for (i = 0; i < ns && (size_t)o + 32 < cap; i++) {
        uint32_t sid = g_slots[i].id;
        if (!IS_MUTE_ID(sid) && (sid & 0xFFFFu) >= REC_PLUG_FIRST) continue;
        uint32_t v = g_slots[i].last;
        if (v == REC_NONE) continue;
        o += sprintf_s(buf + o, cap - (size_t)o, "%s[%u,%u]", n ? "," : "", sid, v);
        n++;
    }
    LeaveCriticalSection(&g_slotLock);
    sprintf_s(buf + o, cap - (size_t)o, "]}}");
    ws_send(buf);
    free(buf);
    logmsg("STATE sent %d values", n);
}

// Inbound values for ids this FL doesn't have yet (still loading, plugin not
// scanned yet) wait here and are retried after each rescan.
#define MAX_PEND 8192
typedef struct { uint32_t id, v; } Pend;
static Pend g_pend[MAX_PEND];
static int  g_npend = 0;

static void pend_put(uint32_t id, uint32_t v) {
    int i;
    EnterCriticalSection(&g_qLock);
    for (i = 0; i < g_npend && g_pend[i].id != id; i++) {}
    if (i < g_npend) g_pend[i].v = v;
    else if (g_npend < MAX_PEND) { g_pend[g_npend].id = id; g_pend[g_npend].v = v; g_npend++; }
    LeaveCriticalSection(&g_qLock);
}

static void unit_reset_volatile_params(int unit, int a, int b) {
    int i, un, ua, ub;
    EnterCriticalSection(&g_slotLock);
    for (i = 0; i < g_nslot; i++) {
        Slot *s = &g_slots[i];
        if (!plug_param_unit(s->id, &un, &ua, &ub) || un != unit || ua != a || ub != b) continue;
        s->volatileParam = 0;
        s->oscCount = 0;
        s->oscWinStart = 0;
        s->lastApplyAt = 0;
        s->sendPending = 0;
    }
    LeaveCriticalSection(&g_slotLock);
}

static void drop_queued_unit_params(int unit, int a, int b) {
    int i, un, ua, ub, kept = 0, dropped = 0;
    EnterCriticalSection(&g_qLock);
    for (i = g_qh; i != g_qt; i = (i + 1) % QCAP) {
        QItem *q = &g_q[i];
        if (q->type == T_PARAM && q->id != REC_NONE &&
            plug_param_unit(q->id, &un, &ua, &ub) && un == unit && ua == a && ub == b) {
            q->id = REC_NONE;
            dropped++;
        }
    }
    for (i = 0; i < g_npend; i++) {
        if (plug_param_unit(g_pend[i].id, &un, &ua, &ub) && un == unit && ua == a && ub == b) {
            dropped++;
            continue;
        }
        g_pend[kept++] = g_pend[i];
    }
    g_npend = kept;
    LeaveCriticalSection(&g_qLock);
    if (dropped) logmsg("PLUG dropped %d stale queued params for %s %d/%d", dropped, unit == U_CH ? "ch" : "fx", a, b);
}

// Apply an inbound value (queued for the main thread). onlyIfDiff skips values
// we already have (join state). Returns 1 if an apply was queued.
static int route_inbound(uint32_t id, uint32_t v, int onlyIfDiff, int glow) {
    {
        int puUnit, puA, puB;
        if (plug_param_unit(id, &puUnit, &puA, &puB)) {
            Unit *pu = unit_ptr(puUnit, puA, puB);
            if (pu && pu->dropRemoteUntil && (LONG)(GetTickCount() - pu->dropRemoteUntil) < 0) return 0;
        }
    }
    if (!add_slot(id)) { pend_put(id, v); return 0; }
    Slot *s = slot_by_id(id);
    if (onlyIfDiff && s && s->last == v) return 0;
    enqueue_apply_glow(id, v, glow);
    return 1;
}

static void retry_pending(void) {
    int i, kept = 0, applied = 0;
    EnterCriticalSection(&g_qLock);
    for (i = 0; i < g_npend; i++) {
        Pend p = g_pend[i];
        if (add_slot(p.id)) {
            Slot *s = slot_by_id(p.id);
            if (!s || s->last != p.v) { enqueue_apply(p.id, p.v); applied++; }
        } else g_pend[kept++] = p;
    }
    g_npend = kept;
    LeaveCriticalSection(&g_qLock);
    if (applied) logmsg("pending: applied %d, still waiting %d", applied, kept);
}

// Member: apply a state.full payload ("vals":[[id,v],...]).
static void apply_full_state(const char *m) {
    const char *p = strstr(m, "\"vals\":[");
    int n = 0, diff = 0;
    if (!p) return;
    p += strlen("\"vals\":[");
    while ((p = strchr(p, '[')) != NULL) {
        char *e;
        uint32_t id = (uint32_t)strtoul(p + 1, &e, 10);
        if (*e != ',') break;
        uint32_t v = (uint32_t)strtoul(e + 1, &e, 10);
        if (route_inbound(id, v, 1, 0)) diff++;
        n++;
        p = e;
    }
    logmsg("STATE received %d values, %d differ (applying)", n, diff);
}

// ---- inbound plugin state ----
static int b64val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

// Decode base64 [s, s+n) into a new temp .fst; returns its path (malloc'd) or NULL.
static char *b64_to_tmpfile(const char *s, size_t n) {
    unsigned char *out = (unsigned char *)malloc(n / 4 * 3 + 3);
    if (!out) { logmsg("b64_to_tmpfile out of memory (%zu bytes)", n); return NULL; }
    size_t o = 0, i;
    int acc = 0, bits = 0;
    for (i = 0; i < n; i++) {
        int v = b64val(s[i]);
        if (v < 0) continue;
        acc = (acc << 6) | v; bits += 6;
        if (bits >= 8) { bits -= 8; out[o++] = (unsigned char)((acc >> bits) & 0xff); }
    }
    samples_rewrite(&out, &o);
    char *path = tmp_path("in");
    if (!path) { free(out); return NULL; }
    FILE *f = NULL;
    if (fopen_s(&f, path, "wb") != 0 || !f) { free(out); free(path); return NULL; }
    fwrite(out, 1, o, f); fclose(f); free(out);
    return path;
}

static int int_after(const char *p, const char *end, const char *key, int *out) {
    const char *q = strstr(p, key);
    if (!q || (end && q > end)) return 0;
    *out = atoi(q + strlen(key));
    return 1;
}

// Parse one unit object starting at p ("unit":..., ids..., "data":"..."). Returns
// pointer past it, or NULL. Fields are always written in this order by unit_json_fields.
static const char *parse_unit(const char *p, int *unit, int *a, int *b, char **path) {
    const char *u = strstr(p, "\"unit\":\"");
    const char *d = u ? strstr(u, "\"data\":\"") : NULL;
    if (!u || !d) return NULL;
    *unit = strncmp(u + 8, "fx", 2) == 0 ? U_FX : U_CH;
    *a = *b = 0;
    if (*unit == U_CH) int_after(u, d, "\"ch\":", a);
    else { int_after(u, d, "\"trk\":", a); int_after(u, d, "\"slot\":", b); }
    d += 8;
    const char *e = strchr(d, '"');
    if (!e) return NULL;
    *path = b64_to_tmpfile(d, (size_t)(e - d));
    return e + 1;
}

// Member: converge channels and plugin states to the leader's.
static void apply_plug_full(const char *m) {
    int nch = 0, unit, a, b, items = 0, k;
    char *path;
    void **list;
    int local = chan_list(&list);
    int_after(m, NULL, "\"nch\":", &nch);
    for (k = local - 1; k >= nch; k--) enqueue_unit(T_DELCH, U_CH, k, 0, 0, NULL);  // extra channels
    if (local > nch) local = nch;
    const char *p = strstr(m, "\"items\":[");
    unsigned char *keep = (unsigned char *)calloc(MAX_MIX * MAX_FX_SLOTS, 1);
    while (p && (p = parse_unit(p, &unit, &a, &b, &path)) != NULL) {
        if (!path) continue;
        if (unit == U_FX && a >= 0 && a < MAX_MIX && b >= 0 && b < MAX_FX_SLOTS) keep[a * MAX_FX_SLOTS + b] = 1;
        if (unit == U_CH && a >= local) { enqueue_unit(T_ADDCH, U_CH, a, -1, 0, path); local++; }
        else enqueue_unit(T_LOAD, unit, a, b, 1, path);
        items++;
    }
    {
        QItem q; memset(&q, 0, sizeof(q));
        q.type = T_FXSYNC; q.order = (int *)keep;
        enqueue(&q);
    }
    logmsg("PLUG full state received: leader has %d channels, %d units queued", nch, items);
}

// Errors that end the connection: status text + message box.
static const struct { const char *code, *status, *alert; } k_netErrors[] = {
    { "bad_password", "Wrong session password", "Wrong session password." },
    { "no_session", "Session not found",
      "That session isn't running.\n\nCheck the link, and ask the host whether they are still hosting." },
    { "full", "Session already active", "A session is already running on this server." },
    { "owner_required", "Server password needed",
      "This server needs its password to start a session.\n\nCtrl+click Host and enter it (whoever runs the server has it)." },
    { "bad_owner", "Wrong server password", "Wrong server password." },
    { "too_many_attempts", "Too many wrong passwords",
      "Too many wrong passwords from this computer.\n\nWait 10 minutes, then try again." },
    { "id_in_use", "Already in this session", "You are already in this session (from another FL?)." },
    { "session_full", "Session is full", "That session already has 8 people." },
    { "too_many_connections", "Too many connections", "Too many flcoop connections from your network right now." },
    { "notes_merge", "Update required (notes merge)",
      "This session merges simultaneous note edits. Update flcoop to join." },
    { "version_mismatch", "Version mismatch",
      "Your flcoop version does not match the host's version. Update flcoop to join." },
    { "bad_invite", "Convite invalido ou expirado", "Esse convite curto ja foi usado, expirou ou nao existe." },
    { "bad_resume", "Falha ao retomar host", "Token de retomada do host invalido ou ausente." },
    { "kicked", "Removido da sessao", "Voce foi removido da sessao pelo host." },
};

static void net_server_error(const char *m) {
    char pat[48];
    int i;
    if (strstr(m, "\"code\":\"zone_locked\"")) {
        int zid = 0;
        char owner[64] = "", hb[128];
        if (int_after(m, NULL, "\"zoneId\":", &zid) && zid > 0) {
            InterlockedExchange(&g_zoneFlashId, zid);
            g_zoneFlashUntil = GetTickCount() + 650;
        }
        fx_jstr(m, "ownerName", owner, sizeof(owner));
        sprintf_s(hb, sizeof(hb), "Bloqueado: zona travada por %s", owner[0] ? owner : "outro participante");
        fl_hint(hb);
        // Trigger local revert of the blocked Playlist/Pattern unit
        {
            FlimZoneDraw zones[32];
            int nZones = flim_imgui_get_zones(zones, 32, g_myId, g_isLeader ? 1 : 0);
            int zi;
            for (zi = 0; zi < nZones; zi++) {
                if (zones[zi].id == zid) {
                    char rkey[32], *rdup;
                    if (zones[zi].scope == FLIM_ZONE_PAT) sprintf_s(rkey, sizeof(rkey), "pat:%d", zones[zi].pat);
                    else sprintf_s(rkey, sizeof(rkey), "clips:%d", zones[zi].arr);
                    rdup = _strdup(rkey);
                    if (rdup) enqueue_unit(T_UNITREVERT, 0, 0, 0, 0, rdup);
                    break;
                }
            }
        }
        return;
    }
    if (strstr(m, "\"code\":\"zone_conflict\"") || strstr(m, "\"code\":\"zone_limit\"") ||
        strstr(m, "\"code\":\"not_leader\"") || strstr(m, "\"code\":\"locked\"") ||
        strstr(m, "\"code\":\"not_found\"") || strstr(m, "\"code\":\"no_snapshot\"") ||
        strstr(m, "\"code\":\"bad_json\"") || strstr(m, "\"code\":\"unknown\"")) {
        int zid = 0;
        char emsg[160] = "";
        if (int_after(m, NULL, "\"zoneId\":", &zid) && zid > 0) {
            InterlockedExchange(&g_zoneFlashId, zid);
            g_zoneFlashUntil = GetTickCount() + 650;
        }
        if (fx_jstr(m, "msg", emsg, sizeof(emsg)) && emsg[0]) fl_hint(emsg);
        else fl_hint("Acao recusada pelo servidor.");
        return;
    }
    if (strstr(m, "\"code\":\"bad_request\"")) {
        char emsg[160] = "";
        if (g_netState == NET_ON) {
            if (fx_jstr(m, "msg", emsg, sizeof(emsg)) && emsg[0]) fl_hint(emsg);
            return;
        }
        strcpy_s(g_netErr, sizeof(g_netErr), "Bad session password");
        if (fx_jstr(m, "msg", emsg, sizeof(emsg)) && emsg[0]) net_alert("%s", emsg);
        else net_alert("The session password must be 1 to 128 characters.");
        return;
    }
    for (i = 0; i < (int)(sizeof(k_netErrors) / sizeof(k_netErrors[0])); i++) {
        sprintf_s(pat, sizeof(pat), "\"code\":\"%s\"", k_netErrors[i].code);
        if (strstr(m, pat)) {
            strcpy_s(g_netErr, sizeof(g_netErr), k_netErrors[i].status);
            net_alert("%s", k_netErrors[i].alert);
            return;
        }
    }
}

// Hosting and welcomed: remember session + link + password (clicking the status shows them
// again) and show them.
static void hosted_ready(void) {
    char link[400];
    if (g_lhostPublicUrl[0]) sprintf_s(link, sizeof(link), "%s/%s", g_lhostPublicUrl, g_session);
    else session_link(&g_netUrl, g_session, link, sizeof(link));
    EnterCriticalSection(&g_netTextLock);
    sprintf_s(g_hostedText, sizeof(g_hostedText), "Session: %s\r\nLink: %s\r\nPassword: %s", g_session, link, g_hostPw);
    LeaveCriticalSection(&g_netTextLock);
    SecureZeroMemory(g_hostPw, sizeof(g_hostPw));
    logmsg("hosting session %s: %s", g_session, link);
    if (g_netBar) PostMessageW(g_netBar, WM_FLIM_HOSTED, 0, 0);
}

static void handle_msg_inner(const char *m) {
    uint32_t id, v;
    int unit, a, b;
    char *path;
    if (strstr(m, "\"t\":\"pong\"")) {
        const char *ts = strstr(m, "\"ts\":");
        if (ts) {
            ULONGLONG sent = _strtoui64(ts + 5, NULL, 10);
            ULONGLONG now = GetTickCount64();
            if (sent && now >= sent && now - sent < 60000) {
                InterlockedExchange(&g_pingMs, (LONG)(now - sent));
                if (g_netBar) PostMessageW(g_netBar, WM_FLIM_STATUS, 0, 0);
            }
        }
        return;
    }
    if (strstr(m, "\"t\":\"op\"")) {
        uint32_t seqNum = 0;
        if (jget_u32(m, "seq", &seqNum) && seqNum > g_lastSeq) g_lastSeq = seqNum;
    }
    if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"project.load\"")) {
        if (!g_isLeader) on_project_load(m);
        return;
    }
    if (hold_if_loading(m)) return;
    if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"state.req\"")) {
        // join / member re-sync: send the project (if leader is busy loading, defer until proj_done)
        if (g_isLeader) {
            if (g_projBusy) InterlockedExchange(&g_pendingStateReq, 1);
            else enqueue_unit(T_PROJSNAP, 0, 0, 0, 0, NULL);
        }
    } else if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"plug.full\"")) {
        if (!g_isLeader) apply_plug_full(m);
    } else if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"plug.state\"")) {
        if (parse_unit(m, &unit, &a, &b, &path) && path) enqueue_unit(T_LOAD, unit, a, b, 0, path);
    } else if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"chan.add\"")) {
        g_lastStructOpAt = GetTickCount();
        if (parse_unit(m, &unit, &a, &b, &path) && path) {
            int at = -1;
            int_after(m, NULL, "\"at\":", &at);
            enqueue_unit(T_ADDCH, U_CH, a, at, 0, path);
        }
    } else if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"chan.del\"")) {
        g_lastStructOpAt = GetTickCount();
        if (int_after(m, NULL, "\"ch\":", &a)) enqueue_unit(T_DELCH, U_CH, a, 0, 0, NULL);
    } else if (strstr(m, "\"t\":\"op\"") && (strstr(m, "\"kind\":\"notes.merge\"") || strstr(m, "\"kind\":\"notes.mergefull\"") ||
                                               strstr(m, "\"kind\":\"notes.mergereq\""))) {
        glow_note_sender(m);
        on_notes_merge(m);
    } else if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"notes.set\"")) {
        parse_notes_item(strstr(m, "\"kind\":\"notes.set\""), NULL);
    } else if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"notes.part\"")) {
        glow_note_sender(m);
        on_part(m, 1);
    } else if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"clips.part\"")) {
        glow_note_sender(m);
        on_part(m, 0);
    } else if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"clips.set\"")) {
        on_clips_set(m);
    } else if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"meta.set\"")) {
        on_meta_set(m);
    } else if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"pat.op\"")) {
        on_pat_op(m);
    } else if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"focus\"")) {
        on_focus(m);
    } else if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"cur\"")) {
        on_cursor(m);
    } else if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"jam.note\"")) {
        const char *f = strstr(m, "\"from\":\"");
        int ch = 0, note = -1, vel = 0;
        if (g_liveJamEnabled && int_after(m, NULL, "\"ch\":", &ch) &&
            int_after(m, NULL, "\"n\":", &note) && int_after(m, NULL, "\"v\":", &vel)) {
            flim_midi_bridge_jam_note(ch, note, vel);
            if (f && vel > 0) {
                char fromId[64];
                int fi = 0;
                for (f += 8; f[fi] && f[fi] != '"' && fi < (int)sizeof(fromId) - 1; fi++) fromId[fi] = f[fi];
                fromId[fi] = 0;
                if (fromId[0]) peer_note_activity(fromId, "jam");
            }
        }
    } else if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"notes.full\"")) {
        if (!g_isLeader) {
            unsigned char *keep = (unsigned char *)calloc(MAX_PAT, 1);
            const char *q = strstr(m, "\"items\":[");
            int cnt = 0;
            while (q && (q = parse_notes_item(q, keep)) != NULL) cnt++;
            QItem it; memset(&it, 0, sizeof(it));
            it.type = T_NOTESYNC; it.order = (int *)keep;
            enqueue(&it);
            logmsg("NOTES full state received: %d patterns", cnt);
        }
    } else if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"fx.clear\"")) {
        if (int_after(m, NULL, "\"trk\":", &a) && int_after(m, NULL, "\"slot\":", &b))
            enqueue_unit(T_FXCLEAR, U_FX, a, b, 0, NULL);
    } else if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"chan.order\"")) {
        int n = 0;
        const char *f = strstr(m, "\"from\":[");
        if (int_after(m, NULL, "\"n\":", &n) && f && n > 0 && n <= MAX_CH) {
            QItem q; memset(&q, 0, sizeof(q));
            q.type = T_ORDER;
            q.order = (int *)malloc(sizeof(int) * (size_t)(n + 1));
            if (q.order) {
                q.order[0] = n;
                f += 8;
                for (a = 0; a < n; a++) { q.order[a + 1] = (int)strtol(f, (char **)&f, 10); if (*f == ',') f++; }
                enqueue(&q);
            } else {
                logmsg("chan.order out of memory (%d channels)", n);
            }
        }
    } else if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"state.full\"")) {
        if (!g_isLeader) {
            apply_full_state(m);
            sync_state_set(0, NULL);
            if (g_netBar) PostMessageW(g_netBar, WM_FLIM_STATUS, 0, 0);
        }
    } else if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"state.digest\"")) {
        if (!g_isLeader && !g_projBusy && !closing_now()) {
            static DWORD lastRepairReq = 0;
            static int chDriftStreak = 0;
            DWORD now = GetTickCount();
            if (struct_sync_busy(now)) {
                chDriftStreak = 0;
            } else if (!g_lastLocalEditAt || now - g_lastLocalEditAt >= 3000) {
                uint32_t rCh = 0, rMix = 0, rPl = 0, lCh = 0, lMix = 0, lPl = 0;
                if (jget_u32(m, "ch", &rCh) && jget_u32(m, "mix", &rMix) && jget_u32(m, "pl", &rPl)) {
                    compute_domain_digests(&lCh, &lMix, &lPl);
                    int rawBadCh = (rCh != lCh), badMix = (rMix != lMix);
                    if (rawBadCh) chDriftStreak++;
                    else chDriftStreak = 0;
                    int badCh = (rawBadCh && chDriftStreak >= 2);
                    if (!rawBadCh && !badMix) {
                        if (sync_state_get(NULL, 0) != 0) {
                            sync_state_set(0, NULL);
                            if (g_netBar) PostMessageW(g_netBar, WM_FLIM_STATUS, 0, 0);
                        }
                    } else if ((badCh || badMix) && now - lastRepairReq >= 15000) {
                        char rep[128];
                        lastRepairReq = now;
                        sync_state_set(badCh ? 2 : 1, badCh ? "canais" : "mixer/params");
                        sprintf_s(rep, sizeof(rep), "{\"t\":\"op\",\"op\":{\"kind\":\"state.repair\",\"ch\":%d,\"mix\":%d,\"pl\":0}}", badCh, badMix);
                        ws_send(rep);
                        if (g_netBar) PostMessageW(g_netBar, WM_FLIM_STATUS, 0, 0);
                        logmsg("DRIFT detected (ch:%u!=%u streak=%d mix:%u!=%u): requested state.repair", lCh, rCh, chDriftStreak, lMix, rMix);
                    }
                }
            }
        }
    } else if (strstr(m, "\"t\":\"op\"") && strstr(m, "\"kind\":\"state.repair\"")) {
        DWORD now = GetTickCount();
        if (g_isLeader && !g_projBusy && !closing_now() && !struct_sync_busy(now)) {
            static DWORD lastProjRepair = 0;
            uint32_t needMix = 0, needCh = 0;
            jget_u32(m, "mix", &needMix);
            jget_u32(m, "ch", &needCh);
            if (needMix) send_full_state();
            if (needCh && (!lastProjRepair || now - lastProjRepair >= 60000)) {
                lastProjRepair = now;
                enqueue_unit(T_PROJSNAP, 0, 0, 0, 0, NULL);
            }
        }
    } else if (strstr(m, "\"t\":\"welcome\"")) {
        EnterCriticalSection(&g_netTextLock);
        strncpy_s(g_peersJson, sizeof(g_peersJson), m, _TRUNCATE);
        LeaveCriticalSection(&g_netTextLock);
        logmsg("server: %.300s", m);
        // our own role is the first "role" field; later ones belong to the peers list
        const char *r = strstr(m, "\"role\":\"");
        g_isLeader = r && strncmp(r + 8, "leader", 6) == 0;
        InterlockedExchange(&g_notesMerge, strstr(m, "\"notes\":\"merge\"") != NULL);   // the host's choice (old servers: locks)
        notes_merge_reseed_all();
        logmsg("NOTES this session %s simultaneous note edits", g_notesMerge ? "merges" : "locks per pattern + channel for");
        {   // our slot, and the session's key for the sample store
            const char *q = strstr(m, "\"session\":\""), *b = strstr(m, "\"blob\":\"");
            EnterCriticalSection(&g_netTextLock);
            if (q && isdigit((unsigned char)q[11]) && isdigit((unsigned char)q[12]) && q[13] == '"') {
                g_session[0] = q[11]; g_session[1] = q[12]; g_session[2] = 0;
            }
            sprintf_s(g_netShown, sizeof(g_netShown), "%s/%s", g_netRoot, g_session);
            LeaveCriticalSection(&g_netTextLock);
            if (b) samples_key(b + 8);
            const char *rt = strstr(m, "\"resume\":\"");
            if (rt) {
                int ri = 0; rt += 10;
                while (rt[ri] && rt[ri] != '"' && ri < (int)sizeof(g_resumeToken) - 1) { g_resumeToken[ri] = rt[ri]; ri++; }
                g_resumeToken[ri] = 0;
            }
            if (strstr(m, "\"ver_mismatch\":true")) {
                char hv[32] = "?";
                const char *vp = strstr(m, "\"host_ver\":\"");
                if (vp) {
                    int vi = 0; vp += 12;
                    while (vp[vi] && vp[vi] != '"' && vi < (int)sizeof(hv) - 1) { hv[vi] = vp[vi]; vi++; }
                    hv[vi] = 0;
                }
                net_info("Aviso de versao (S12): o host usa flcoop v%s e voce esta na v%s. Atualize o flcoop para evitar incompatibilidades.", hv, FLIM_VERSION);
            }
        }
        if (g_hosting && g_isLeader) hosted_ready();
        {
            uint32_t wSeq = 0, wEp = 0;
            if (jget_u32(m, "seq", &wSeq)) g_lastSeq = wSeq;
            if (jget_u32(m, "epoch", &wEp)) g_epoch = wEp;
        }
        sync_state_set(0, NULL);
        net_show_connected(m);
        if (!g_isLeader && !strstr(m, "\"replayed\":true")) ws_send("{\"t\":\"op\",\"op\":{\"kind\":\"state.req\"}}");
    } else if (strstr(m, "\"t\":\"op\"")) {
        if (strstr(m, "\"kind\":\"param.set\"") && jget_u32(m, "id", &id) && jget_u32(m, "v", &v)) {
            char from[64]; const char *f = strstr(m, "\"from\":\""); int i = 0;
            if (f) for (f += 8; f[i] && f[i] != '"' && i < (int)sizeof(from) - 1; i++) from[i] = f[i];
            from[i] = 0;
            COLORREF pclr = cursor_color(from[0] ? from : "?");
            param_pill_record(id, v, from, pclr);
            route_inbound(id, v, 0, (int)(0x80000000u | pclr));
        }
    } else if (strstr(m, "\"t\":\"project_swap\"")) {
        on_project_swap(m);
    } else if (strstr(m, "\"t\":\"lock_state\"")) {
        const char *p = strstr(m, "\"locks\":[");
        while (p && (p = strstr(p, "\"key\":\"param:")) != NULL) {
            uint32_t lid = (uint32_t)strtoul(p + 13, NULL, 16);
            const char *own = strstr(p, "\"owner\":\"");
            const char *end = strchr(p, '}');
            if (own && (!end || own < end)) {
                char oId[64];
                int oi = 0;
                for (own += 9; own[oi] && own[oi] != '"' && oi < (int)sizeof(oId) - 1; oi++) oId[oi] = own[oi];
                oId[oi] = 0;
                if (oId[0] && strcmp(oId, g_myId) != 0) {
                    Slot *s = slot_by_id(lid);
                    if (s) s->lockedByPeer = 1;
                }
            }
            p += 13;
        }
    } else if ((strstr(m, "\"t\":\"lock\"") || strstr(m, "\"t\":\"lock_released\"")) && on_unit_lock(m)) {
        // pattern / playlist lock (mutexing)
    } else if (strstr(m, "\"t\":\"lock\"") && jget_paramkey(m, &id)) {
        Slot *s = slot_by_id(id);
        int granted = strstr(m, "\"granted\":true") != NULL;
        char ownerPat[96]; sprintf_s(ownerPat, sizeof(ownerPat), "\"owner\":\"%s\"", g_myId);
        int mine = strstr(m, ownerPat) != NULL;
        if (s) {
            if (granted && !mine) s->lockedByPeer = 1;
            if (!granted && !mine) { s->lockedByMe = 0; s->lockedByPeer = 1; logmsg("lock denied id=0x%08x", id); }
        }
    } else if (strstr(m, "\"t\":\"lock_released\"") && jget_paramkey(m, &id)) {
        Slot *s = slot_by_id(id);
        if (s) s->lockedByPeer = 0;
    } else if (strstr(m, "\"t\":\"presence\"")) {
        EnterCriticalSection(&g_netTextLock);
        strncpy_s(g_peersJson, sizeof(g_peersJson), m, _TRUNCATE);
        LeaveCriticalSection(&g_netTextLock);
        InterlockedExchange(&g_focusResend, 1);           // a newcomer: tell them where we are
        logmsg("server: %.300s", m);
        net_show_connected(m);
    } else if (strstr(m, "\"t\":\"role_change\"")) {
        char peersCopy[4096] = "";
        int newLeader = strstr(m, "\"role\":\"leader\"") != NULL;
        const char *rt = strstr(m, "\"resume\":\"");
        InterlockedExchange(&g_isLeader, newLeader ? 1 : 0);
        if (rt) {
            int ri = 0; rt += 10;
            while (rt[ri] && rt[ri] != '"' && ri < (int)sizeof(g_resumeToken) - 1) { g_resumeToken[ri] = rt[ri]; ri++; }
            g_resumeToken[ri] = 0;
        } else if (!newLeader) {
            g_resumeToken[0] = 0;
        }
        fl_hint(newLeader ? "Voce agora e o HOST da sessao!" : "Host transferido para outro participante.");
        EnterCriticalSection(&g_netTextLock);
        strncpy_s(peersCopy, sizeof(peersCopy), g_peersJson, _TRUNCATE);
        LeaveCriticalSection(&g_netTextLock);
        net_show_connected(peersCopy);
        if (g_netBar) PostMessageW(g_netBar, WM_FLIM_STATUS, 0, 0);
    } else if (strstr(m, "\"t\":\"coop_state\"")) {
        if (strstr(m, "\"syncPlay\":true")) g_syncPlayEnabled = 1;
        else if (strstr(m, "\"syncPlay\":false")) g_syncPlayEnabled = 0;
        flim_imgui_on_coop_state(m);
        if (g_netBar) PostMessageW(g_netBar, WM_FLIM_STATUS, 0, 0);
    } else if (strstr(m, "\"t\":\"coop_fx\"")) {
        on_coop_fx(m);
    } else if (strstr(m, "\"t\":\"coop_export\"")) {
        flim_imgui_on_coop_export(m);
        if (g_netBar) PostMessageW(g_netBar, WM_FLIM_STATUS, 0, 0);
    } else if (strstr(m, "\"t\":\"error\"")) {
        logmsg("server: %.300s", m);
        net_server_error(m);
    } else if (strstr(m, "\"t\":\"leader_left\"")) {
        logmsg("server: %.300s", m);
        strcpy_s(g_netErr, sizeof(g_netErr), "The host left: session ended");
        net_alert("The host left: the session ended.");
    }
}

static void handle_msg(const char *m) {
    EnterCriticalSection(&g_handleMsgLock);
    handle_msg_inner(m);
    LeaveCriticalSection(&g_handleMsgLock);
}

// ---------------- samples ----------------
// Sample files travel with the data that uses them. FLP event 196 (a channel's sample path,
// UTF-16) appears in .flp files and in saved channel states alike, so the same code covers
// project loads (project.load) and live channel changes (plug.state / chan.add).
// Sender (outbox thread): the op lists the samples its data references,
//   "samples":[{"p":<base64 UTF-16 path as written in the data>,"h":<sha256 hex>,"s":<bytes>}],
// after uploading the files the server doesn't have yet to its blob store (HTTP next to the
// WebSocket: /blobs/missing, /blob/<sha256>; see server/src/blobs.ts). More than
// SAMPLE_ASK_BYTES to upload at once -> Yes/No dialog first; "No" leaves those samples out
// (and they are not asked about again this session). Every op queued behind waits, so the
// order of ops is kept.
// Receiver (inbox thread): before an op that lists samples is handled, each sample is found
// locally (same path with the same content, or any file known to have that content) or
// downloaded into Documents\flim\samples\<hash>\; the paths in the op's data are then rewritten
// to the local files. Later ops wait behind it, again to keep the order.
// Samples inside plugin states (event 213, the plugin's own data) travel the same way: paths
// are found in Image-Line's tag/length/value layout (FPC and other newer IL plugins; rewritten
// with every enclosing length fixed), and as plain absolute UTF-16 / ANSI paths anywhere else in
// the data (any other plugin). Those get a local alias of exactly the same length (a hard link
// to the downloaded file), so length fields inside a format we don't know stay valid.
// Compressed / encrypted states (Kontakt...) show no paths and are left as they are.
#define EV_SAMPLE_PATH   196
#define EV_PLUGIN_DATA   213
#define SAMPLE_ASK_BYTES (50ull * 1024 * 1024)
#define SAMPLE_MAX_BYTES (2000ull * 1024 * 1024)
#define SAMPLE_PATH_MAX  1024
#define BLOB_CHUNK       (256 * 1024)

typedef struct { wchar_t *path; uint64_t size; FILETIME mt; char hex[65]; } HashEnt;
typedef struct { wchar_t *from, *to; } PathMap;
typedef struct OutItem { char *msg; unsigned char *blob; size_t blobn; struct OutItem *next; } OutItem;
typedef struct InItem { char *msg; struct InItem *next; } InItem;

static HashEnt *g_hashes;  static int g_nhash, g_caphash;    // content hash per local file (path+size+mtime)
static PathMap *g_pmap;    static int g_npmap, g_cappmap;    // receiver: path in peer data -> local file
static char (*g_declined)[65]; static int g_ndeclined, g_capdeclined;   // "No" in the upload dialog
static CRITICAL_SECTION g_sampleLock, g_outLock, g_inLock;                        // all of the above + the blob server address
static NetUrl  g_blobUrl;
static char    g_blobKey[65];                                // the session's sample store key (welcome)
static volatile LONG g_blobOn = 0;
static int     g_noLocal = 0;                                // FLIM_SAMPLE_NOLOCAL=1 (tests): ignore local copies
static OutItem *g_outHead, *g_outTail;
static int     g_outBusy;
static InItem  *g_inHead, *g_inTail;
static int     g_inBusy;
static HANDLE  g_outEvt, g_inEvt;
static DWORD   g_xferShown;

typedef struct { BCRYPT_ALG_HANDLE alg; BCRYPT_HASH_HANDLE h; } Sha;
static int sha_begin(Sha *s) {
    memset(s, 0, sizeof(*s));
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&s->alg, BCRYPT_SHA256_ALGORITHM, NULL, 0))) return 0;
    if (!BCRYPT_SUCCESS(BCryptCreateHash(s->alg, &s->h, NULL, 0, NULL, 0, 0))) { BCryptCloseAlgorithmProvider(s->alg, 0); return 0; }
    return 1;
}
static void sha_add(Sha *s, const void *p, size_t n) { BCryptHashData(s->h, (PUCHAR)p, (ULONG)n, 0); }
static void sha_end(Sha *s, char hex[65]) {
    UCHAR d[32];
    int i;
    BCryptFinishHash(s->h, d, 32, 0);
    BCryptDestroyHash(s->h);
    BCryptCloseAlgorithmProvider(s->alg, 0);
    for (i = 0; i < 32; i++) sprintf_s(hex + i * 2, 3, "%02x", d[i]);
}
static int is_hex64(const char *h) {
    int i;
    for (i = 0; i < 64; i++) if (!((h[i] >= '0' && h[i] <= '9') || (h[i] >= 'a' && h[i] <= 'f'))) return 0;
    return 1;
}

// Transfer progress in the toolbar status.
static void xfer_show(int force) {
    DWORD now = GetTickCount();
    InterlockedExchange(&g_xferActive, 1);
    if (!force && now - g_xferShown < 250) return;
    g_xferShown = now;
    net_status(NET_ON, "%s samples: %.1f / %.1f MB", g_xferWhat, g_xferDone / 1048576.0, g_xferTotal / 1048576.0);
    if (g_netBar) PostMessageW(g_netBar, WM_FLIM_STATUS, 0, 0);
}
static void xfer_end(void) {
    char peersCopy[4096] = "";
    InterlockedExchange(&g_xferActive, 0);
    EnterCriticalSection(&g_netTextLock);
    strncpy_s(peersCopy, sizeof(peersCopy), g_peersJson, _TRUNCATE);
    LeaveCriticalSection(&g_netTextLock);
    if (peersCopy[0]) net_show_connected(peersCopy);
    if (g_netBar) PostMessageW(g_netBar, WM_FLIM_STATUS, 0, 0);
}

static int file_info(const wchar_t *p, uint64_t *size, FILETIME *mt) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(p, GetFileExInfoStandard, &a) || (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return 0;
    *size = ((uint64_t)a.nFileSizeHigh << 32) | a.nFileSizeLow;
    if (mt) *mt = a.ftLastWriteTime;
    return 1;
}
static int is_abs_path(const wchar_t *p) {
    return (iswalpha(p[0]) && p[1] == L':' && (p[2] == L'\\' || p[2] == L'/')) || (p[0] == L'\\' && p[1] == L'\\');
}

static int hash_file(const wchar_t *p, char hex[65]) {
    HANDLE f = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    unsigned char *buf;
    DWORD got;
    Sha s;
    int ok = 1;
    if (f == INVALID_HANDLE_VALUE) return 0;
    if (!sha_begin(&s)) { CloseHandle(f); return 0; }
    buf = (unsigned char *)malloc(BLOB_CHUNK * 4);
    for (;;) {
        if (!ReadFile(f, buf, BLOB_CHUNK * 4, &got, NULL)) { ok = 0; break; }
        if (!got) break;
        sha_add(&s, buf, got);
    }
    sha_end(&s, hex);
    free(buf);
    CloseHandle(f);
    return ok;
}

static void hash_put(const wchar_t *p, uint64_t size, FILETIME mt, const char *hex) {
    int i;
    EnterCriticalSection(&g_sampleLock);
    for (i = 0; i < g_nhash && _wcsicmp(g_hashes[i].path, p) != 0; i++) {}
    if (i == g_nhash) {
        if (g_nhash == g_caphash) { g_caphash = g_caphash ? g_caphash * 2 : 256; g_hashes = (HashEnt *)realloc(g_hashes, sizeof(HashEnt) * g_caphash); }
        g_hashes[g_nhash].path = _wcsdup(p);
        g_nhash++;
    }
    g_hashes[i].size = size; g_hashes[i].mt = mt;
    strcpy_s(g_hashes[i].hex, sizeof(g_hashes[i].hex), hex);
    LeaveCriticalSection(&g_sampleLock);
}

// Content hash of a local file (cached while path, size and mtime stay the same).
static int sample_hash(const wchar_t *p, char hex[65], uint64_t *size) {
    FILETIME mt;
    uint64_t sz;
    int i, hit = 0;
    if (!file_info(p, &sz, &mt) || sz > SAMPLE_MAX_BYTES) return 0;
    EnterCriticalSection(&g_sampleLock);
    for (i = 0; i < g_nhash; i++)
        if (_wcsicmp(g_hashes[i].path, p) == 0 && g_hashes[i].size == sz && CompareFileTime(&g_hashes[i].mt, &mt) == 0) {
            strcpy_s(hex, 65, g_hashes[i].hex); hit = 1; break;
        }
    LeaveCriticalSection(&g_sampleLock);
    if (!hit) {
        if (!hash_file(p, hex)) return 0;
        hash_put(p, sz, mt, hex);
    }
    *size = sz;
    return 1;
}

// Any local file known to have this content (and unchanged since it was hashed).
static int find_by_hash(const char *hex, wchar_t *out, int cap) {
    int i, found = 0;
    EnterCriticalSection(&g_sampleLock);
    for (i = 0; i < g_nhash && !found; i++) {
        uint64_t sz;
        FILETIME mt;
        if (strcmp(g_hashes[i].hex, hex) != 0) continue;
        if (!file_info(g_hashes[i].path, &sz, &mt) || sz != g_hashes[i].size || CompareFileTime(&g_hashes[i].mt, &mt) != 0) continue;
        wcsncpy_s(out, cap, g_hashes[i].path, _TRUNCATE);
        found = 1;
    }
    LeaveCriticalSection(&g_sampleLock);
    return found;
}

static void map_set(const wchar_t *from, const wchar_t *to) {
    int i;
    EnterCriticalSection(&g_sampleLock);
    for (i = 0; i < g_npmap && wcscmp(g_pmap[i].from, from) != 0; i++) {}
    if (!to) {
        if (i < g_npmap) { free(g_pmap[i].from); free(g_pmap[i].to); g_pmap[i] = g_pmap[--g_npmap]; }
    } else {
        if (i == g_npmap) {
            if (g_npmap == g_cappmap) { g_cappmap = g_cappmap ? g_cappmap * 2 : 64; g_pmap = (PathMap *)realloc(g_pmap, sizeof(PathMap) * g_cappmap); }
            g_pmap[g_npmap].from = _wcsdup(from);
            g_pmap[g_npmap].to = NULL;
            g_npmap++;
        }
        free(g_pmap[i].to);
        g_pmap[i].to = _wcsdup(to);
    }
    LeaveCriticalSection(&g_sampleLock);
}

static int declined(const char *hex) {
    int i, r = 0;
    EnterCriticalSection(&g_sampleLock);
    for (i = 0; i < g_ndeclined && !r; i++) r = strcmp(g_declined[i], hex) == 0;
    LeaveCriticalSection(&g_sampleLock);
    return r;
}
static void decline(const char *hex) {
    EnterCriticalSection(&g_sampleLock);
    if (g_ndeclined == g_capdeclined) { g_capdeclined = g_capdeclined ? g_capdeclined * 2 : 64; g_declined = (char (*)[65])realloc(g_declined, 65 * (size_t)g_capdeclined); }
    strcpy_s(g_declined[g_ndeclined++], 65, hex);
    LeaveCriticalSection(&g_sampleLock);
}

// %FLStudioUserData% = <"Shared data" from FL's registry paths>\FL Studio
static void fl_user_data(wchar_t *out, int cap) {
    DWORD n = (DWORD)cap * 2;
    size_t l;
    out[0] = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Image-Line\\Shared\\Paths", L"Shared data", RRF_RT_REG_SZ, NULL, out, &n) != ERROR_SUCCESS || !out[0]) {
        DWORD k = GetEnvironmentVariableW(L"USERPROFILE", out, cap);
        if (!k || k >= (DWORD)cap) out[0] = 0;
        wcscat_s(out, cap, L"\\Documents\\Image-Line\\");
    }
    l = wcslen(out);
    if (l && out[l - 1] != L'\\') wcscat_s(out, cap, L"\\");
    wcscat_s(out, cap, L"FL Studio");
}
// A sample path as FL writes it -> a local file path. 0 = not a transferable file
// (factory data and other FL placeholders: every install has those).
static int expand_path(const wchar_t *p, wchar_t *out, int cap) {
    static const wchar_t UD[] = L"%FLStudioUserData%";
    size_t ul = wcslen(UD);
    if (p[0] != L'%') { if (wcslen(p) >= (size_t)cap) return 0; wcscpy_s(out, cap, p); return is_abs_path(out); }
    if (_wcsnicmp(p, UD, ul) != 0) return 0;
    fl_user_data(out, cap);
    if (wcslen(out) + wcslen(p + ul) >= (size_t)cap) return 0;
    wcscat_s(out, cap, p + ul);
    return 1;
}

// ---- FLP / .fst images ----
// Walk the events of an FLP image ("FLhd" header chunk, then one "FLdt" chunk). cb gets each
// event: id, payload, and the event's byte range [at, end). Returns 0 if d is no FLP image.
static int flp_walk(const unsigned char *d, size_t n, flpev_t cb, void *ctx) {
    size_t o, hl;
    if (!d || n < 22 || memcmp(d, "FLhd", 4) != 0) return 0;
    hl = *(const uint32_t *)(d + 4);
    o = 8 + hl;
    if (o + 8 > n || memcmp(d + o, "FLdt", 4) != 0) return 0;
    o += 8;
    while (o < n) {
        size_t at = o, len = 0;
        int id = d[o++];
        if (id < 64) len = 1;
        else if (id < 128) len = 2;
        else if (id < 192) len = 4;
        else {
            int s = 0;
            for (;;) {
                unsigned char b;
                if (o >= n || s > 28) return 0;
                b = d[o++];
                len |= (size_t)(b & 0x7f) << s;
                s += 7;
                if (!(b & 0x80)) break;
            }
        }
        if (o + len > n) return 0;
        if (cb && !cb(ctx, id, d + o, len, at, o + len)) break;
        o += len;
    }
    return 1;
}

static void ev_wstr(const unsigned char *p, size_t n, wchar_t *out, int cap) {
    size_t k = n / 2;
    if (k >= (size_t)cap) k = (size_t)cap - 1;
    memcpy(out, p, k * 2);
    out[k] = 0;
}

typedef struct { wchar_t **paths; int n, cap; } PathList;
static void pathlist_add(PathList *L, const wchar_t *w) {
    int i;
    if (!w[0]) return;
    for (i = 0; i < L->n; i++) if (wcscmp(L->paths[i], w) == 0) return;
    if (L->n == L->cap) { L->cap = L->cap ? L->cap * 2 : 16; L->paths = (wchar_t **)realloc(L->paths, sizeof(wchar_t *) * L->cap); }
    L->paths[L->n++] = _wcsdup(w);
}

// ---- paths inside plugin data ----
static int audio_ext(const wchar_t *w, size_t n) {
    static const wchar_t *const EXT[] = { L".wav", L".mp3", L".ogg", L".flac", L".aif", L".aiff", L".wv", L".rx2", L".rex", L".sf2" };
    size_t i, k;
    for (i = 0; i < sizeof(EXT) / sizeof(EXT[0]); i++) {
        k = wcslen(EXT[i]);
        if (n > k && _wcsnicmp(w + n - k, EXT[i], k) == 0) return 1;
    }
    return 0;
}
// [tag u32][length u64][payload] records exactly covering v[a, b)?
static int tlv_valid(const unsigned char *v, size_t a, size_t b) {
    if (a >= b) return 0;
    while (a < b) {
        uint64_t ln;
        if (b - a < 12) return 0;
        ln = *(const uint64_t *)(v + a + 4);
        if (ln > b - a - 12) return 0;
        a += 12 + (size_t)ln;
    }
    return 1;
}
// Image-Line plugin data: a 4-byte header (FPC) or none, then TLV records. -1 = not that layout.
static int tlv_start(const unsigned char *v, size_t n) {
    if (tlv_valid(v, 4, n)) return 4;
    if (tlv_valid(v, 0, n)) return 0;
    return -1;
}
// A TLV payload that is a sample path (UTF-16, optional trailing NUL) -> out. 0 = not one.
static int tlv_path(const unsigned char *p, size_t n, wchar_t *out, int cap) {
    size_t k = n / 2, i;
    if (n < 8 || (n & 1) || k >= (size_t)cap) return 0;
    memcpy(out, p, k * 2);
    out[k] = 0;
    if (k && !out[k - 1]) k--;
    for (i = 0; i < k; i++) if (out[i] < 32) return 0;
    out[k] = 0;
    return (is_abs_path(out) || out[0] == L'%') && audio_ext(out, k);
}
static void tlv_collect(const unsigned char *v, size_t a, size_t b, int depth, PathList *L) {
    wchar_t w[SAMPLE_PATH_MAX];
    while (a < b) {
        size_t s = a + 12, e = s + (size_t)*(const uint64_t *)(v + a + 4);
        if (tlv_path(v + s, e - s, w, SAMPLE_PATH_MAX)) pathlist_add(L, w);
        else if (depth < 8 && tlv_valid(v, s, e)) tlv_collect(v, s, e, depth + 1, L);
        a = e;
    }
}
// Plain absolute paths anywhere in the data: "X:\..." / "\\..." as UTF-16LE or ANSI,
// ending in an audio extension. *wide tells which encoding was found (for the rewrite).
static size_t raw_path_at(const unsigned char *v, size_t i, size_t n, int wide, wchar_t *out, int cap) {
    size_t k = 0, step = wide ? 2 : 1;
    while (i + k * step + step <= n && k + 1 < (size_t)cap) {
        unsigned c = wide ? *(const uint16_t *)(v + i + k * step) : v[i + k * step];
        if (c < 32 || c == '"' || c == '*' || c == '?' || c == '<' || c == '>' || c == '|') break;
        out[k++] = (wchar_t)c;
    }
    out[k] = 0;
    if (!wide && k) {                                       // ANSI: decode with the system code page
        char a[SAMPLE_PATH_MAX];
        size_t j;
        for (j = 0; j < k; j++) a[j] = (char)v[i + j];
        a[k] = 0;
        if (!MultiByteToWideChar(CP_ACP, 0, a, -1, out, cap)) return 0;
    }
    while (k > 4 && !audio_ext(out, wcslen(out))) {         // the string may run on into other data
        out[--k] = 0;
        if (!wide) { out[0] = 0; return 0; }
    }
    return is_abs_path(out) && audio_ext(out, wcslen(out)) ? k : 0;
}
static int raw_starts(const unsigned char *v, size_t i, size_t n, int wide) {
    size_t st = wide ? 2 : 1;
    unsigned c0, c1, c2;
    if (i + 3 * st > n) return 0;
    c0 = wide ? *(const uint16_t *)(v + i) : v[i];
    c1 = wide ? *(const uint16_t *)(v + i + st) : v[i + st];
    c2 = wide ? *(const uint16_t *)(v + i + 2 * st) : v[i + 2 * st];
    if (wide && (v[i + 1] || v[i + 3])) return 0;
    return ((c0 | 0x20) >= 'a' && (c0 | 0x20) <= 'z' && c1 == ':' && c2 == '\\') || (c0 == '\\' && c1 == '\\');
}
static void raw_collect(const unsigned char *v, size_t n, PathList *L) {
    wchar_t w[SAMPLE_PATH_MAX];
    size_t i, k;
    int wide;
    for (wide = 1; wide >= 0; wide--)
        for (i = 0; i + 8 < n; i++)
            if (raw_starts(v, i, n, wide) && (k = raw_path_at(v, i, n, wide, w, SAMPLE_PATH_MAX)) != 0) {
                pathlist_add(L, w);
                i += k * (wide ? 2 : 1) - 1;
            }
}

static int collect_cb(void *ctx, int id, const unsigned char *p, size_t n, size_t at, size_t end) {
    PathList *L = (PathList *)ctx;
    wchar_t w[SAMPLE_PATH_MAX];
    (void)at; (void)end;
    if (id == EV_PLUGIN_DATA && n >= 12) {
        int st = tlv_start(p, n);
        if (st >= 0) tlv_collect(p, (size_t)st, n, 0, L);
        raw_collect(p, n, L);
        return 1;
    }
    if (id != EV_SAMPLE_PATH || n < 4) return 1;
    ev_wstr(p, n, w, SAMPLE_PATH_MAX);
    pathlist_add(L, w);
    return 1;
}
static void pathlist_free(PathList *L) {
    int i;
    for (i = 0; i < L->n; i++) free(L->paths[i]);
    free(L->paths);
    memset(L, 0, sizeof(*L));
}

typedef struct { unsigned char *o; size_t n, cap; int changed; const unsigned char *d; } RewriteCtx;
static void rw_put(RewriteCtx *c, const void *p, size_t n) {
    if (c->n + n > c->cap) { c->cap = (c->n + n) * 2 + 1024; c->o = (unsigned char *)realloc(c->o, c->cap); }
    memcpy(c->o + c->n, p, n);
    c->n += n;
}
static void rw_event(RewriteCtx *c, int id, const unsigned char *p, size_t len) {
    unsigned char b = (unsigned char)id;
    size_t v = len;
    rw_put(c, &b, 1);
    do { b = (unsigned char)(v & 0x7f); v >>= 7; if (v) b |= 0x80; rw_put(c, &b, 1); } while (v);
    rw_put(c, p, len);
}
static const wchar_t *map_find(const wchar_t *from) {   // caller holds g_sampleLock
    int i;
    for (i = 0; i < g_npmap; i++) if (wcscmp(g_pmap[i].from, from) == 0) return g_pmap[i].to;
    return NULL;
}
// TLV records of v[a, b) into c, mapped path leaves replaced (lengths follow). Caller holds g_sampleLock.
static void tlv_rewrite(const unsigned char *v, size_t a, size_t b, int depth, RewriteCtx *c) {
    wchar_t w[SAMPLE_PATH_MAX];
    while (a < b) {
        size_t s = a + 12, e = s + (size_t)*(const uint64_t *)(v + a + 4);
        const wchar_t *to = tlv_path(v + s, e - s, w, SAMPLE_PATH_MAX) ? map_find(w) : NULL;
        RewriteCtx sub;
        uint64_t ln;
        memset(&sub, 0, sizeof(sub));
        if (to) {
            int nul = e - s >= 2 && !v[e - 1] && !v[e - 2];
            rw_put(&sub, to, wcslen(to) * 2);
            if (nul) rw_put(&sub, L"", 2);
            c->changed = 1;
        } else if (depth < 8 && tlv_valid(v, s, e)) {
            sub.d = v;
            tlv_rewrite(v, s, e, depth + 1, &sub);
            if (sub.changed) c->changed = 1;
        } else rw_put(&sub, v + s, e - s);
        ln = sub.n;
        rw_put(c, v + a, 4);
        rw_put(c, &ln, 8);
        if (sub.n) rw_put(c, sub.o, sub.n);
        free(sub.o);
        a = e;
    }
}
static void samples_dir(wchar_t *out, int cap);
// A local name for `to` that is exactly `len` characters long (plain paths in plugin data
// keep their length): <samples>\<folder>\<name>, a hard link (or copy) of the file.
static int alias_path(const wchar_t *to, size_t len, wchar_t *out, int cap) {
    wchar_t dir[MAX_PATH], name[MAX_PATH], folder[MAX_PATH], h[17];
    const wchar_t *b = to + wcslen(to), *ext;
    size_t fixed, k, i;
    uint64_t fh = 1469598103934665603ull;
    while (b > to && b[-1] != L'\\') b--;
    ext = wcsrchr(b, L'.');
    samples_dir(dir, MAX_PATH);
    wcscpy_s(name, MAX_PATH, b);
    fixed = wcslen(dir) + 2;                                // two backslashes
    if (fixed + wcslen(name) + 1 > len) {                   // too long: a short name keeps the extension
        swprintf_s(name, MAX_PATH, L"s%s", ext ? ext : L"");
        if (fixed + wcslen(name) + 1 > len) return 0;
    }
    k = len - fixed - wcslen(name);
    if (k >= MAX_PATH || len >= (size_t)cap) return 0;
    for (i = 0; to[i]; i++) { fh ^= to[i]; fh *= 1099511628211ull; }
    swprintf_s(h, 17, L"%016llx", (unsigned long long)fh);
    for (i = 0; i < k; i++) folder[i] = i < 16 ? h[i] : L'_';
    folder[k] = 0;
    swprintf_s(out, cap, L"%s\\%s\\%s", dir, folder, name);
    if (wcslen(out) != len) return 0;
    if (file_exists_w(out)) {                               // made earlier: must be this file (short names can collide)
        uint64_t sa, sb;
        if (!file_info(out, &sa, NULL) || !file_info(to, &sb, NULL) || sa != sb) return 0;
    } else {
        wchar_t d2[MAX_PATH * 2];
        swprintf_s(d2, MAX_PATH * 2, L"%s\\%s", dir, folder);
        SHCreateDirectoryExW(NULL, d2, NULL);
        if (!CreateHardLinkW(out, to, NULL) && !CopyFileW(to, out, TRUE)) return 0;
    }
    return 1;
}
// Same-length replacement of plain paths in plugin data (in place). Caller holds g_sampleLock.
static int raw_rewrite(unsigned char *v, size_t n) {
    wchar_t w[SAMPLE_PATH_MAX], al[SAMPLE_PATH_MAX];
    size_t i, k, j;
    int wide, changed = 0;
    for (wide = 1; wide >= 0; wide--)
        for (i = 0; i + 8 < n; i++) {
            const wchar_t *to;
            if (!raw_starts(v, i, n, wide) || (k = raw_path_at(v, i, n, wide, w, SAMPLE_PATH_MAX)) == 0) continue;
            to = map_find(w);
            if (to && wcslen(w) == k && alias_path(to, k, al, SAMPLE_PATH_MAX)) {
                int ascii = 1;
                for (j = 0; j < k; j++) ascii &= al[j] < 128;
                if (wide) memcpy(v + i, al, k * 2);
                else if (ascii) for (j = 0; j < k; j++) v[i + j] = (unsigned char)al[j];
                else { logmsg("SAMPLES %S: no same-length local name, it will be missing", w); i += k - 1; continue; }
                changed = 1;
                logmsg("SAMPLES plugin data: %S -> %S", w, al);
            } else if (to) logmsg("SAMPLES %S: no same-length local name, it will be missing", w);
            i += k * (wide ? 2 : 1) - 1;
        }
    return changed;
}

// Caller holds g_sampleLock.
static int rewrite_cb(void *ctx, int id, const unsigned char *p, size_t n, size_t at, size_t end) {
    RewriteCtx *c = (RewriteCtx *)ctx;
    wchar_t w[SAMPLE_PATH_MAX];
    int i;
    if (id == EV_PLUGIN_DATA && n >= 12) {
        RewriteCtx t;
        int st = tlv_start(p, n), ch = 0;
        memset(&t, 0, sizeof(t));
        if (st >= 0) {
            t.d = p;
            rw_put(&t, p, (size_t)st);
            tlv_rewrite(p, (size_t)st, n, 0, &t);
            ch = t.changed;
        } else rw_put(&t, p, n);
        if (raw_rewrite(t.o, t.n)) ch = 1;
        if (ch) { rw_event(c, id, t.o, t.n); c->changed = 1; }
        else rw_put(c, c->d + at, end - at);
        free(t.o);
        return 1;
    }
    if (id == EV_SAMPLE_PATH && n >= 4) {
        ev_wstr(p, n, w, SAMPLE_PATH_MAX);
        for (i = 0; i < g_npmap; i++) {
            if (wcscmp(g_pmap[i].from, w) != 0) continue;
            rw_event(c, id, (const unsigned char *)g_pmap[i].to, (wcslen(g_pmap[i].to) + 1) * 2);   // UTF-16LE + NUL
            c->changed = 1;
            return 1;
        }
    }
    rw_put(c, c->d + at, end - at);
    return 1;
}

// Receiver: point the sample paths in an inbound .flp / .fst image at the local files.
static void samples_rewrite(unsigned char **d, size_t *n) {
    RewriteCtx c;
    size_t start;
    int ok;
    if (!g_npmap || !*d || *n < 22 || memcmp(*d, "FLhd", 4) != 0) return;
    start = 8 + *(const uint32_t *)(*d + 4) + 8;
    if (start > *n) return;
    memset(&c, 0, sizeof(c));
    c.d = *d;
    rw_put(&c, *d, start);
    EnterCriticalSection(&g_sampleLock);
    ok = flp_walk(*d, *n, rewrite_cb, &c);
    LeaveCriticalSection(&g_sampleLock);
    if (!ok || !c.changed) { free(c.o); return; }
    *(uint32_t *)(c.o + start - 4) = (uint32_t)(c.n - start);        // FLdt chunk length
    logmsg("SAMPLES paths rewritten to local files (%zu -> %zu bytes)", *n, c.n);
    free(*d);
    *d = c.o;
    *n = c.n;
}

// ---- diagnostics: which events differ between two states of one unit ----
#define DIFF_MAXEV 512
typedef struct { int n; int id[DIFF_MAXEV]; const unsigned char *p[DIFF_MAXEV]; size_t len[DIFF_MAXEV]; } EvList;

static int evlist_cb(void *ctx, int id, const unsigned char *p, size_t n, size_t at, size_t end) {
    EvList *L = (EvList *)ctx;
    (void)at; (void)end;
    if (L->n >= DIFF_MAXEV) return 0;
    L->id[L->n] = id; L->p[L->n] = p; L->len[L->n] = n; L->n++;
    return 1;
}

// Main thread only (static lists).
static void state_diff_log(const char *what, const unsigned char *a, size_t an, const unsigned char *b, size_t bn) {
    static EvList A, B;
    char line[700];
    int o, i, shown = 0;
    A.n = B.n = 0;
    if (!flp_walk(a, an, evlist_cb, &A) || !flp_walk(b, bn, evlist_cb, &B)) { logmsg("DIFF %s: not FLP images", what); return; }
    o = sprintf_s(line, sizeof(line), "DIFF %s (%zu -> %zu bytes, %d -> %d events):", what, an, bn, A.n, B.n);
    for (i = 0; i < A.n && i < B.n && shown < 8 && o < (int)sizeof(line) - 80; i++) {
        size_t k, m = A.len[i] < B.len[i] ? A.len[i] : B.len[i];
        if (A.id[i] != B.id[i]) { o += sprintf_s(line + o, sizeof(line) - o, " #%d ev%d->ev%d (out of step)", i, A.id[i], B.id[i]); break; }
        if (A.len[i] == B.len[i] && memcmp(A.p[i], B.p[i], m) == 0) continue;
        for (k = 0; k < m && A.p[i][k] == B.p[i][k]; k++) {}
        o += sprintf_s(line + o, sizeof(line) - o, " #%d ev%d len %zu->%zu @%zu %02x->%02x", i, A.id[i], A.len[i], B.len[i], k,
                       k < A.len[i] ? A.p[i][k] : 0, k < B.len[i] ? B.p[i][k] : 0);
        shown++;
    }
    if (!shown && A.n == B.n) o += sprintf_s(line + o, sizeof(line) - o, " events identical (header only)");
    logmsg("%s", line);
}

// ---- same FL build for everyone ----
// An older FL asks "continue loading anyway?" in the middle of loading a project or preset saved
// by a newer FL (25.1: its own Yes / No / Get latest version box), and "Yes" there, inside a load
// flim makes, crashes FL (25.1.6.4997: a double free right after it; FL's own File > Open
// survives). Marking the data with the older version doesn't help: FL then calls the newer data
// invalid. Projects go leader -> member, but plugin / channel states go both ways, so a session
// needs one FL build. The leader's project carries the leader's (FLP event 199): a member with a
// different build doesn't load it, says why and leaves.
#define EV_FL_VERSION 199

// a.b.c.d compared numerically: <0, 0, >0
static int ver_cmp(const char *x, const char *y) {
    int i;
    for (i = 0; i < 4; i++) {
        long a = strtol(x, (char **)&x, 10), b = strtol(y, (char **)&y, 10);
        if (a != b) return a < b ? -1 : 1;
        if (*x == '.') x++;
        if (*y == '.') y++;
    }
    return 0;
}

static int version_cb(void *ctx, int id, const unsigned char *p, size_t n, size_t at, size_t end) {
    char *out = (char *)ctx;
    (void)at; (void)end;
    if (id != EV_FL_VERSION) return 1;
    if (n && !p[n - 1]) n--;
    if (n > 31) n = 31;
    memcpy(out, p, n);
    out[n] = 0;
    return 0;                                   // found: stop
}

// The FL version an .flp image was saved with ("" if none). 1 if it isn't this FL's.
static int flp_other_build(const unsigned char *d, size_t n, char *theirs, char *mine) {
    theirs[0] = 0;
    WideCharToMultiByte(CP_UTF8, 0, g_fl.build, -1, mine, 32, NULL, NULL);
    flp_walk(d, n, version_cb, theirs);
    return theirs[0] && ver_cmp(theirs, mine) != 0;
}

// ---------------- E6: Missing VSTs check on inbound .flp ----------------
#define EV_PLUGIN_NAME 201
#define E6_MAX_PLUGS   48
#define E6_MAX_LOCAL   4096

typedef struct {
    char names[E6_MAX_PLUGS][64];
    int  n;
    int  expectWrapper;
} E6FlpCtx;

typedef struct {
    char keys[E6_MAX_LOCAL][64];
    int  n;
} E6LocalSet;

static void e6_norm(const char *in, char *out, int cap) {
    int o = 0;
    const char *p;
    for (p = in; *p && o < cap - 1; p++) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c)) out[o++] = (char)tolower(c);
    }
    out[o] = 0;
    if (o > 3 && strcmp(out + o - 3, "x64") == 0) out[o - 3] = 0;
    else if (o > 3 && strcmp(out + o - 3, "x86") == 0) out[o - 3] = 0;
    else if (o > 2 && strcmp(out + o - 2, "64") == 0) out[o - 2] = 0;
}

static void e6_add_flp_plug(E6FlpCtx *c, const char *raw) {
    char clean[64];
    int i, o = 0;
    if (!raw || !raw[0] || c->n >= E6_MAX_PLUGS) return;
    while (*raw == ' ' || *raw == '\t') raw++;
    for (i = 0; raw[i] && o < 63; i++) {
        unsigned char ch = (unsigned char)raw[i];
        if (ch >= 0x20 && ch < 0x7f) clean[o++] = (char)ch;
    }
    while (o > 0 && clean[o - 1] == ' ') o--;
    clean[o] = 0;
    if (o < 2) return;
    if (_stricmp(clean, "Sampler") == 0 || _stricmp(clean, "Audio Clip") == 0 ||
        _stricmp(clean, "Automation Clip") == 0 || _stricmp(clean, "Layer") == 0 ||
        _stricmp(clean, "MIDI Out") == 0 || _stricmp(clean, "Fruity Wrapper") == 0) return;
    for (i = 0; i < c->n; i++) if (_stricmp(c->names[i], clean) == 0) return;
    strcpy_s(c->names[c->n++], 64, clean);
}

static int e6_has_vst_ext(const char *s, int len) {
    if (len > 5 && _strnicmp(s + len - 5, ".vst3", 5) == 0) return 5;
    if (len > 5 && _strnicmp(s + len - 5, ".clap", 5) == 0) return 5;
    if (len > 4 && _strnicmp(s + len - 4, ".dll", 4) == 0)  return 4;
    return 0;
}

static void e6_scan_wrapper_data(E6FlpCtx *c, const unsigned char *p, size_t n) {
    // Scan UTF-16LE and ANSI strings inside Fruity Wrapper payload for .vst3 / .clap / .dll basenames
    size_t i;
    int wide;
    for (wide = 1; wide >= 0; wide--) {
        size_t st = wide ? 2 : 1;
        for (i = 0; i + 6 * st <= n; i++) {
            unsigned c0 = wide ? *(const uint16_t *)(p + i) : p[i];
            if (c0 != '.') continue;
            // Check extension right here
            char ext[6] = {0};
            int k, extLen = 0;
            for (k = 0; k < 5 && i + (size_t)k * st + st <= n; k++) {
                unsigned ch = wide ? *(const uint16_t *)(p + i + (size_t)k * st) : p[i + (size_t)k * st];
                if (ch >= 128) break;
                ext[k] = (char)ch;
            }
            if (_strnicmp(ext, ".vst3", 5) == 0 || _strnicmp(ext, ".clap", 5) == 0) extLen = 5;
            else if (_strnicmp(ext, ".dll", 4) == 0) extLen = 4;
            if (!extLen) continue;
            // Walk backwards to path separator or non-printable
            {
                size_t start = i;
                char name[64];
                int len = 0;
                while (start >= st && (i - start) / st < 60) {
                    unsigned ch = wide ? *(const uint16_t *)(p + start - st) : p[start - st];
                    if (ch < 32 || ch >= 127 || ch == '\\' || ch == '/' || ch == ':' || ch == '"' || ch == '*' || ch == '?') break;
                    start -= st;
                }
                for (size_t q = start; q < i && len < 63; q += st) {
                    unsigned ch = wide ? *(const uint16_t *)(p + q) : p[q];
                    name[len++] = (char)ch;
                }
                name[len] = 0;
                if (len >= 2 && _strnicmp(name, "Fruity", 6) != 0 && _strnicmp(name, "FLEngine", 8) != 0) {
                    e6_add_flp_plug(c, name);
                    return;
                }
            }
        }
    }
}

static int e6_flp_cb(void *ctx, int id, const unsigned char *p, size_t n, size_t at, size_t end) {
    E6FlpCtx *c = (E6FlpCtx *)ctx;
    (void)at; (void)end;
    if (id == EV_PLUGIN_NAME && n >= 2) {
        char u8[128] = "";
        if (n >= 4 && (n & 1) == 0 && p[1] == 0) {
            wchar_t w[128];
            ev_wstr(p, n, w, 128);
            WideCharToMultiByte(CP_UTF8, 0, w, -1, u8, sizeof(u8), NULL, NULL);
        } else {
            size_t k = n < 127 ? n : 127;
            memcpy(u8, p, k); u8[k] = 0;
        }
        if (_stricmp(u8, "Fruity Wrapper") == 0) c->expectWrapper = 1;
        else { c->expectWrapper = 0; e6_add_flp_plug(c, u8); }
    } else if (id == EV_PLUGIN_DATA && c->expectWrapper && n >= 16) {
        e6_scan_wrapper_data(c, p, n);
        c->expectWrapper = 0;
    }
    return 1;
}

static void e6_scan_dir(const wchar_t *dir, int depth, int fstOnly, E6LocalSet *set) {
    wchar_t pat[MAX_PATH * 2], sub[MAX_PATH * 2];
    WIN32_FIND_DATAW fd;
    HANDLE hf;
    if (depth > 4 || set->n >= E6_MAX_LOCAL) return;
    swprintf_s(pat, MAX_PATH * 2, L"%s\\*", dir);
    hf = FindFirstFileW(pat, &fd);
    if (hf == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.cFileName[0] == L'.' && (fd.cFileName[1] == 0 || (fd.cFileName[1] == L'.' && fd.cFileName[2] == 0))) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            // Note: .vst3 bundles on Windows can be directories!
            char a[128];
            WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, a, sizeof(a), NULL, NULL);
            int al = (int)strlen(a);
            int ext = e6_has_vst_ext(a, al);
            if (!fstOnly && ext) {
                a[al - ext] = 0;
                if (set->n < E6_MAX_LOCAL) e6_norm(a, set->keys[set->n++], 64);
            } else {
                swprintf_s(sub, MAX_PATH * 2, L"%s\\%s", dir, fd.cFileName);
                e6_scan_dir(sub, depth + 1, fstOnly, set);
            }
        } else {
            char a[128];
            WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, a, sizeof(a), NULL, NULL);
            int al = (int)strlen(a);
            int drop = 0;
            if (fstOnly) {
                if (al > 4 && _strnicmp(a + al - 4, ".fst", 4) == 0) drop = 4;
            } else {
                drop = e6_has_vst_ext(a, al);
            }
            if (drop && set->n < E6_MAX_LOCAL) {
                a[al - drop] = 0;
                e6_norm(a, set->keys[set->n++], 64);
            }
        }
    } while (set->n < E6_MAX_LOCAL && FindNextFileW(hf, &fd));
    FindClose(hf);
}

static void e6_check_flp_vsts(const unsigned char *d, size_t n) {
    E6FlpCtx *flp = (E6FlpCtx *)calloc(1, sizeof(E6FlpCtx));
    E6LocalSet *loc = NULL;
    wchar_t prof[MAX_PATH], dbDir[MAX_PATH * 2], pf[MAX_PATH], vstDir[MAX_PATH * 2];
    int i, j, nMiss = 0;
    char missList[512] = "", json[2048];
    if (!flp) return;
    flp_walk(d, n, e6_flp_cb, flp);
    if (flp->n == 0) { free(flp); return; }

    if (!GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH)) { free(flp); return; }
    swprintf_s(dbDir, MAX_PATH * 2, L"%s\\Documents\\Image-Line\\FL Studio\\Presets\\Plugin database\\Installed", prof);
    if (GetFileAttributesW(dbDir) == INVALID_FILE_ATTRIBUTES) { free(flp); return; }

    loc = (E6LocalSet *)calloc(1, sizeof(E6LocalSet));
    if (!loc) { free(flp); return; }
    e6_scan_dir(dbDir, 0, 1, loc);
    if (loc->n < 10) { free(loc); free(flp); return; }  // sanity guard against false positives

    if (GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH)) {
        swprintf_s(vstDir, MAX_PATH * 2, L"%s\\Common Files\\VST3", pf);        e6_scan_dir(vstDir, 0, 0, loc);
        swprintf_s(vstDir, MAX_PATH * 2, L"%s\\Common Files\\CLAP", pf);        e6_scan_dir(vstDir, 0, 0, loc);
        swprintf_s(vstDir, MAX_PATH * 2, L"%s\\VstPlugins", pf);                e6_scan_dir(vstDir, 0, 0, loc);
        swprintf_s(vstDir, MAX_PATH * 2, L"%s\\Steinberg\\VstPlugins", pf);     e6_scan_dir(vstDir, 0, 0, loc);
    }

    int o = sprintf_s(json, sizeof(json), "{\"t\":\"coop\",\"action\":\"vst.missing\",\"data\":{\"plugins\":[");
    for (i = 0; i < flp->n; i++) {
        char nk[64];
        int found = 0;
        e6_norm(flp->names[i], nk, sizeof(nk));
        if (strlen(nk) < 2) continue;
        for (j = 0; j < loc->n; j++) {
            size_t lj = strlen(loc->keys[j]);
            if (strcmp(loc->keys[j], nk) == 0 ||
                (lj >= 4 && strlen(nk) >= 4 && (strstr(loc->keys[j], nk) || strstr(nk, loc->keys[j])))) {
                found = 1;
                break;
            }
        }
        if (!found) {
            char esc[128];
            if (nMiss > 0) strncat_s(missList, sizeof(missList), ", ", _TRUNCATE);
            strncat_s(missList, sizeof(missList), flp->names[i], _TRUNCATE);
            json_esc(flp->names[i], esc, sizeof(esc));
            size_t need = strlen(esc) + 8;
            if ((size_t)o + need + 8 < sizeof(json)) {
                o += sprintf_s(json + o, sizeof(json) - (size_t)o, "%s\"%s\"", nMiss > 0 ? "," : "", esc);
                nMiss++;
            }
        }
    }
    sprintf_s(json + o, sizeof(json) - o, "]}}");

    EnterCriticalSection(&g_netTextLock);
    strncpy_s(g_localMissingVsts, sizeof(g_localMissingVsts), missList, _TRUNCATE);
    g_vstBannerDismissed = 0;
    LeaveCriticalSection(&g_netTextLock);

    if (nMiss > 0) {
        logmsg("E6 missing VSTs detected (%d): %s", nMiss, missList);
        if (g_netBar) PostMessageW(g_netBar, WM_FLIM_STATUS, 0, 0);
    }
    if (g_netState == NET_ON) ws_send(json);

    free(loc);
    free(flp);
}

// ---- blob store (HTTP) ----
// One request to the server's blob store. Returns the HTTP status (0 = failed).
//   up/upSize: PUT body streamed from this file; body/bodyN: small in-memory body;
//   down: response body written to this file (downHex = its sha256); resp: small text response.
static DWORD blob_http(const wchar_t *verb, const char *what, const wchar_t *up, uint64_t upSize,
                       const char *body, DWORD bodyN, const wchar_t *down, char *downHex, char *resp, int respCap) {
    NetUrl u;
    char key[65];
    wchar_t path[700], wwhat[200], hdr[128];
    HINTERNET ses = NULL, con = NULL, req = NULL;
    DWORD status = 0, sl = sizeof(status), err = 0;
    unsigned char *buf = NULL;
    HANDLE f = INVALID_HANDLE_VALUE;
    size_t pl;
    EnterCriticalSection(&g_sampleLock);
    if (!g_blobOn) { LeaveCriticalSection(&g_sampleLock); return 0; }
    u = g_blobUrl;
    strcpy_s(key, sizeof(key), g_blobKey);
    LeaveCriticalSection(&g_sampleLock);
    wcscpy_s(path, 700, u.path);
    pl = wcslen(path);
    while (pl && path[pl - 1] == L'/') path[--pl] = 0;
    MultiByteToWideChar(CP_UTF8, 0, what, -1, wwhat, 200);
    wcscat_s(path, 700, wwhat);
    swprintf_s(hdr, 128, L"x-flim-key: %S\r\n", key);
    ses = WinHttpOpen(L"flim/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) ses = WinHttpOpen(L"flim/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) goto out;
    WinHttpSetTimeouts(ses, 0, 15000, 120000, 120000);
    con = WinHttpConnect(ses, u.host, u.port, 0);
    if (!con) goto out;
    req = WinHttpOpenRequest(con, verb, path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, u.secure ? WINHTTP_FLAG_SECURE : 0);
    if (!req) goto out;
    buf = (unsigned char *)malloc(BLOB_CHUNK);
    if (up) {
        uint64_t left = upSize;
        f = CreateFileW(up, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if (f == INVALID_HANDLE_VALUE) goto out;
        if (!WinHttpSendRequest(req, hdr, (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, (DWORD)upSize, 0)) goto out;
        while (left) {
            DWORD want = left > BLOB_CHUNK ? BLOB_CHUNK : (DWORD)left, got = 0, wr = 0;
            if (!ReadFile(f, buf, want, &got, NULL) || !got) goto out;
            if (!WinHttpWriteData(req, buf, got, &wr)) goto out;
            left -= got;
            g_xferDone += got;
            xfer_show(0);
        }
        CloseHandle(f);
        f = INVALID_HANDLE_VALUE;
    } else if (!WinHttpSendRequest(req, hdr, (DWORD)-1L, (LPVOID)body, bodyN, bodyN, 0)) goto out;
    if (!WinHttpReceiveResponse(req, NULL)) goto out;
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &sl, WINHTTP_NO_HEADER_INDEX);
    if (status == 200 && down) {
        Sha s;
        f = CreateFileW(down, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
        if (f == INVALID_HANDLE_VALUE || !sha_begin(&s)) { err = GetLastError(); status = 0; goto out; }
        for (;;) {
            DWORD got = 0, wr = 0;
            if (!WinHttpReadData(req, buf, BLOB_CHUNK, &got)) { err = GetLastError(); status = 0; break; }
            if (!got) break;
            sha_add(&s, buf, got);
            if (!WriteFile(f, buf, got, &wr, NULL) || wr != got) { err = GetLastError(); status = 0; break; }
            g_xferDone += got;
            xfer_show(0);
        }
        sha_end(&s, downHex);
    } else if (resp && respCap > 0) {
        int o = 0;
        for (;;) {
            DWORD got = 0;
            if (o >= respCap - 1 || !WinHttpReadData(req, resp + o, (DWORD)(respCap - 1 - o), &got) || !got) break;
            o += (int)got;
        }
        resp[o] = 0;
    }
out:
    if (!status) logmsg("SAMPLES %S %s failed (%lu)", verb, what, err ? err : GetLastError());
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    free(buf);
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    if (ses) WinHttpCloseHandle(ses);
    return status;
}

// ---- sender ----
typedef struct { const wchar_t *p; wchar_t *full; char hex[65]; uint64_t size; int upload, skip; } SEnt;

static void group_digits(uint64_t v, wchar_t *out, int cap) {
    wchar_t t[32];
    int n, i, o = 0;
    swprintf_s(t, 32, L"%llu", (unsigned long long)v);
    n = (int)wcslen(t);
    for (i = 0; i < n && o < cap - 2; i++) {
        if (i && (n - i) % 3 == 0) out[o++] = L',';
        out[o++] = t[i];
    }
    out[o] = 0;
}

// Outbox thread: list (and upload) the samples an outgoing project / channel state uses.
// Returns the message with "samples":[...] spliced in, or NULL to send it unchanged.
static char *samples_attach(const char *msg, const unsigned char *blob, size_t n) {
    PathList L;
    SEnt *E = NULL;
    int i, j, ne = 0, nup = 0;
    uint64_t upBytes = 0;
    char *out = NULL;
    memset(&L, 0, sizeof(L));
    flp_walk(blob, n, collect_cb, &L);
    if (!L.n || !g_blobOn) goto done;
    E = (SEnt *)calloc((size_t)L.n, sizeof(SEnt));
    for (i = 0; i < L.n; i++) {
        wchar_t full[SAMPLE_PATH_MAX];
        if (!expand_path(L.paths[i], full, SAMPLE_PATH_MAX)) continue;
        if (!sample_hash(full, E[ne].hex, &E[ne].size)) { logmsg("SAMPLES %S: no such file here (or too big), not sent", full); continue; }
        E[ne].p = L.paths[i];
        E[ne].full = _wcsdup(full);
        ne++;
    }
    if (!ne) goto done;
    {   // which ones does the server lack?
        char *body = (char *)malloc((size_t)ne * 65 + 1), *resp = (char *)malloc((size_t)ne * 65 + 16), *line, *ctx = NULL;
        int o = 0;
        DWORD st;
        for (i = 0; i < ne; i++) o += sprintf_s(body + o, (size_t)ne * 65 + 1 - o, "%s\n", E[i].hex);
        st = blob_http(L"POST", "/blobs/missing", NULL, 0, body, (DWORD)o, NULL, NULL, resp, ne * 65 + 16);
        if (st != 200) { logmsg("SAMPLES the server's sample store doesn't answer (HTTP %lu): sent without samples", st); free(body); free(resp); goto done; }
        for (line = strtok_s(resp, "\r\n", &ctx); line; line = strtok_s(NULL, "\r\n", &ctx))
            for (i = 0; i < ne; i++) if (strcmp(E[i].hex, line) == 0) E[i].upload = 1;
        free(body); free(resp);
    }
    for (i = 0; i < ne; i++) {
        if (!E[i].upload) continue;
        if (declined(E[i].hex)) { E[i].upload = 0; E[i].skip = 1; continue; }
        for (j = 0; j < i && !(E[j].upload && strcmp(E[j].hex, E[i].hex) == 0); j++) {}
        if (j < i) { E[i].upload = 0; continue; }        // same content listed twice: one upload
        upBytes += E[i].size;
        nup++;
    }
    if (upBytes > SAMPLE_ASK_BYTES) {
        wchar_t q[900], grouped[40];
        group_digits(upBytes, grouped, 40);
        swprintf_s(q, 900,
            L"The other people in this session don't have %d of the samples used here.\n\n"
            L"Sending them uploads %.1f MB (%s bytes).\n\n"
            L"Send them now?\n\n"
            L"Yes: upload them (flcoop sends your other changes after the upload).\n"
            L"No: don't send these samples. They will be missing for the others.",
            nup, upBytes / 1048576.0, grouped);
        logmsg("SAMPLES asking before uploading %llu bytes (%d files)", (unsigned long long)upBytes, nup);
        // Owned by FL's main window: an ownerless box from this background thread can't come to
        // the front and may open behind other windows. Flash FL's taskbar button in case FL isn't in front.
        if (g_mainForm) {
            FLASHWINFO fw = { sizeof(fw), g_mainForm, FLASHW_TRAY | FLASHW_TIMERNOFG, 0, 0 };
            FlashWindowEx(&fw);
        }
        if (MessageBoxW(g_mainForm, q, L"flcoop: send samples?", MB_YESNO | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND) != IDYES) {
            for (i = 0; i < ne; i++) {
                if (!E[i].upload) continue;
                decline(E[i].hex);
                for (j = 0; j < ne; j++) if (strcmp(E[j].hex, E[i].hex) == 0) E[j].skip = 1;
                E[i].upload = 0;
            }
            logmsg("SAMPLES upload declined: %d files left out", nup);
            upBytes = 0; nup = 0;
        }
    }
    if (nup) {
        char what[80];
        g_xferWhat = "Uploading"; g_xferDone = 0; g_xferTotal = upBytes;
        xfer_show(1);
        for (i = 0; i < ne; i++) {
            DWORD st;
            if (!E[i].upload) continue;
            sprintf_s(what, sizeof(what), "/blob/%s", E[i].hex);
            st = blob_http(L"PUT", what, E[i].full, E[i].size, NULL, 0, NULL, NULL, NULL, 0);
            if (st == 200 || st == 201) logmsg("SAMPLES uploaded %S (%llu bytes)", E[i].full, (unsigned long long)E[i].size);
            else {
                logmsg("SAMPLES upload of %S failed (HTTP %lu): left out", E[i].full, st);
                for (j = 0; j < ne; j++) if (strcmp(E[j].hex, E[i].hex) == 0) E[j].skip = 1;
            }
        }
        xfer_end();
    }
    {   // splice "samples":[...] in front of the op's fields
        const char *op = strstr(msg, "\"op\":{");
        size_t cap = strlen(msg) + 64, len;
        int k = 0;
        if (!op) goto done;
        for (i = 0; i < ne; i++) cap += wcslen(E[i].p) * 3 + 120;
        out = (char *)malloc(cap);
        len = (size_t)(op + 6 - msg);
        memcpy(out, msg, len);
        len += sprintf_s(out + len, cap - len, "\"samples\":[");
        for (i = 0; i < ne; i++) {
            if (E[i].skip) continue;
            len += sprintf_s(out + len, cap - len, "%s{\"p\":\"", k++ ? "," : "");
            b64enc((const unsigned char *)E[i].p, (int)(wcslen(E[i].p) * 2), out + len);
            len += strlen(out + len);
            len += sprintf_s(out + len, cap - len, "\",\"h\":\"%s\",\"s\":%llu}", E[i].hex, (unsigned long long)E[i].size);
        }
        len += sprintf_s(out + len, cap - len, "],");
        strcpy_s(out + len, cap - len, op + 6);
        logmsg("SAMPLES op lists %d samples (%d uploaded)", k, nup);
    }
done:
    if (E) { for (i = 0; i < ne; i++) free(E[i].full); free(E); }
    pathlist_free(&L);
    return out;
}

static void out_push(char *msg, unsigned char *blob, size_t n) {   // caller holds g_outLock
    OutItem *it;
    if (!msg) { free(blob); return; }
    it = (OutItem *)calloc(1, sizeof(OutItem));
    if (!it) { free(msg); free(blob); return; }
    it->msg = msg; it->blob = blob; it->blobn = n;
    if (g_outTail) g_outTail->next = it; else g_outHead = it;
    g_outTail = it;
}

// Ephemeral ops (cursor, focus, live jam, drift digest) may bypass sample upload/download queues.
static int is_ephemeral_op(const char *msg) {
    if (!msg) return 1;
    if (!strstr(msg, "\"t\":\"op\"")) return 1;
    return strstr(msg, "\"kind\":\"cur\"") != NULL ||
           strstr(msg, "\"kind\":\"focus\"") != NULL ||
           strstr(msg, "\"kind\":\"jam.note\"") != NULL ||
           strstr(msg, "\"kind\":\"state.digest\"") != NULL;
}

// Keep state-mutating ops strictly ordered behind queued sample uploads (chan.add / plug.state / project.load),
// while letting ephemeral ops, chat, locks, and heartbeats flow immediately without blocking.
static void ws_send(const char *msg) {
    if (!msg) return;
    if (!is_ephemeral_op(msg)) {
        EnterCriticalSection(&g_outLock);
        if (g_outHead || g_outBusy) {
            char *dup = _strdup(msg);
            if (dup) out_push(dup, NULL, 0);
            LeaveCriticalSection(&g_outLock);
            if (dup) SetEvent(g_outEvt);
            return;
        }
        LeaveCriticalSection(&g_outLock);
    }
    ws_send_now(msg);
}

// An op whose data (an .flp / .fst image) may reference samples. Takes ownership of msg.
static void ws_send_samples(char *msg, const unsigned char *blob, size_t n) {
    unsigned char *copy;
    int isChanAdd;
    if (!g_ws || !msg) { free(msg); return; }
    copy = (unsigned char *)malloc(n ? n : 1);
    if (!copy) { logmsg("ws_send_samples out of memory (%zu bytes)", n); free(msg); return; }
    if (n) memcpy(copy, blob, n);
    isChanAdd = (strstr(msg, "\"kind\":\"chan.add\"") != NULL);
    if (isChanAdd) InterlockedIncrement(&g_outChanAddPend);
    EnterCriticalSection(&g_outLock);
    out_push(msg, copy, n);
    LeaveCriticalSection(&g_outLock);
    SetEvent(g_outEvt);
}

static DWORD WINAPI outThread(LPVOID p) {
    (void)p;
    for (;;) {
        WaitForSingleObject(g_outEvt, INFINITE);
        for (;;) {
            OutItem *it;
            int isChanAdd;
            EnterCriticalSection(&g_outLock);
            it = g_outHead;
            if (!it) { g_outBusy = 0; LeaveCriticalSection(&g_outLock); break; }
            g_outHead = it->next;
            if (!g_outHead) g_outTail = NULL;
            g_outBusy = 1;
            LeaveCriticalSection(&g_outLock);
            isChanAdd = (strstr(it->msg, "\"kind\":\"chan.add\"") != NULL);
            if (it->blob) {
                char *m2 = samples_attach(it->msg, it->blob, it->blobn);
                if (m2) { free(it->msg); it->msg = m2; }
            }
            EnterCriticalSection(&g_outLock);        // direct senders wait: nothing overtakes this one
            ws_send_now(it->msg);
            LeaveCriticalSection(&g_outLock);
            if (isChanAdd) {
                LONG rem = InterlockedDecrement(&g_outChanAddPend);
                if (rem < 0) InterlockedExchange(&g_outChanAddPend, 0);
            }
            free(it->msg); free(it->blob); free(it);
        }
    }
}

// ---- receiver & Phase 4 self-contained projects / cache management ----
static void flcoop_docs_dir(wchar_t *out, int cap, const wchar_t *sub) {
    PWSTR kf = NULL;
    if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_Documents, 0, NULL, &kf)) && kf && kf[0]) {
        _snwprintf_s(out, (size_t)cap, _TRUNCATE, L"%s\\%s", kf, sub);
        CoTaskMemFree(kf);
        return;
    }
    if (kf) CoTaskMemFree(kf);
    DWORD k = GetEnvironmentVariableW(L"USERPROFILE", out, cap);
    if (!k || k >= (DWORD)cap) wcscpy_s(out, cap, L"C:");
    wcscat_s(out, cap, L"\\Documents\\");
    wcscat_s(out, cap, sub);
}

static void samples_dir(wchar_t *out, int cap) {
    flcoop_docs_dir(out, cap, L"flcoop\\samples");
}

static void legacy_samples_dir(wchar_t *out, int cap) {
    flcoop_docs_dir(out, cap, L"flim\\samples");
}

// Where a downloaded sample is kept: flcoop\samples\<first 16 hex>\<its file name>.
static void cache_path_in(const wchar_t *baseDir, const char *hex, const wchar_t *p, wchar_t *out, int cap) {
    wchar_t name[MAX_PATH];
    const wchar_t *b = p + wcslen(p);
    int i;
    while (b > p && b[-1] != L'\\' && b[-1] != L'/') b--;
    wcsncpy_s(name, MAX_PATH, *b ? b : L"sample.wav", _TRUNCATE);
    for (i = 0; name[i]; i++) if (wcschr(L"\\/:*?\"<>|", name[i]) || name[i] < 32) name[i] = L'_';
    _snwprintf_s(out, (size_t)cap, _TRUNCATE, L"%s\\%.16S\\%s", baseDir, hex, name);
}

static void cache_path(const char *hex, const wchar_t *p, wchar_t *out, int cap) {
    wchar_t dir[MAX_PATH];
    samples_dir(dir, MAX_PATH);
    cache_path_in(dir, hex, p, out, cap);
}

static void flcoop_project_name(wchar_t *out, int cap) {
    wchar_t cur[MAX_PATH] = L"";
    fl_ustr(PROJNAME_VA, cur, MAX_PATH);
    const wchar_t *bn = base_name(cur);
    if (!bn || !bn[0]) { wcscpy_s(out, cap, L"Projeto_flcoop"); return; }
    wcsncpy_s(out, cap, bn, _TRUNCATE);
    wchar_t *dot = wcsrchr(out, L'.');
    if (dot) *dot = 0;
    for (size_t i = 0; out[i]; i++) if (wcschr(L"\\/:*?\"<>|", out[i]) || out[i] < 32) out[i] = L'_';
    if (!out[0]) wcscpy_s(out, cap, L"Projeto_flcoop");
}

static void flcoop_project_dir(wchar_t *out, int cap) {
    wchar_t root[MAX_PATH], pname[MAX_PATH], sub[MAX_PATH * 2];
    flcoop_docs_dir(root, MAX_PATH, L"flcoop\\Projetos");
    flcoop_project_name(pname, MAX_PATH);
    swprintf_s(out, cap, L"%s\\%s", root, pname);
    SHCreateDirectoryExW(NULL, out, NULL);
    swprintf_s(sub, MAX_PATH * 2, L"%s\\Samples", out); SHCreateDirectoryExW(NULL, sub, NULL);
    swprintf_s(sub, MAX_PATH * 2, L"%s\\Checkpoints", out); SHCreateDirectoryExW(NULL, sub, NULL);
    swprintf_s(sub, MAX_PATH * 2, L"%s\\Historico", out); SHCreateDirectoryExW(NULL, sub, NULL);
}

static void cache_scan_dir(const wchar_t *dir, uint64_t *bytes, int *files, int cleanDays, int *removed) {
    wchar_t pat[MAX_PATH * 2];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    ULONGLONG cutoff = 0;
    if (cleanDays > 0) {
        FILETIME ftNow;
        GetSystemTimeAsFileTime(&ftNow);
        ULARGE_INTEGER u; u.LowPart = ftNow.dwLowDateTime; u.HighPart = ftNow.dwHighDateTime;
        ULONGLONG delta = (ULONGLONG)cleanDays * 86400ull * 10000000ull;
        cutoff = u.QuadPart > delta ? u.QuadPart - delta : 0;
    }
    swprintf_s(pat, MAX_PATH * 2, L"%s\\*", dir);
    h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        wchar_t full[MAX_PATH * 2];
        swprintf_s(full, MAX_PATH * 2, L"%s\\%s", dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            cache_scan_dir(full, bytes, files, cleanDays, removed);
            if (cleanDays > 0) RemoveDirectoryW(full); // succeeds only if empty
        } else {
            uint64_t sz = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            if (cleanDays > 0) {
                ULARGE_INTEGER la; la.LowPart = fd.ftLastAccessTime.dwLowDateTime; la.HighPart = fd.ftLastAccessTime.dwHighDateTime;
                if (la.QuadPart == 0) { la.LowPart = fd.ftLastWriteTime.dwLowDateTime; la.HighPart = fd.ftLastWriteTime.dwHighDateTime; }
                if (la.QuadPart < cutoff) {
                    if (DeleteFileW(full) && removed) (*removed)++;
                    continue;
                }
            }
            if (bytes) *bytes += sz;
            if (files) (*files)++;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static uint64_t g_cacheBytesCached = 0;
static int      g_cacheFilesCached = 0;
static DWORD    g_cacheScanAt = 0;

static void flcoop_cache_stats_cached(uint64_t *bytesOut, int *filesOut) {
    DWORD now = GetTickCount();
    if (!g_cacheScanAt || now - g_cacheScanAt >= 15000) {
        wchar_t d1[MAX_PATH], d2[MAX_PATH];
        uint64_t b = 0; int f = 0;
        samples_dir(d1, MAX_PATH);
        legacy_samples_dir(d2, MAX_PATH);
        cache_scan_dir(d1, &b, &f, 0, NULL);
        cache_scan_dir(d2, &b, &f, 0, NULL);
        g_cacheBytesCached = b;
        g_cacheFilesCached = f;
        g_cacheScanAt = now ? now : 1;
    }
    if (bytesOut) *bytesOut = g_cacheBytesCached;
    if (filesOut) *filesOut = g_cacheFilesCached;
}

static int flcoop_cache_clean(int olderThanDays) {
    wchar_t d1[MAX_PATH], d2[MAX_PATH];
    int rem = 0;
    samples_dir(d1, MAX_PATH);
    legacy_samples_dir(d2, MAX_PATH);
    cache_scan_dir(d1, NULL, NULL, olderThanDays > 0 ? olderThanDays : 30, &rem);
    cache_scan_dir(d2, NULL, NULL, olderThanDays > 0 ? olderThanDays : 30, &rem);
    g_cacheScanAt = 0; // force stats refresh
    return rem;
}

static int g_localCpSeq = 0;
static DWORD g_lastAutosaveAt = 0;

static void flcoop_save_checkpoint_main(const char *label) {
    size_t n = 0;
    unsigned char *d = NULL;
    wchar_t pdir[MAX_PATH * 2], cpPath[MAX_PATH * 2], wlbl[64];
    SYSTEMTIME st;
    if (g_netState != NET_ON || g_projBusy) return;
    d = project_snapshot(&n);
    if (!d || n == 0) { fl_hint("Falha ao capturar snapshot para checkpoint"); return; }

    // Save local copy inside Documentos/flcoop/Projetos/<Nome>/Checkpoints
    flcoop_project_dir(pdir, MAX_PATH * 2);
    GetLocalTime(&st);
    g_localCpSeq++;
    MultiByteToWideChar(CP_UTF8, 0, (label && label[0]) ? label : "Checkpoint", -1, wlbl, 64);
    for (int i = 0; wlbl[i]; i++) if (wcschr(L"\\/:*?\"<>| ", wlbl[i]) || wlbl[i] < 32) wlbl[i] = L'_';
    swprintf_s(cpPath, MAX_PATH * 2, L"%s\\Checkpoints\\v%02d_%02d%02d_%s.flp",
               pdir, g_localCpSeq, st.wHour, st.wMinute, wlbl[0] ? wlbl : L"cp");
    {
        HANDLE hf = CreateFileW(cpPath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hf != INVALID_HANDLE_VALUE) {
            DWORD w = 0;
            WriteFile(hf, d, (DWORD)n, &w, NULL);
            CloseHandle(hf);
        }
    }

    // Send checkpoint.save to room server
    {
        char esc[160];
        json_esc((label && label[0]) ? label : "Checkpoint", esc, sizeof(esc));
        size_t cap = (n + 2) / 3 * 4 + 256;
        char *m = (char *)malloc(cap);
        if (m) {
            int len = sprintf_s(m, cap, "{\"t\":\"coop\",\"action\":\"checkpoint.save\",\"data\":{\"label\":\"%s\",\"flp\":\"", esc);
            b64enc(d, (int)n, m + len);
            strcat_s(m, cap, "\"}}");
            ws_send(m);
            free(m);
            fl_hint("Checkpoint salvo e sincronizado com a sala!");
        }
    }
    free(d);
    g_lastAutosaveAt = GetTickCount();
}

static void flcoop_autosave_tick(void) {
    DWORD now = GetTickCount();
    if (!g_isLeader || g_netState != NET_ON || g_autosaveMin <= 0 || g_projBusy) return;
    if (!g_lastAutosaveAt) { g_lastAutosaveAt = now; return; }
    DWORD intervalMs = (DWORD)g_autosaveMin * 60000u;
    if (now - g_lastAutosaveAt < intervalMs) return;
    if (g_lastLocalEditAt && now - g_lastLocalEditAt < intervalMs + 60000u) {
        flcoop_save_checkpoint_main("Autosave");
    } else {
        g_lastAutosaveAt = now;
    }
}

typedef struct {
    wchar_t projDir[MAX_PATH * 2];
    wchar_t zipPath[MAX_PATH * 2];
} ExportZipJob;

static DWORD WINAPI export_zip_thread(LPVOID p) {
    ExportZipJob *job = (ExportZipJob *)p;
    wchar_t sysDir[MAX_PATH], tarExe[MAX_PATH], cmd[MAX_PATH * 6], flpGlob[MAX_PATH * 2];
    wchar_t flpName[MAX_PATH] = L"";
    WIN32_FIND_DATAW fd;
    STARTUPINFOW si; PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si)); si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    memset(&pi, 0, sizeof(pi));
    if (!GetSystemDirectoryW(sysDir, MAX_PATH)) wcscpy_s(sysDir, MAX_PATH, L"C:\\Windows\\System32");
    swprintf_s(tarExe, MAX_PATH, L"%s\\tar.exe", sysDir);
    swprintf_s(flpGlob, MAX_PATH * 2, L"%s\\*_flcoop.flp", job->projDir);
    HANDLE hf = FindFirstFileW(flpGlob, &fd);
    if (hf != INVALID_HANDLE_VALUE) {
        wcsncpy_s(flpName, MAX_PATH, fd.cFileName, _TRUNCATE);
        FindClose(hf);
    }
    if (flpName[0]) {
        swprintf_s(cmd, MAX_PATH * 6,
                   L"\"%s\" -a -c -f \"%s\" -C \"%s\" \"%s\" Samples Historico",
                   tarExe, job->zipPath, job->projDir, flpName);
    } else {
        swprintf_s(cmd, MAX_PATH * 6,
                   L"\"%s\" -a -c -f \"%s\" -C \"%s\" Samples Historico",
                   tarExe, job->zipPath, job->projDir);
    }
    if (CreateProcessW(tarExe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, job->projDir, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 120000);
        DWORD ec = 1;
        GetExitCodeProcess(pi.hProcess, &ec);
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        if (ec == 0) {
            char msg[256];
            sprintf_s(msg, sizeof(msg), "Projeto exportado: %S", base_name(job->zipPath));
            fl_hint(msg);
            logmsg("EXPORT zip ready: %S", job->zipPath);
        } else {
            fl_hint("Falha ao compactar .zip do projeto");
        }
    } else {
        fl_hint("Nao foi possivel iniciar tar.exe para gerar .zip");
    }
    free(job);
    return 0;
}

static void flcoop_export_zip_main(void) {
    size_t n = 0;
    unsigned char *d = project_snapshot(&n);
    wchar_t pdir[MAX_PATH * 2], pname[MAX_PATH], flpPath[MAX_PATH * 2], mdPath[MAX_PATH * 2];
    SYSTEMTIME st;
    if (!d || n == 0) { fl_hint("Falha ao capturar projeto para exportacao .zip"); return; }
    flcoop_project_dir(pdir, MAX_PATH * 2);
    flcoop_project_name(pname, MAX_PATH);
    swprintf_s(flpPath, MAX_PATH * 2, L"%s\\%s_flcoop.flp", pdir, pname);
    {
        HANDLE hf = CreateFileW(flpPath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hf != INVALID_HANDLE_VALUE) {
            DWORD w = 0; WriteFile(hf, d, (DWORD)n, &w, NULL); CloseHandle(hf);
        }
    }
    // Copy mapped local samples into <ProjDir>\Samples\ for self-contained backup
    EnterCriticalSection(&g_sampleLock);
    for (int i = 0; i < g_npmap; i++) {
        if (g_pmap[i].to[0] && file_exists_w(g_pmap[i].to)) {
            wchar_t dst[MAX_PATH * 2];
            swprintf_s(dst, MAX_PATH * 2, L"%s\\Samples\\%s", pdir, base_name(g_pmap[i].to));
            CopyFileW(g_pmap[i].to, dst, FALSE);
        }
    }
    LeaveCriticalSection(&g_sampleLock);
    free(d);

    // Write session summary stub in Historico\ (and trigger full Markdown export if online)
    GetLocalTime(&st);
    swprintf_s(mdPath, MAX_PATH * 2, L"%s\\Historico\\Resumo_%04d%02d%02d_%02d%02d.md",
               pdir, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
    {
        char hdr[512];
        sprintf_s(hdr, sizeof(hdr), "# %S (flcoop)\n- Exportado em: %04d-%02d-%02d %02d:%02d\n- Pasta: %S\n",
                  pname, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, pdir);
        HANDLE hf = CreateFileW(mdPath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hf != INVALID_HANDLE_VALUE) {
            DWORD w = 0; WriteFile(hf, hdr, (DWORD)strlen(hdr), &w, NULL); CloseHandle(hf);
        }
    }

    ExportZipJob *job = (ExportZipJob *)calloc(1, sizeof(ExportZipJob));
    if (!job) return;
    wcscpy_s(job->projDir, MAX_PATH * 2, pdir);
    swprintf_s(job->zipPath, MAX_PATH * 2, L"%s\\%s_flcoop_%04d%02d%02d_%02d%02d.zip",
               pdir, pname, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
    fl_hint("Gerando pacote completo (.zip) em Documentos\\flcoop\\Projetos\\...");
    HANDLE th = CreateThread(NULL, 0, export_zip_thread, job, 0, NULL);
    if (th) CloseHandle(th);
    else free(job);
}

typedef struct { wchar_t *p; char hex[65]; uint64_t size; wchar_t cache[MAX_PATH * 2]; int need; } REnt;

// Inbox thread: make the samples an inbound op lists available here and record the path
// rewrites for its data.
static void samples_resolve(const char *m) {
    const char *q = strstr(m, "\"samples\":[");
    REnt *R = NULL;
    int nr = 0, cap = 0, i, nneed = 0, nfail = 0;
    uint64_t total = 0;
    if (!q) return;
    q += 11;
    while (*q == '{') {
        const char *e = strchr(q, '}'), *pp = strstr(q, "\"p\":\""), *hh = strstr(q, "\"h\":\""), *ss = strstr(q, "\"s\":");
        if (!e) break;
        if (pp && pp < e && hh && hh < e && ss && ss < e) {
            const char *pe = strchr(pp + 5, '"');
            size_t bn;
            unsigned char *b;
            if (pe && pe < e && is_hex64(hh + 5)) {
                if (nr == cap) { cap = cap ? cap * 2 : 16; R = (REnt *)realloc(R, sizeof(REnt) * cap); }
                memset(&R[nr], 0, sizeof(REnt));
                b = b64dec(pp + 5, (size_t)(pe - pp - 5), &bn);
                R[nr].p = (wchar_t *)calloc(bn / 2 + 1, 2);
                memcpy(R[nr].p, b, bn / 2 * 2);
                free(b);
                memcpy(R[nr].hex, hh + 5, 64);
                R[nr].size = _strtoui64(ss + 4, NULL, 10);
                if (R[nr].p[0]) nr++; else free(R[nr].p);
            }
        }
        q = e + 1;
        if (*q == ',') q++;
    }
    for (i = 0; i < nr; i++) {
        wchar_t full[SAMPLE_PATH_MAX], found[SAMPLE_PATH_MAX];
        char hx[65];
        uint64_t sz;
        // Never open a sender's network path (\\host\share\..., //host/...): that would make this PC
        // connect to whatever host a peer names. Such samples come by content like any other.
        // Fix found by cashflowbeatz (Rooms 0.2.24).
        int remote = (R[i].p[0] == L'\\' || R[i].p[0] == L'/') && (R[i].p[1] == L'\\' || R[i].p[1] == L'/');
        if (!g_noLocal && !remote && expand_path(R[i].p, full, SAMPLE_PATH_MAX) && sample_hash(full, hx, &sz) && strcmp(hx, R[i].hex) == 0) {
            map_set(R[i].p, NULL);                      // the same file is right where the peer has it
            continue;
        }
        if (!g_noLocal && find_by_hash(R[i].hex, found, SAMPLE_PATH_MAX)) { map_set(R[i].p, found); continue; }
        cache_path(R[i].hex, R[i].p, R[i].cache, MAX_PATH * 2);
        if (sample_hash(R[i].cache, hx, &sz) && strcmp(hx, R[i].hex) == 0) { map_set(R[i].p, R[i].cache); continue; }
        {
            wchar_t legDir[MAX_PATH], legPath[MAX_PATH * 2];
            legacy_samples_dir(legDir, MAX_PATH);
            cache_path_in(legDir, R[i].hex, R[i].p, legPath, MAX_PATH * 2);
            if (sample_hash(legPath, hx, &sz) && strcmp(hx, R[i].hex) == 0) { map_set(R[i].p, legPath); continue; }
        }
        R[i].need = 1;
        total += R[i].size;
        nneed++;
    }
    if (nneed) {
        g_xferWhat = "Downloading"; g_xferDone = 0; g_xferTotal = total;
        xfer_show(1);
        for (i = 0; i < nr; i++) {
            wchar_t part[MAX_PATH * 2 + 8], dir[MAX_PATH * 2];
            char what[80], got[65] = "", hx[65];
            uint64_t sz;
            DWORD st;
            wchar_t *slash;
            if (!R[i].need) continue;
            if (sample_hash(R[i].cache, hx, &sz) && strcmp(hx, R[i].hex) == 0) { map_set(R[i].p, R[i].cache); continue; }   // same content twice
            wcscpy_s(dir, MAX_PATH * 2, R[i].cache);
            slash = wcsrchr(dir, L'\\');
            if (slash) { *slash = 0; SHCreateDirectoryExW(NULL, dir, NULL); }
            swprintf_s(part, MAX_PATH * 2 + 8, L"%s.part", R[i].cache);
            sprintf_s(what, sizeof(what), "/blob/%s", R[i].hex);
            st = blob_http(L"GET", what, NULL, 0, NULL, 0, part, got, NULL, 0);
            if (st == 200 && strcmp(got, R[i].hex) == 0 && MoveFileExW(part, R[i].cache, MOVEFILE_REPLACE_EXISTING)) {
                FILETIME mt;
                if (file_info(R[i].cache, &sz, &mt)) hash_put(R[i].cache, sz, mt, R[i].hex);
                map_set(R[i].p, R[i].cache);
                logmsg("SAMPLES downloaded %S (%llu bytes)", R[i].cache, (unsigned long long)R[i].size);
            } else {
                DeleteFileW(part);
                nfail++;
                logmsg("SAMPLES could not get %S (HTTP %lu%s): it will be missing", R[i].p, st, st == 200 ? ", content mismatch" : "");
            }
        }
        xfer_end();
    }
    logmsg("SAMPLES op lists %d samples: %d downloaded, %d missing", nr, nneed - nfail, nfail);
    for (i = 0; i < nr; i++) free(R[i].p);
    free(R);
}

// Drain held ops in strict FIFO order into inThread before clearing g_projBusy,
// so handle_msg() never runs on FL's Main Thread or concurrently with netThread.
static void replay_held_and_end(void) {
    int n = 0, i;
    EnterCriticalSection(&g_handleMsgLock);
    EnterCriticalSection(&g_inLock);
    EnterCriticalSection(&g_heldLock);
    if (g_nheld > 0) {
        InItem *head = NULL, *tail = NULL;
        for (i = 0; i < g_nheld; i++) {
            InItem *it = (InItem *)calloc(1, sizeof(InItem));
            if (!it) { free(g_held[i]); continue; }
            it->msg = g_held[i];
            if (tail) tail->next = it; else head = it;
            tail = it;
            n++;
        }
        if (tail) {
            tail->next = g_inHead;
            g_inHead = head;
            if (!g_inTail) g_inTail = tail;
        }
        free(g_held);
        g_held = NULL; g_nheld = g_capheld = 0;
    }
    proj_end();
    LeaveCriticalSection(&g_heldLock);
    LeaveCriticalSection(&g_inLock);
    LeaveCriticalSection(&g_handleMsgLock);
    if (n) {
        logmsg("PROJECT replaying %d ops that arrived during the load", n);
        SetEvent(g_inEvt);
    }
}

// Every inbound message comes through here (receive thread).
// Messages with sample lists or full project loads go to inThread; any subsequent state-mutating op
// queues behind them while inThread is active so chan.del/order/clips/plug.state never overtake chan.add/project.load.
static void inbox_msg(const char *m) {
    int isChanAdd = strstr(m, "\"kind\":\"chan.add\"") != NULL;
    int mustBg = strstr(m, "\"samples\":[") != NULL || strstr(m, "\"kind\":\"project.load\"") != NULL;
    int mutOp = !is_ephemeral_op(m);
    if (mustBg || mutOp) {
        int queued = 0;
        EnterCriticalSection(&g_inLock);
        if (mustBg || g_inHead || g_inBusy) {
            InItem *it = (InItem *)calloc(1, sizeof(InItem));
            char *dup = it ? _strdup(m) : NULL;
            if (it && dup) {
                if (isChanAdd) InterlockedIncrement(&g_inChanAddPend);
                it->msg = dup;
                if (g_inTail) g_inTail->next = it; else g_inHead = it;
                g_inTail = it;
                queued = 1;
            } else {
                free(dup); free(it);
                logmsg("inbox_msg out of memory");
            }
        }
        LeaveCriticalSection(&g_inLock);
        if (queued) { SetEvent(g_inEvt); return; }
    }
    handle_msg(m);
}

static DWORD WINAPI inThread(LPVOID p) {
    (void)p;
    for (;;) {
        WaitForSingleObject(g_inEvt, INFINITE);
        for (;;) {
            InItem *it;
            int isChanAdd;
            EnterCriticalSection(&g_inLock);
            it = g_inHead;
            if (!it) { g_inBusy = 0; LeaveCriticalSection(&g_inLock); break; }
            g_inHead = it->next;
            if (!g_inHead) g_inTail = NULL;
            g_inBusy = 1;
            LeaveCriticalSection(&g_inLock);
            isChanAdd = (strstr(it->msg, "\"kind\":\"chan.add\"") != NULL);
            if (strstr(it->msg, "\"samples\":[")) samples_resolve(it->msg);
            handle_msg(it->msg);
            if (isChanAdd) {
                LONG rem = InterlockedDecrement(&g_inChanAddPend);
                if (rem < 0) InterlockedExchange(&g_inChanAddPend, 0);
            }
            free(it->msg); free(it);
        }
    }
}

// Connected: where the blob store is (same server). Usable once the welcome brings the key.
static void samples_connected(const NetUrl *u) {
    EnterCriticalSection(&g_sampleLock);
    g_blobUrl = *u;
    g_blobKey[0] = 0;
    InterlockedExchange(&g_blobOn, 0);
    LeaveCriticalSection(&g_sampleLock);
}
// welcome: the session's key for the sample store (64 hex digits).
static void samples_key(const char *hex) {
    int i;
    for (i = 0; i < 64; i++) if (!isxdigit((unsigned char)hex[i])) return;
    EnterCriticalSection(&g_sampleLock);
    memcpy(g_blobKey, hex, 64);
    g_blobKey[64] = 0;
    InterlockedExchange(&g_blobOn, 1);
    LeaveCriticalSection(&g_sampleLock);
}
// Disconnected: drop what was waiting to go out or to be applied.
static void samples_disconnected(void) {
    EnterCriticalSection(&g_sampleLock);
    InterlockedExchange(&g_blobOn, 0);
    LeaveCriticalSection(&g_sampleLock);
    EnterCriticalSection(&g_outLock);
    while (g_outHead) { OutItem *n = g_outHead->next; free(g_outHead->msg); free(g_outHead->blob); free(g_outHead); g_outHead = n; }
    g_outTail = NULL;
    InterlockedExchange(&g_outChanAddPend, 0);
    LeaveCriticalSection(&g_outLock);
    EnterCriticalSection(&g_inLock);
    while (g_inHead) { InItem *n = g_inHead->next; free(g_inHead->msg); free(g_inHead); g_inHead = n; }
    g_inTail = NULL;
    InterlockedExchange(&g_inChanAddPend, 0);
    LeaveCriticalSection(&g_inLock);
}

// ---------------- connection (one net thread per connect) ----------------
// net_connect starts a thread that opens the socket, hosts or joins a session and runs the
// receive loop. Each connect / disconnect bumps g_netGen; a thread whose generation is stale
// (the user disconnected or reconnected meanwhile) no longer touches the status.
typedef struct { LONG gen; int host; int retry; char url[512]; char pw[256]; char owner[256]; } NetReq;
static volatile LONG g_netGen = 0;
static volatile LONG g_pollStarted = 0;

static void json_esc(const char *in, char *out, int cap) {
    int o = 0;
    for (; *in && o < cap - 7; in++) {
        unsigned char c = (unsigned char)*in;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
        else if (c < 0x20) o += sprintf_s(out + o, cap - o, "\\u%04x", c);
        else out[o++] = (char)c;
    }
    out[o] = 0;
}

// Forget every lock: they belong to the connection (the server drops them on disconnect).
static void net_reset(void) {
    flim_midi_bridge_jam_note(-1, -1, 0);
    InterlockedExchange(&g_pingMs, -1);
    EnterCriticalSection(&g_netTextLock);
    g_nfocus = 0;                                         // where the others were: belongs to the session
    g_session[0] = 0;
    g_peersJson[0] = 0;
    SecureZeroMemory(g_hostedText, sizeof(g_hostedText));
    SecureZeroMemory(g_hostPw, sizeof(g_hostPw));
    LeaveCriticalSection(&g_netTextLock);
    int i;
    InterlockedExchange(&g_isLeader, 0);
    InterlockedExchange(&g_pendingStateReq, 0);
    EnterCriticalSection(&g_slotLock);
    for (i = 0; i < g_nslot; i++) { g_slots[i].lockedByMe = 0; g_slots[i].lockedByPeer = 0; }
    LeaveCriticalSection(&g_slotLock);
    EnterCriticalSection(&g_ulockLock);
    for (i = 0; i < g_nulocks; i++) { g_ulocks[i].mine = g_ulocks[i].granted = g_ulocks[i].peer = 0; g_ulocks[i].owner[0] = 0; }
    LeaveCriticalSection(&g_ulockLock);
    flim_imgui_reset_state();
    fx_reset();
}

static DWORD WINAPI netThread(LPVOID p) {
    NetReq *r = (NetReq *)p;
    NetUrl u;
    NetConn c;
    char err[200], name[2 * sizeof(g_myName)], pw[600], own[600], hello[2048], sess[4] = "", invite[16] = "";
    unsigned char *buf = NULL;
    DWORD cap = 0, len = 0;

    if (r->host ? !parse_url(r->url, &u) : !parse_link(r->url, &u, sess, invite)) {
        net_status(NET_ERR, r->host ? "Bad server address" : "Bad session link");
        goto done;
    }
    url_root(&u);
    logmsg("NET connecting to %s (%s, port %u)", r->url, u.secure ? "wss" : "ws", u.port);
    if (!ws_open(&u, &c, err, sizeof(err))) {
        logmsg("NET connect to %s failed: %s", r->url, err);
        if (r->gen == g_netGen) net_status(NET_ERR, "Can't connect: %s", err);
        goto done;
    }
    EnterCriticalSection(&g_sendLock);
    if (r->gen != g_netGen) {                       // cancelled while connecting
        LeaveCriticalSection(&g_sendLock);
        net_close_handles(&c);
        goto done;
    }
    g_ws = c.ws;
    strcpy_s(g_netShown, sizeof(g_netShown), u.shown);
    strcpy_s(g_netRoot, sizeof(g_netRoot), u.shown);
    g_netUrl = u;
    g_netErr[0] = 0;
    InterlockedExchange(&g_hosting, r->host);
    EnterCriticalSection(&g_netTextLock);
    strcpy_s(g_hostPw, sizeof(g_hostPw), r->host ? r->pw : "");
    LeaveCriticalSection(&g_netTextLock);
    LeaveCriticalSection(&g_sendLock);
    samples_connected(&u);
    if (r->host) net_status(NET_CONNECTING, "Hosting on %s...", u.shown);
    else if (invite[0]) net_status(NET_CONNECTING, "Joining %s (invite %s)...", u.shown, invite);
    else net_status(NET_CONNECTING, "Joining %s/%s...", u.shown, sess);

    json_esc(g_myName, name, sizeof(name));
    json_esc(r->pw, pw, sizeof(pw));
    if (r->host) {
        json_esc(r->owner, own, sizeof(own));
        sprintf_s(hello, sizeof(hello),
            "{\"t\":\"host\",\"password\":\"%s\"%s%s%s,\"notes\":\"%s\",\"ver\":\"%s\",\"user\":{\"id\":\"%s\",\"name\":\"%s\",\"color\":\"%s\"}}",
            pw, own[0] ? ",\"owner\":\"" : "", own, own[0] ? "\"" : "", g_hostMerge ? "merge" : "lock", FLIM_VERSION, g_myId, name, g_myColorHex);
        SecureZeroMemory(own, sizeof(own));
        logmsg("hosting on %s%s as %s (%s)", u.shown, r->owner[0] ? " (owner: session 00)" : "", g_myName, g_myId);
    } else if (invite[0]) {
        sprintf_s(hello, sizeof(hello),
            "{\"t\":\"join\",\"invite\":\"%s\",\"ver\":\"%s\",\"caps\":[\"notes.merge\"],\"user\":{\"id\":\"%s\",\"name\":\"%s\",\"color\":\"%s\"}}",
            invite, FLIM_VERSION, g_myId, name, g_myColorHex);
        logmsg("joining via short invite on %s as %s (%s)", u.shown, g_myName, g_myId);
    } else {
        char seqPart[64] = "";
        if (g_resumeToken[0] && g_lastSeq > 0) {
            sprintf_s(seqPart, sizeof(seqPart), ",\"lastSeq\":%u,\"epoch\":%u", (unsigned)g_lastSeq, (unsigned)g_epoch);
        }
        sprintf_s(hello, sizeof(hello),
            "{\"t\":\"join\",\"session\":\"%s\",\"password\":\"%s\",\"ver\":\"%s\",\"caps\":[\"notes.merge\"]%s%s%s%s,\"user\":{\"id\":\"%s\",\"name\":\"%s\",\"color\":\"%s\"}}",
            sess, pw, FLIM_VERSION, g_resumeToken[0] ? ",\"resume\":\"" : "", g_resumeToken, g_resumeToken[0] ? "\"" : "", seqPart, g_myId, name, g_myColorHex);
        logmsg("joining session %s on %s as %s (%s)%s", sess, u.shown, g_myName, g_myId, seqPart[0] ? " (fast-resume)" : "");
    }
    ws_send(hello);
    SecureZeroMemory(hello, sizeof(hello)); SecureZeroMemory(pw, sizeof(pw));
    if (!InterlockedExchange(&g_pollStarted, 1)) {
        HANDLE hPoll = CreateThread(NULL, 0, pollThread, NULL, 0, NULL);
        if (hPoll) CloseHandle(hPoll);
    }

    for (;;) {
        DWORD got = 0, e;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type;
        if (cap - len < 65536) {
            enum { WS_MAX_FRAME_BYTES = 64u * 1024u * 1024u };
            if (cap >= WS_MAX_FRAME_BYTES) {
                logmsg("NET frame exceeded max cap (%u bytes): closing", (unsigned)WS_MAX_FRAME_BYTES);
                break;
            }
            DWORD newCap = cap ? (cap > WS_MAX_FRAME_BYTES / 2 ? WS_MAX_FRAME_BYTES : cap * 2) : 262144;
            unsigned char *nb = (unsigned char *)realloc(buf, newCap);
            if (!nb) {
                logmsg("NET receive buffer out of memory (%lu bytes)", newCap);
                break;
            }
            buf = nb;
            cap = newCap;
        }
        e = WinHttpWebSocketReceive(c.ws, buf + len, cap - len - 1, &got, &type);
        if (e) { logmsg("NET receive ended (%lu)", e); break; }
        if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
            USHORT code = 0; char reason[124] = { 0 }; DWORD rl = 0;
            WinHttpWebSocketQueryCloseStatus(c.ws, &code, reason, sizeof(reason) - 1, &rl);
            logmsg("NET server closed the connection (%u %.*s)", code, (int)rl, reason);
            break;
        }
        len += got;
        if (type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE || type == WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE)
            continue;                               // more of the same message follows
        if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) { buf[len] = 0; inbox_msg((char *)buf); }
        len = 0;
        if (cap > 2u * 1024u * 1024u) {
            unsigned char *shrunk = (unsigned char *)realloc(buf, 262144);
            if (shrunk) { buf = shrunk; cap = 262144; }
        }
    }

    EnterCriticalSection(&g_sendLock);
    if (g_ws == c.ws) g_ws = NULL;
    LeaveCriticalSection(&g_sendLock);
    if (r->gen == g_netGen) {
        samples_disconnected();
        char prevSess[4] = "";
        EnterCriticalSection(&g_netTextLock);
        strcpy_s(prevSess, sizeof(prevSess), g_session);
        LeaveCriticalSection(&g_netTextLock);
        net_reset();
        if (g_netErr[0]) {
            net_status(NET_ERR, "%s", g_netErr);
        } else if (r->retry < 5) {
            int attempt = r->retry + 1;
            int delayMs = 1000 << (r->retry < 3 ? r->retry : 3); // 1s, 2s, 4s, 8s, 8s
            net_status(NET_CONNECTING, "Reconectando (%d/5) em %ds...", attempt, delayMs / 1000);
            for (int w = 0; w < delayMs && r->gen == g_netGen; w += 100) Sleep(100);
            if (r->gen == g_netGen) {
                NetReq *nr = (NetReq *)calloc(1, sizeof(NetReq));
                if (nr) {
                    nr->gen = r->gen;
                    nr->retry = attempt;
                    strncpy_s(nr->pw, sizeof(nr->pw), r->pw, _TRUNCATE);
                    strncpy_s(nr->owner, sizeof(nr->owner), r->owner, _TRUNCATE);
                    // Build clean base URL (strip trailing slashes and any /i/<CODE> invite path).
                    char baseUrl[512];
                    strncpy_s(baseUrl, sizeof(baseUrl), r->url, _TRUNCATE);
                    if (prevSess[0]) {
                        char *invPos = strstr(baseUrl, "/i/");
                        if (invPos) *invPos = 0;
                    }
                    {
                        size_t bl = strlen(baseUrl);
                        while (bl > 0 && baseUrl[bl - 1] == '/') baseUrl[--bl] = 0;
                    }
                    // If we were hosting (or joined via one-time invite) and already had a slot,
                    // rejoin that slot directly using resumeToken instead of re-hosting or reusing a consumed invite.
                    if (prevSess[0] && (r->host || invite[0])) {
                        nr->host = 0;
                        sprintf_s(nr->url, sizeof(nr->url), "%s/%s", baseUrl, prevSess);
                    } else {
                        nr->host = r->host;
                        strncpy_s(nr->url, sizeof(nr->url), r->url, _TRUNCATE);
                    }
                    HANDLE th = CreateThread(NULL, 0, netThread, nr, 0, NULL);
                    if (th) CloseHandle(th);
                    else { SecureZeroMemory(nr, sizeof(*nr)); free(nr); }
                }
            }
        } else {
            net_status(NET_ERR, "Connection to %s lost", u.shown);
        }
    }
    net_close_handles(&c);
done:
    free(buf);
    SecureZeroMemory(r, sizeof(*r));
    free(r);
    return 0;
}

static void net_connect(const char *url, const char *pw, int host, const char *owner) {
    NetReq *r = (NetReq *)calloc(1, sizeof(NetReq));
    HANDLE th;
    if (!r) { logmsg("net_connect out of memory"); return; }
    r->gen = InterlockedIncrement(&g_netGen);
    r->host = host;
    strncpy_s(r->url, sizeof(r->url), url, _TRUNCATE);
    strncpy_s(r->pw, sizeof(r->pw), pw ? pw : "", _TRUNCATE);
    strncpy_s(r->owner, sizeof(r->owner), owner ? owner : "", _TRUNCATE);
    {
        NetUrl u;
        if (parse_url(url, &u)) net_status(NET_CONNECTING, "Connecting to %s...", u.shown);
    }
    th = CreateThread(NULL, 0, netThread, r, 0, NULL);
    if (th) CloseHandle(th);
    else { SecureZeroMemory(r, sizeof(*r)); free(r); }
}

// Main thread. Sends a close frame; the net thread sees the server's reply and cleans up.
static void net_disconnect(void) {
    static const char kBye[] = "{\"t\":\"bye\"}";
    flim_lhost_stop();
    InterlockedIncrement(&g_netGen);
    EnterCriticalSection(&g_sendLock);
    if (g_ws) {
        WinHttpWebSocketSend(g_ws, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE, (PVOID)kBye, (DWORD)(sizeof(kBye) - 1));
        WinHttpWebSocketShutdown(g_ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, NULL, 0);
        g_ws = NULL;
    }
    LeaveCriticalSection(&g_sendLock);
    samples_disconnected();
    net_reset();
    SecureZeroMemory(g_resumeToken, sizeof(g_resumeToken));
    net_status(NET_OFF, "Not connected");
}

// ---------------- splash ----------------
// FL draws its startup fruit from <FL>\Artwork\Skins\Default\Title.png (read with CreateFileW
// right after TApplication is created). In this process only, that open is redirected to the
// bean (IDR_SPLASH, written to %TEMP%\flim\<pid>\splash.png). The file on disk is untouched,
// so FL started without flim keeps its own fruit. kernel32!CreateFileW is a "jmp [rip+x]" stub
// into kernelbase: we swap the stub's pointer slot (data, not code). It must be in place
// before FL's main thread runs, so it is installed from DllMain (the launcher resumes FL only
// once LoadLibrary has returned).
typedef HANDLE (WINAPI *createfilew_t)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
static createfilew_t g_realCreateFileW = NULL;
static wchar_t g_splashPath[MAX_PATH];
static volatile LONG g_splashState = 0;        // 0 not written yet, 1 ready, -1 failed

static int splash_write(void) {
    HRSRC r = FindResourceW(g_hinst, MAKEINTRESOURCEW(IDR_SPLASH), (LPCWSTR)RT_RCDATA);
    HGLOBAL g = r ? LoadResource(g_hinst, r) : NULL;
    const void *data = g ? LockResource(g) : NULL;
    DWORD n = r ? SizeofResource(g_hinst, r) : 0, wrote = 0;
    wchar_t dir[MAX_PATH];
    HANDLE f;
    if (!data || !n) return 0;
    GetTempPathW(MAX_PATH, dir);
    wcscat_s(dir, MAX_PATH, L"flcoop");
    CreateDirectoryW(dir, NULL);
    swprintf_s(dir + wcslen(dir), MAX_PATH - wcslen(dir), L"\\%lu", GetCurrentProcessId());
    CreateDirectoryW(dir, NULL);
    swprintf_s(g_splashPath, MAX_PATH, L"%s\\splash.png", dir);
    f = g_realCreateFileW(g_splashPath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    WriteFile(f, data, n, &wrote, NULL);
    CloseHandle(f);
    return wrote == n;
}

static int is_fl_title_png(LPCWSTR p) {
    static const wchar_t tail[] = L"\\Artwork\\Skins\\Default\\Title.png";
    size_t n, t = (sizeof(tail) / sizeof(wchar_t)) - 1;
    if (!p) return 0;
    n = wcslen(p);
    return n >= t && _wcsicmp(p + n - t, tail) == 0;
}

static HANDLE WINAPI hook_CreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                                      DWORD disp, DWORD flags, HANDLE tmpl) {
    if (g_splashState >= 0 && disp == OPEN_EXISTING && !(access & GENERIC_WRITE) && is_fl_title_png(name)) {
        if (g_splashState == 0) InterlockedExchange(&g_splashState, splash_write() ? 1 : -1);
        if (g_splashState == 1) {
            HANDLE h = g_realCreateFileW(g_splashPath, access, share, sa, disp, flags, tmpl);
            if (h != INVALID_HANDLE_VALUE) return h;
        }
    }
    return g_realCreateFileW(name, access, share, sa, disp, flags, tmpl);
}

static void splash_hook_install(void) {
    unsigned char *stub = (unsigned char *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "CreateFileW");
    void **slot;
    DWORD old;
    if (!stub) return;
    if (stub[0] == 0x48) stub++;                                  // optional REX.W
    if (stub[0] != 0xFF || stub[1] != 0x25) return;               // not "jmp [rip+disp32]": keep FL's fruit
    slot = (void **)(stub + 6 + *(int32_t *)(stub + 2));
    if (!VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old)) return;
    g_realCreateFileW = (createfilew_t)*slot;
    InterlockedExchangePointer(slot, (void *)hook_CreateFileW);
    VirtualProtect(slot, sizeof(void *), old, &old);
}

static void mb_log_sink(const char *line) { logmsg("%s", line); }

static void on_bridge_transport(int playing, int loopMode, int songTicks) {
    InterlockedExchange(&g_syncPlayLocalState, playing ? 1 : 0);
    if (!g_syncPlayEnabled || g_netState != NET_ON) return;
    DWORD t = GetTickCount();
    if ((int)(t - g_syncPlaySuppressUntil) < 0 || t - g_syncPlayLastSend < 120) return;
    g_syncPlayLastSend = t;
    char sm[192];
    if (loopMode >= 0 && songTicks >= 0) {
        sprintf_s(sm, sizeof(sm), "{\"t\":\"coop\",\"action\":\"transport.sync\",\"data\":{\"playing\":%s,\"mode\":%d,\"pos\":%d}}",
                  playing ? "true" : "false", loopMode ? 1 : 0, songTicks);
    } else if (loopMode >= 0) {
        sprintf_s(sm, sizeof(sm), "{\"t\":\"coop\",\"action\":\"transport.sync\",\"data\":{\"playing\":%s,\"mode\":%d}}",
                  playing ? "true" : "false", loopMode ? 1 : 0);
    } else {
        sprintf_s(sm, sizeof(sm), "{\"t\":\"coop\",\"action\":\"transport.sync\",\"data\":{\"playing\":%s}}",
                  playing ? "true" : "false");
    }
    ws_send(sm);
    logmsg("MIDI_BRIDGE: TX transport.sync playing=%d mode=%d pos=%d", playing, loopMode, songTicks);
}

static void on_bridge_projload(int status) {
    logmsg("MIDI_BRIDGE: project load event status=%d", status);
}

static void on_bridge_jam_note(int ch, int note, int vel) {
    if (g_netState != NET_ON || !g_liveJamEnabled) return;
    char sm[128];
    sprintf_s(sm, sizeof(sm), "{\"t\":\"op\",\"op\":{\"kind\":\"jam.note\",\"ch\":%d,\"n\":%d,\"v\":%d}}", ch, note, vel);
    ws_send(sm);
}

// ---------------- boot ----------------
static DWORD WINAPI engineMain(LPVOID p) {
    (void)p;
    srand(GetTickCount() ^ GetCurrentProcessId());
    flim_midi_bridge_set_logger(mb_log_sink);
    flim_midi_bridge_set_transport_cb(on_bridge_transport);
    flim_midi_bridge_set_projload_cb(on_bridge_projload);
    flim_midi_bridge_set_jam_cb(on_bridge_jam_note);
    flim_midi_bridge_set_param_label_cb(on_bridge_param_label);
    flim_midi_bridge_install();
    flim_midi_bridge_start_tx_thread();
    logmsg("=== flcoop v." FLIM_VERSION " - engine loaded ===");
    logmsg("MIDI_BRIDGE: hooks installed %d/%d", flim_midi_bridge_hooks_installed(), flim_midi_bridge_hooks_total());

    HMODULE fl = NULL;
    int tries;
    for (tries = 0; tries < 600 && !fl; tries++) { fl = GetModuleHandleW(FL_MODULE); if (!fl) Sleep(50); }
    if (!fl) { logmsg("FLEngine module not found"); return 0; }
    {   // which FL build: its row in k_flBuilds, or nothing (flim stays off, FL runs as usual)
        wchar_t path[MAX_PATH], ver[64] = L"?";
        DWORD h = 0, n;
        int i;
        GetModuleFileNameW(fl, path, MAX_PATH);
        n = GetFileVersionInfoSizeW(path, &h);
        if (n) {
            void *buf = malloc(n);
            VS_FIXEDFILEINFO *fi = NULL;
            UINT len = 0;
            if (buf && GetFileVersionInfoW(path, 0, n, buf) && VerQueryValueW(buf, L"\\", (void **)&fi, &len) && fi) {
                InterlockedExchange(&g_flMajorVer, (LONG)HIWORD(fi->dwFileVersionMS));
                swprintf_s(ver, 64, L"%u.%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
                           HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
            }
            free(buf);
        }
        for (i = 0; i < (int)(sizeof(k_flBuilds) / sizeof(k_flBuilds[0])); i++)
            if (wcscmp(k_flBuilds[i].build, ver) == 0) g_fl = k_flBuilds[i];
        if (!g_fl.build) {
            InterlockedExchange(&g_bridgeOnlyMode, 1);
            logmsg("FL build %S not in native table: running in resilient MIDI-bridge mode", ver);
        } else {
            logmsg("FL build %S: using its address table", ver);
        }
    }
    g_flBase = (char *)fl;
    if (!g_bridgeOnlyMode) {
        g_rec = (rec_t)(g_flBase + REC_RVA);
        g_setEnabled = (setenabled_t)(g_flBase + MUTE_RVA);
        g_savePreset = (presetfile_t)(g_flBase + (SAVEPRESET_VA - IMG_BASE));
        g_loadPreset = (presetfile_t)(g_flBase + (LOADPRESET_VA - IMG_BASE));
        g_hasPlugin  = (hasplugin_t)(g_flBase + (HASPLUGIN_VA - IMG_BASE));
        g_getPlugin  = (getplugin_t)(g_flBase + (GETPLUGIN_VA - IMG_BASE));
        g_intfClear  = (intfclear_t)(g_flBase + (INTFCLEAR_VA - IMG_BASE));
        g_addChannel = (addchan_t)(g_flBase + (ADDCHAN_VA - IMG_BASE));
        g_delChannel = (delchan_t)(g_flBase + (DELCHAN_VA - IMG_BASE));
        g_resolve    = (resolver_t)(g_flBase + (RESOLVER_VA - IMG_BASE));
        g_moveChans  = (movechan_t)(g_flBase + (MOVECHAN_VA - IMG_BASE));
        g_noteArr    = (notearr_t)(g_flBase + (NOTEARR_VA - IMG_BASE));
        g_noteDel    = (notedel_t)(g_flBase + (NOTEDEL_VA - IMG_BASE));
        g_gridRefresh = (gridrefresh_t)(g_flBase + (GRIDREFRESH_VA - IMG_BASE));
        logmsg("FLEngine base=%p rec=%p setEnabled=%p", (void *)fl, (void *)g_rec, (void *)g_setEnabled);
    } else {
        logmsg("FLEngine base=%p (bridge-only mode: raw offsets disabled)", (void *)fl);
    }
    logmsg("splash hook %s, splash %ld", g_realCreateFileW ? "on" : "OFF (kernel32 stub not recognised)", g_splashState);

    // per-process scratch dir for plugin state files
    GetTempPathA(MAX_PATH, g_tmpDir);
    strcat_s(g_tmpDir, MAX_PATH, "flcoop");
    CreateDirectoryA(g_tmpDir, NULL);
    sprintf_s(g_tmpDir + strlen(g_tmpDir), MAX_PATH - strlen(g_tmpDir), "\\%lu", GetCurrentProcessId());
    CreateDirectoryA(g_tmpDir, NULL);

    {
        char *slash;
        GetModuleFileNameA(NULL, g_fxDeletePreset, MAX_PATH);
        slash = strrchr(g_fxDeletePreset, '\\');
        if (slash) slash[1] = 0;
        strcat_s(g_fxDeletePreset, MAX_PATH, "Data\\System\\(delete) effect.fst");
        if (GetFileAttributesA(g_fxDeletePreset) == INVALID_FILE_ATTRIBUTES) logmsg("WARNING: %s not found", g_fxDeletePreset);
    }

    // Wait for the main window (FL fully booted), then hook its message loop.
    if (install_mainthread_hook() != 0) return 0;

    // FL loads the startup template a moment after its window appears, which
    // resets every param. Join only once params have been quiet for SETTLE_MS,
    // otherwise that reset would be taken for edits (or undo the joined state).
    if (!g_bridgeOnlyMode) {
        const DWORD SETTLE_MS = 3000, SETTLE_MAX_MS = 60000;
        DWORD start = GetTickCount(), quietSince;
        while (!fl_ready() && GetTickCount() - start < SETTLE_MAX_MS) Sleep(100);
        logmsg("FL ready after %lu ms", GetTickCount() - start);
        Sleep(500);
        quietSince = GetTickCount();
        rescan();
        while (GetTickCount() - quietSince < SETTLE_MS && GetTickCount() - start < SETTLE_MAX_MS) {
            Sleep(250);
            LONG before = g_nslot;
            int i, changed = 0;
            rescan();
            for (i = 0; i < g_nslot; i++) {
                uint32_t v = read_value(g_slots[i].id);
                if (v != g_slots[i].last) { g_slots[i].last = v; changed++; }
            }
            if (changed || g_nslot != before) quietSince = GetTickCount();
        }
        logmsg("settled after %lu ms (%ld params)", GetTickCount() - start, g_nslot);
        EnumWindows(findMainForm, (LPARAM)&g_mainForm);
        logmsg("main form %p", (void *)g_mainForm);
        patops_install();
        InterlockedExchange(&g_uiWanted, 1);
        PostMessageW(g_mainWnd, WM_NULL, 0, 0);
    } else {
        DWORD start = GetTickCount();
        while (!g_mainForm && GetTickCount() - start < 30000) {
            EnumWindows(findMainForm, (LPARAM)&g_mainForm);
            if (!g_mainForm) Sleep(150);
        }
        logmsg("bridge-only mode ready after %lu ms (main form %p)", GetTickCount() - start, (void *)g_mainForm);
        InterlockedExchange(&g_uiWanted, 1);
        PostMessageW(g_mainWnd, WM_NULL, 0, 0);
    }

    {   // who we are: flim.ini name (flim.exe's setup), FLIM_NAME overrides (dev: two FLs on one PC)
        wchar_t w[128], clean[FLIM_NAME_MAX + 1];
        char env[600], pw[256] = "";
        if (GetEnvironmentVariableW(L"FLIM_NAME", w, 128) == 0) flimcfg_get(L"name", w, 128);
        if (flim_sanitize_name(w, clean, FLIM_NAME_MAX + 1))
            WideCharToMultiByte(CP_UTF8, 0, clean, -1, g_myName, sizeof(g_myName), NULL, NULL);
        else sprintf_s(g_myName, sizeof(g_myName), "FL-%lu", GetCurrentProcessId());
        {
            unsigned char rnd[16];
            if (BCryptGenRandom(NULL, rnd, sizeof(rnd), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0) {
                static const char hx[] = "0123456789abcdef";
                int i;
                g_myId[0] = 'f'; g_myId[1] = 'l'; g_myId[2] = '-';
                for (i = 0; i < 16; i++) {
                    g_myId[3 + i * 2]     = hx[rnd[i] >> 4];
                    g_myId[3 + i * 2 + 1] = hx[rnd[i] & 0xF];
                }
                g_myId[35] = 0;
            } else {
                sprintf_s(g_myId, sizeof(g_myId), "fl-%lu-%llu", GetCurrentProcessId(), (unsigned long long)GetTickCount64());
            }
        }
        logmsg("I am %s (%s); not connected until Connect is clicked", g_myName, g_myId);

        // dev / tests: connect right away
        if (GetEnvironmentVariableA("FLIM_AUTOCONNECT", env, sizeof(env)) == 0) {
            char srv[256];
            if (GetEnvironmentVariableA("FLIM_SERVER", srv, sizeof(srv)) > 0) sprintf_s(env, sizeof(env), "ws://%s", srv);
            else env[0] = 0;
        }
        if (env[0]) {
            char own[256] = "", hv[8] = "";
            int host = GetEnvironmentVariableA("FLIM_HOST", hv, sizeof(hv)) > 0 && hv[0] == '1';
            GetEnvironmentVariableA("FLIM_PASSWORD", pw, sizeof(pw));
            // no FLIM_OWNER_KEY at all: the owner key saved in flim.ini (what the Host dialog fills in)
            if (host && !GetEnvironmentVariableA("FLIM_OWNER_KEY", own, sizeof(own)) && GetLastError() == ERROR_ENVVAR_NOT_FOUND)
                flimcfg_get_secret(L"owner_key", own, sizeof(own));
            if (host) {   // note mode: FLIM_NOTES_MODE=merge|lock, else the host dialog's last choice
                char nm[16] = "";
                wchar_t wm[16] = L"";
                if (GetEnvironmentVariableA("FLIM_NOTES_MODE", nm, sizeof(nm))) InterlockedExchange(&g_hostMerge, strcmp(nm, "merge") == 0);
                else { flimcfg_get(L"notes_mode", wm, 16); InterlockedExchange(&g_hostMerge, wcscmp(wm, L"merge") == 0); }
            }
            net_connect(env, pw, host, own);
            SecureZeroMemory(pw, sizeof(pw)); SecureZeroMemory(own, sizeof(own));
        }
    }
    // This thread installed the main-thread hooks, and Windows removes a hook when the
    // thread that set it exits: it must stay alive for as long as FL runs.
    for (;;) Sleep(INFINITE);
}

static volatile LONG g_locksInit = 0;

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hinst = h;
        DisableThreadLibraryCalls(h);
        splash_hook_install();
        InitializeCriticalSection(&g_sendLock);
        InitializeCriticalSection(&g_slotLock);
        InitializeCriticalSection(&g_qLock);
        InitializeCriticalSection(&g_heldLock);
        InitializeCriticalSection(&g_handleMsgLock);
        InitializeCriticalSection(&g_ulockLock);
        InitializeCriticalSection(&g_fncLock);
        InitializeCriticalSection(&g_netTextLock);
        InitializeCriticalSection(&g_sampleLock);
        InitializeCriticalSection(&g_outLock);
        InitializeCriticalSection(&g_inLock);
        InterlockedExchange(&g_locksInit, 1);
        g_outEvt = CreateEventW(NULL, FALSE, FALSE, NULL);
        g_inEvt = CreateEventW(NULL, FALSE, FALSE, NULL);
        {
            char v[8];
            g_noLocal = GetEnvironmentVariableA("FLIM_SAMPLE_NOLOCAL", v, sizeof(v)) && v[0] == '1';
            g_curNoCover = GetEnvironmentVariableA("FLIM_CURSOR_NOCOVER", v, sizeof(v)) && v[0] == '1';
        }
        {
            HANDLE th;
            th = CreateThread(NULL, 0, outThread, NULL, 0, NULL); if (th) CloseHandle(th);
            th = CreateThread(NULL, 0, inThread, NULL, 0, NULL);  if (th) CloseHandle(th);
            th = CreateThread(NULL, 0, engineMain, NULL, 0, NULL); if (th) CloseHandle(th);
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        flim_midi_bridge_shutdown();
        // Keep DllMain detach strictly deadlock-safe: never wait on threads under Loader Lock.
        // Only release handles/locks on explicit FreeLibrary (reserved == NULL); on process exit
        // the OS reclaims all resources safely.
        if (!reserved && InterlockedExchange(&g_locksInit, 0)) {
            if (g_outEvt) { CloseHandle(g_outEvt); g_outEvt = NULL; }
            if (g_inEvt)  { CloseHandle(g_inEvt);  g_inEvt  = NULL; }
            DeleteCriticalSection(&g_inLock);
            DeleteCriticalSection(&g_outLock);
            DeleteCriticalSection(&g_sampleLock);
            DeleteCriticalSection(&g_netTextLock);
            DeleteCriticalSection(&g_fncLock);
            DeleteCriticalSection(&g_ulockLock);
            DeleteCriticalSection(&g_handleMsgLock);
            DeleteCriticalSection(&g_heldLock);
            DeleteCriticalSection(&g_qLock);
            DeleteCriticalSection(&g_slotLock);
            DeleteCriticalSection(&g_sendLock);
        }
    }
    return TRUE;
}
