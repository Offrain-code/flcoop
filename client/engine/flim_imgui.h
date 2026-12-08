// C ABI bridge for the C++ / Dear ImGui (DX11) HUD & 5-tab collaborative overlay.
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

typedef struct {
    int netState;           // 0=off, 1=connecting, 2=on
    int isLeader;
    int collapsed;          // 1 = 104x28 compact pill
    int expanded;           // 1 = 520x390 5-tab overlay
    LONG pingMs;
    const char *statusUtf8; // short status string
    const char *peersJson;  // latest welcome/presence JSON (includes peer colors)
    const char *myName;
    const char *myId;
    COLORREF   *myColorRgb; // RGB chosen by local user (synced to all peers)
    // U9 Lag-aware nudge
    int *lagNudgeActive;
    int *lagNudgeDismissed;
    // Non-modal callbacks (safe during frame)
    void (*on_ws_send)(const char *json);
    void (*on_apply_profile)(const char *newNameUtf8, COLORREF newRgb);
} FlimImGuiCtx;

int  flim_imgui_init(HWND hwnd, int w, int h);
void flim_imgui_shutdown(void);
void flim_imgui_resize(int w, int h);
int  flim_imgui_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
int  flim_imgui_render(const FlimImGuiCtx *ctx);
void flim_imgui_on_coop_state(const char *json);
void flim_imgui_on_coop_export(const char *json);
void flim_imgui_reset_state(void);

#ifdef __cplusplus
}
#endif
