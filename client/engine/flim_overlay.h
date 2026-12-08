// Shared HUD/overlay state: U13 cursor+chat color prefs (flim.ini) and U9 lag-aware nudge.
// Rendering & 6-tab interactive UI live in flim_imgui.cpp (C++ + Dear ImGui DX11).
#pragma once
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include "../common/flim_config.h"

static int g_hudExpanded = 0;        // 0 = 28px bar, 1 = 540x390 ImGui overlay panel
static int g_imguiReady  = 0;        // 1 if DX11 + Dear ImGui initialized on g_netBar
static int g_expX = 0, g_expW = 22;  // fallback GDI button coords

// U13: Cursor + Chat synced preferences (saved in flim.ini, 100% local, zero lag)
static int      g_curShape     = 0;                       // 0=Seta, 1=Mao, 2=Mira, 3=Circulo
static int      g_curColorAuto = 1;                       // 1=Auto per peer, 0=Custom FL-wheel RGB
static COLORREF g_curCustomRgb = RGB(0x3D, 0xC8, 0xFF);   // Shared by cursor & chat/label

// U9: Lag-aware turn-taking nudge (>150ms for >=10s)
static ULONGLONG g_highPingSince     = 0;
static int       g_lagNudgeActive    = 0;
static int       g_lagNudgeDismissed = 0;

static void u13_load_prefs(void) {
    wchar_t v[32];
    flimcfg_get(L"cur_shape", v, 32);
    if (v[0]) { int n = _wtoi(v); if (n >= 0 && n < 4) g_curShape = n; }
    flimcfg_get(L"cur_auto", v, 32);
    if (v[0]) g_curColorAuto = (v[0] != L'0') ? 1 : 0;
    flimcfg_get(L"cur_rgb", v, 32);
    if (v[0]) {
        unsigned long hex = wcstoul(v, NULL, 16);
        g_curCustomRgb = RGB((hex >> 16) & 0xFF, (hex >> 8) & 0xFF, hex & 0xFF);
    }
}

static void u13_save_prefs(void) {
    wchar_t v[16];
    swprintf_s(v, 16, L"%d", g_curShape);     flimcfg_set(L"cur_shape", v);
    flimcfg_set(L"cur_auto", g_curColorAuto ? L"1" : L"0");
    swprintf_s(v, 16, L"%02X%02X%02X",
               GetRValue(g_curCustomRgb), GetGValue(g_curCustomRgb), GetBValue(g_curCustomRgb));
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
