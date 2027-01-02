// C ABI bridge for the C++ / Dear ImGui (DX11) HUD & 5-tab collaborative overlay.
#pragma once
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

// Deferred UI actions returned by flim_imgui_render so modal dialogs & resizes
// ALWAYS execute outside ImGui::NewFrame()..Render() (prevents re-entrancy crash).
#define FLIM_ACT_NONE          0
#define FLIM_ACT_CONNECT       1
#define FLIM_ACT_HOST          2
#define FLIM_ACT_HOST_CTRL     3
#define FLIM_ACT_TOGGLE_EXPAND 4
#define FLIM_ACT_OPEN_MENU     5
#define FLIM_ACT_CURSOR_CHAT   6
#define FLIM_ACT_CLAIM_CUR     7
#define FLIM_ACT_STICKY_NOTE   8
#define FLIM_ACT_RESTART_TUNNEL 9
#define FLIM_ACT_RESYNC_NOW    10
#define FLIM_ACT_SAVE_CHECKPOINT 11
#define FLIM_ACT_EXPORT_ZIP    12
#define FLIM_ACT_CLEAN_CACHE   13
#define FLIM_ACT_CMD_PALETTE   14
#define FLIM_ACT_VST_CHECK     15

// Phase 5: Unified Option 1 modal popups (replaces legacy Win32 DialogBox/MessageBox/TrackPopupMenu)
#define FLIM_POP_NONE          0
#define FLIM_POP_CONNECT       1
#define FLIM_POP_HOST          2
#define FLIM_POP_HOSTED        3
#define FLIM_POP_DISCONNECT    4
#define FLIM_POP_ALERT         5
#define FLIM_POP_ACCESS_REQ    6
#define FLIM_POP_VST_CHECK     7
#define FLIM_POP_RESTORE_CP    8
#define FLIM_POP_CTX_MENU      9
#define FLIM_POP_CMD_PALETTE   10

typedef struct {
    int id;
    int pl;        // 0 = piano roll, 1 = playlist
    int p;         // pattern or arrangement index
    int x, y;      // song-space coordinates
    int canDel;    // 1 if local user (author or host) can delete this note
    COLORREF color;
    char text[128];
    char by[32];
    char time[12];
} FlimNoteDraw;

#define FLIM_ZONE_PL_RANGE 0
#define FLIM_ZONE_PL_RECT  1
#define FLIM_ZONE_PAT      2

typedef struct {
    int id;
    int scope;       // FLIM_ZONE_PL_RANGE / PL_RECT / PAT
    int arr;
    int pat;
    int barStart;    // ticks
    int barEnd;      // ticks
    int trackStart;  // 1-based inclusive (PL_RECT)
    int trackEnd;    // 1-based inclusive (PL_RECT)
    int idle;
    int canRelease;  // 1 if local user (owner or host) can release this zone
    int isMine;      // 1 if owned by local user
    COLORREF color;
    char ownerName[32];
    char ownerId[48];
} FlimZoneDraw;

typedef struct {
    int netState;           // 0=off, 1=connecting, 2=on
    int isLeader;
    int expanded;           // 0 = compact top bar, 1 = expanded 5-tab overlay
    int curPat;             // current FL pattern index (for U7 claim alert)
    LONG pingMs;
    const char *statusUtf8; // short status string
    const char *peersJson;  // latest welcome/presence JSON (includes peer colors)
    const char *myName;
    const char *myId;
    const char *baseLinkUrl; // e.g. tunnel URL for short invite links (S11)
    const char *hostedLink;  // full hosted link/code text when hosting
    const char *recentSessions; // newline-separated "url|label" recent sessions from flim.ini
    COLORREF   *myColorRgb; // RGB chosen by local user (synced to all peers)
    // U9 Lag-aware nudge
    int *lagNudgeActive;
    int *lagNudgeDismissed;
    // E6 Missing VSTs local warning
    const char *localMissingVsts;
    int *vstBannerDismissed;
    // Customizable Ctrl+Alt+<key> shortcuts
    char *hkHud;
    char *hkChat;
    char *hkClaim;
    char *hkNote;
    int  *showGridNotes;
    // Phase 3: Visual intensity (0=Completo, 1=Sutil, 2=Modo Foco) & Follow mode
    int  *visualMode;
    const char *followPeerId;
    // Phase 4: Self-contained projects, Checkpoints, Cache management & Sync Play
    int  *autosaveMin;
    int  *syncPlayEnabled;
    int  *liveJamEnabled;
    unsigned long long cacheBytes;
    int   cacheFiles;
    // Phase 1B: Drift Check, Sample Transfer Progress & Local Host Watchdog
    int syncState;          // 0=Sincronizado, 1=Ajustando, 2=Divergencia
    const char *syncDetail;
    int xferActive;
    const char *xferWhat;
    unsigned long long xferDone;
    unsigned long long xferTotal;
    int lhostActive;
    int lhostSrvAlive;
    int lhostTunnelAlive;
    // Official Python MIDI bridge diagnostics (Mini-Doctor)
    int bridgeReady;
    int bridgeOnlyMode;
    int bridgeScriptStale;
    int bridgeRttMs;
    int bridgeTxDropped;
    const char *bridgeDiagUtf8;
    // Non-modal callbacks (safe during frame)
    void (*on_ws_send)(const char *json);
    void (*on_apply_profile)(const char *newNameUtf8, COLORREF newRgb);
    void (*on_save_hotkeys)(char hud, char chat, char claim, char note);
    void (*on_toggle_grid_notes)(int show);
    void (*on_jump_zone)(int scope, int arr, int pat, int barStart, int trackStart);
    int  (*get_peer_loc)(const char *peerId, char *outBuf, int cap);
    int  (*get_peer_activity)(const char *peerId, char *outAct, int cap);
    void (*on_set_visual_mode)(int mode);
    void (*on_jump_peer)(const char *peerId);
    void (*on_toggle_follow_peer)(const char *peerId);
    void (*on_set_autosave)(int min);
    void (*on_save_checkpoint)(const char *label);
    void (*on_restore_checkpoint)(int id);
    void (*on_export_zip)(void);
    void (*on_clean_cache)(int olderThanDays);
    void (*on_toggle_sync_play)(int enabled);
    void (*on_toggle_live_jam)(int enabled);
    // Phase 5: Unified Option 1 modal actions (non-blocking, executed outside Win32 DialogBox)
    void (*on_do_connect)(const char *urlOrInvite, const char *password, const char *name);
    void (*on_do_host)(int localHost, const char *url, const char *password, const char *ownerKey, const char *name);
    void (*on_do_disconnect)(void);
    void (*on_open_logs)(void);
} FlimImGuiCtx;

int  flim_imgui_init(HWND hwnd, int w, int h);
void flim_imgui_shutdown(void);
void flim_imgui_resize(int w, int h);
int  flim_imgui_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
int  flim_imgui_can_drag_header(int x, int y);
int  flim_imgui_render(const FlimImGuiCtx *ctx);
void flim_imgui_on_coop_state(const char *json);
void flim_imgui_on_coop_export(const char *json);
void flim_imgui_reset_state(void);
int  flim_imgui_get_notes(FlimNoteDraw *out, int maxOut, const char *myId, int isLeader);
int  flim_imgui_get_zones(FlimZoneDraw *out, int maxOut, const char *myId, int isLeader);
void flim_imgui_open_popup(int kind, const char *title, const char *body, const char *extra1, int id1);
int  flim_imgui_has_popup(void);

#ifdef __cplusplus
}
#endif
