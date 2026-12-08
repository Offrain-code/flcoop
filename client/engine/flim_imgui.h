// C ABI bridge for the C++ / Dear ImGui (DX11) HUD & 6-tab collaborative overlay.
#pragma once
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int netState;           // 0=off, 1=connecting, 2=on
    int isLeader;
    int collapsed;          // 1 = 104x28 compact pill
    int expanded;           // 1 = 540x400 6-tab overlay
    LONG pingMs;
    const char *statusUtf8; // short status string
    const char *peersJson;  // latest welcome/presence JSON
    const char *myName;
    const char *myId;
    // U13 Cursor + Chat synced preferences
    int *curShape;          // 0=Seta, 1=Mao, 2=Mira, 3=Circulo
    int *curColorAuto;      // 1=Auto per peer, 0=Custom RGB
    COLORREF *curCustomRgb; // RGB(r,g,b) shared by cursor and chat/label
    // U9 Lag-aware nudge
    int *lagNudgeActive;
    int *lagNudgeDismissed;
    // Callbacks into flim_engine.c
    void (*on_ws_send)(const char *json);
    void (*on_connect_click)(void);
    void (*on_host_click)(int ctrlHeld);
    void (*on_toggle_collapse)(void);
    void (*on_toggle_expand)(void);
    void (*on_save_u13)(void);
    void (*on_drag_start)(void);
    void (*on_open_menu)(void);
    int  (*on_capture_grid_target)(char *targetOut, int targetCap, int *patOut, int *tickOut, int *yOut);
} FlimImGuiCtx;

int  flim_imgui_init(HWND hwnd, int w, int h);
void flim_imgui_shutdown(void);
void flim_imgui_resize(int w, int h);
int  flim_imgui_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
void flim_imgui_render(const FlimImGuiCtx *ctx);
void flim_imgui_on_coop_state(const char *json);
void flim_imgui_on_coop_export(const char *json);
void flim_imgui_reset_state(void);
void flim_imgui_open_sticky_tab(const char *target, int pat, int tick, int y);
int  flim_imgui_wants_keyboard(void);

#ifdef __cplusplus
}
#endif
