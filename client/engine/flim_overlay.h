// Shared HUD/overlay state: local profile color (synced to all peers), U9 lag nudge, hotkeys, E6 VSTs, modal guard.
#pragma once
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include "../common/flim_config.h"

#define WM_FLIM_UI_ACTION (WM_APP + 19)

static int g_hudExpanded = 0;        // 0 = compact bar (36px), 1 = expanded 5-tab ImGui overlay panel
static int g_imguiReady  = 0;        // 1 if DX11 + Dear ImGui initialized on g_netBar
static int g_modalOpen   = 0;        // 1 while a Win32 DialogBox/PopupMenu is open (pauses timer render)
static int g_expX = 0, g_expW = 24;  // fallback GDI button coords

// Local participant chosen color (saved in flim.ini as cur_rgb and synced to all peers)
static COLORREF g_myColorRgb    = RGB(0x3D, 0xC8, 0xFF);
static char     g_myColorHex[8] = "#3DC8FF";

// Customizable Ctrl+Alt+<key> shortcuts (saved in flim.ini)
static char g_hkHud   = 'O';
static char g_hkChat  = 'T';
static char g_hkClaim = 'K';
static char g_hkNote  = 'N';
static int  g_showGridNotes = 1;     // 1 = show discreet Sticky Note pins on grid
static int  g_visualMode    = 0;     // 0 = Completo, 1 = Sutil, 2 = Modo Foco
static int  g_autosaveMin   = 0;     // 0 = off, 10 or 15 min coordinated checkpoint autosave
static int  g_syncPlayEnabled = 0;   // room-wide Sync Play toggle
static int  g_liveJamEnabled  = 1;   // real-time Live Jam MIDI listening toggle
static char g_followPeerId[64] = ""; // peer ID currently followed (empty = off)

// U9: Lag-aware turn-taking nudge (>150ms for >=10s)
static ULONGLONG g_highPingSince     = 0;
static int       g_lagNudgeActive    = 0;
static int       g_lagNudgeDismissed = 0;

// E6: Missing VSTs detected on local project load
static char g_localMissingVsts[512] = "";
static int  g_vstBannerDismissed    = 0;

static char hk_clean_char(const wchar_t *v, char fallback) {
    if (!v || !v[0]) return fallback;
    wchar_t c = v[0];
    if (c >= L'a' && c <= L'z') c = (wchar_t)(c - L'a' + L'A');
    if (c >= L'A' && c <= L'Z') return (char)c;
    return fallback;
}

static void hk_load_prefs(void) {
    wchar_t v[16];
    flimcfg_get(L"hk_hud",   v, 16); g_hkHud   = hk_clean_char(v, 'O');
    flimcfg_get(L"hk_chat",  v, 16); g_hkChat  = hk_clean_char(v, 'T');
    flimcfg_get(L"hk_claim", v, 16); g_hkClaim = hk_clean_char(v, 'K');
    flimcfg_get(L"hk_note",  v, 16); g_hkNote  = hk_clean_char(v, 'N');
    flimcfg_get(L"show_notes", v, 16);
    g_showGridNotes = (v[0] == L'0') ? 0 : 1;
    flimcfg_get(L"visual_mode", v, 16);
    g_visualMode = (v[0] == L'1') ? 1 : (v[0] == L'2') ? 2 : 0;
    flimcfg_get(L"autosave_min", v, 16);
    {
        int am = _wtoi(v);
        g_autosaveMin = (am == 10 || am == 15) ? am : 0;
    }
    flimcfg_get(L"live_jam", v, 16);
    g_liveJamEnabled = (v[0] == L'0') ? 0 : 1;
}

static void hk_save_prefs(void) {
    wchar_t v[16];
    v[1] = 0;
    v[0] = (wchar_t)g_hkHud;   flimcfg_set(L"hk_hud",   v);
    v[0] = (wchar_t)g_hkChat;  flimcfg_set(L"hk_chat",  v);
    v[0] = (wchar_t)g_hkClaim; flimcfg_set(L"hk_claim", v);
    v[0] = (wchar_t)g_hkNote;  flimcfg_set(L"hk_note",  v);
    flimcfg_set(L"show_notes", g_showGridNotes ? L"1" : L"0");
    flimcfg_set(L"visual_mode", g_visualMode == 1 ? L"1" : g_visualMode == 2 ? L"2" : L"0");
    swprintf_s(v, 16, L"%d", g_autosaveMin);
    flimcfg_set(L"autosave_min", v);
    flimcfg_set(L"live_jam", g_liveJamEnabled ? L"1" : L"0");
}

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
    hk_load_prefs();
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
