// Shared HUD/overlay state: local profile color (synced to all peers), U9 lag nudge, modal guard.
#pragma once
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include "../common/flim_config.h"

#define WM_FLIM_UI_ACTION (WM_APP + 19)

static int g_hudExpanded = 0;        // 0 = 28px bar, 1 = 520x390 ImGui overlay panel
static int g_imguiReady  = 0;        // 1 if DX11 + Dear ImGui initialized on g_netBar
static int g_modalOpen   = 0;        // 1 while a Win32 DialogBox/PopupMenu is open (pauses timer render)
static int g_expX = 0, g_expW = 22;  // fallback GDI button coords

// Local participant chosen color (saved in flim.ini as cur_rgb and synced to all peers)
static COLORREF g_myColorRgb    = RGB(0x3D, 0xC8, 0xFF);
static char     g_myColorHex[8] = "#3DC8FF";

// U9: Lag-aware turn-taking nudge (>150ms for >=10s)
static ULONGLONG g_highPingSince     = 0;
static int       g_lagNudgeActive    = 0;
static int       g_lagNudgeDismissed = 0;

static void profile_color_sync_hex(void) {
    sprintf_s(g_myColorHex, sizeof(g_myColorHex), "#%02X%02X%02X",
              GetRValue(g_myColorRgb), GetGValue(g_myColorRgb), GetBValue(g_myColorRgb));
}

static void u13_load_prefs(void) {
    wchar_t v[32];
    flimcfg_get(L"cur_rgb", v, 32);
    if (v[0]) {
        const wchar_t *p = (v[0] == L'#') ? v + 1 : v;
        unsigned long hex = wcstoul(p, NULL, 16);
        g_myColorRgb = RGB((hex >> 16) & 0xFF, (hex >> 8) & 0xFF, hex & 0xFF);
    }
    profile_color_sync_hex();
}

static void u13_save_prefs(void) {
    wchar_t v[16];
    profile_color_sync_hex();
    swprintf_s(v, 16, L"%02X%02X%02X",
               GetRValue(g_myColorRgb), GetGValue(g_myColorRgb), GetBValue(g_myColorRgb));
    flimcfg_set(L"cur_rgb", v);
}

static void u9_update_ping(LONG pingMs, int online) {
    if (!online || pingMs < 0) { g_highPingSince = 0; g_lagNudgeActive = 0; g_lagNudgeDismissed = 0; return; }
    ULONGLONG now = GetTickCount64();
    if (pingMs > 150) {
        if (!g_highPingSince) g_highPingSince = now;
        else if (now - g_highPingSince >= 10000 && !g_lagNudgeDismissed) g_lagNudgeActive = 1;
    } else {
        g_highPingSince = 0;
        g_lagNudgeActive = 0;
    }
}
