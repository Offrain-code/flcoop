// C ABI bridge for the C++ / Dear ImGui (DX11) HUD & 6-tab collaborative overlay.
#pragma once
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

// Deferred UI actions returned by flim_imgui_render so modal dialogs & resizes
// ALWAYS execute outside ImGui::NewFrame()..Render() (prevents re-entrancy crash).
#define FLIM_ACT_NONE            0
#define FLIM_ACT_CONNECT         1
#define FLIM_ACT_HOST            2
#define FLIM_ACT_HOST_CTRL       3
#define FLIM_ACT_TOGGLE_COLLAPSE 4
#define FLIM_ACT_TOGGLE_EXPAND   5
#define FLIM_ACT_OPEN_MENU       6
#define FLIM_ACT_CURSOR_CHAT     7
#define FLIM_ACT_CLAIM_CUR       8
#define FLIM_ACT_STAMP_MENU      9
#define FLIM_ACT_STICKY_NOTE     10
#define FLIM_ACT_FOLLOW_ME       11

typedef struct {
    int pl;        // 0 = piano roll, 1 = playlist
    int p;         // pattern or arrangement index
    int x, y;      // song-space coordinates (tick + key*100 / track*100+pct)
    int leftSec;
    COLORREF color;
    char code[16];
    char by[32];
} FlimStampDraw;

typedef struct {
    int id;
    int pl;        // 0 = piano roll, 1 = playlist
    int p;         // pattern or arrangement index
    int x, y;      // song-space coordinates
    COLORREF color;
    char text[128];
    char by[32];
    char time[12];
} FlimNoteDraw;

typedef struct {
    int netState;           // 0=off, 1=connecting, 2=on
    int isLeader;
    int collapsed;          // 1 = 104x28 compact pill
    int expanded;           // 1 = 560x400 6-tab overlay
    int curPat;             // current FL pattern index (for U7 claim alert)
    LONG pingMs;
    const char *statusUtf8; // short status string
    const char *peersJson;  // latest welcome/presence JSON (includes peer colors)
    const char *myName;
    const char *myId;
    const char *baseLinkUrl; // e.g. "https://flim.fly.dev" for short invite links (S11)
    const char *followBanner; // U6 temporary follow notice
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
    char *hkStamp;
    char *hkClaim;
    char *hkNote;
    char *hkFollow;
    // Non-modal callbacks (safe during frame)
    void (*on_ws_send)(const char *json);
    void (*on_apply_profile)(const char *newNameUtf8, COLORREF newRgb);
    void (*on_save_hotkeys)(char hud, char chat, char stamp, char claim, char note, char follow);
} FlimImGuiCtx;

int  flim_imgui_init(HWND hwnd, int w, int h);
void flim_imgui_shutdown(void);
void flim_imgui_resize(int w, int h);
int  flim_imgui_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
int  flim_imgui_render(const FlimImGuiCtx *ctx);
void flim_imgui_on_coop_state(const char *json);
void flim_imgui_on_coop_export(const char *json);
void flim_imgui_reset_state(void);
int  flim_imgui_get_stamps(FlimStampDraw *out, int maxOut);
int  flim_imgui_get_notes(FlimNoteDraw *out, int maxOut);

#ifdef __cplusplus
}
#endif
