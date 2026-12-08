// Expandable monochrome/ASCII Discord-style overlay panel (6 tabs) + U13 cursor customization + U9 lag nudge.
#pragma once
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "../common/flim_dark.h"
#include "../common/flim_config.h"

#define FLIM_TAB_COUNT 6
static const wchar_t *const FLIM_TABS[FLIM_TAB_COUNT] = {
    L"PRESENCA", L"VOTACAO", L"COMENTARIOS", L"DECISOES", L"SPLIT", L"RESUMO"
};

static int g_hudExpanded = 0;        // 0 = 28px bar, 1 = 480x340 overlay panel
static int g_hudTab = 0;             // 0..5 active tab
static int g_expX = 0, g_expW = 22;  // "[=]" expand/collapse overlay button on the 28px header

// U13: Cursor customization preferences (saved in flim.ini, 100% local, zero lag)
static int g_curShape = 0;           // 0=Seta, 1=Mao, 2=Mira, 3=Circulo
static int g_curColorIdx = 0;        // 0=Auto, 1=Branco, 2=Cinza, 3=Ciano, 4=Verde, 5=Laranja, 6=Rosa
static int g_curTextIdx = 0;         // 0=Branco, 1=Preto, 2=Cinza, 3=Amarelo

static const wchar_t *const U13_SHAPES[4] = { L"SETA", L"MAO", L"MIRA", L"CIRCULO" };
static const wchar_t *const U13_COLORS[7] = { L"AUTO", L"BRANCO", L"CINZA", L"CIANO", L"VERDE", L"LARANJA", L"ROSA" };
static const COLORREF U13_COLOR_VALS[7] = {
    0, RGB(0xF0, 0xF2, 0xF5), RGB(0x9A, 0xA0, 0xAA), RGB(0x3D, 0xC8, 0xFF),
    RGB(0x5C, 0xE0, 0x7A), RGB(0xFF, 0x8A, 0x3D), RGB(0xFF, 0x5C, 0x8A)
};
static const wchar_t *const U13_TCOLORS[4] = { L"BRANCO", L"PRETO", L"CINZA", L"AMARELO" };
static const COLORREF U13_TCOLOR_VALS[4] = {
    RGB(0xF0, 0xF2, 0xF5), RGB(0x11, 0x12, 0x14), RGB(0x9A, 0xA0, 0xAA), RGB(0xFF, 0xE0, 0x66)
};

// U9: Lag-aware turn-taking nudge (>150ms for >=10s)
static ULONGLONG g_highPingSince = 0;
static int g_lagNudgeActive = 0;
static int g_lagNudgeDismissed = 0;

// Hit regions inside the expanded panel (recomputed during paint for pixel-exact clicks)
typedef struct { RECT rc; int kind; int val; } OvHit;
static OvHit g_ovHits[32];
static int   g_ovHitCount = 0;

static void ov_hit_reset(void) { g_ovHitCount = 0; }
static void ov_hit_add(RECT rc, int kind, int val) {
    if (g_ovHitCount < 32) { g_ovHits[g_ovHitCount].rc = rc; g_ovHits[g_ovHitCount].kind = kind; g_ovHits[g_ovHitCount].val = val; g_ovHitCount++; }
}

static void u13_load_prefs(void) {
    wchar_t v[32];
    flimcfg_get(L"cur_shape", v, 32);      if (v[0]) { int n = _wtoi(v); if (n >= 0 && n < 4) g_curShape = n; }
    flimcfg_get(L"cur_color", v, 32);      if (v[0]) { int n = _wtoi(v); if (n >= 0 && n < 7) g_curColorIdx = n; }
    flimcfg_get(L"cur_text_color", v, 32); if (v[0]) { int n = _wtoi(v); if (n >= 0 && n < 4) g_curTextIdx = n; }
}

static void u13_save_prefs(void) {
    wchar_t v[16];
    swprintf_s(v, 16, L"%d", g_curShape);    flimcfg_set(L"cur_shape", v);
    swprintf_s(v, 16, L"%d", g_curColorIdx); flimcfg_set(L"cur_color", v);
    swprintf_s(v, 16, L"%d", g_curTextIdx);  flimcfg_set(L"cur_text_color", v);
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

static void ov_draw_box_btn(HDC mem, RECT r, const wchar_t *txt, int selected, int kind, int val) {
    HBRUSH fb = CreateSolidBrush(selected ? FLIM_CLR_HOVER : FLIM_CLR_SURFACE);
    HPEN pen = CreatePen(PS_SOLID, 1, selected ? FLIM_CLR_FG : FLIM_CLR_BORDER);
    HGDIOBJ ob = SelectObject(mem, fb), op = SelectObject(mem, pen);
    Rectangle(mem, r.left, r.top, r.right, r.bottom);
    SelectObject(mem, ob); SelectObject(mem, op);
    DeleteObject(fb); DeleteObject(pen);
    SetTextColor(mem, selected ? FLIM_CLR_FG : FLIM_CLR_MUTED);
    DrawTextW(mem, txt, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    ov_hit_add(r, kind, val);
}

static void ov_paint_panel(HDC mem, int W, int H, HFONT boldFont, HFONT smallFont,
                           int netState, LONG pingMs, const char *peersJson) {
    ov_hit_reset();
    // Divider below 28px header
    HPEN sep = CreatePen(PS_SOLID, 1, FLIM_CLR_BORDER);
    HGDIOBJ op = SelectObject(mem, sep);
    MoveToEx(mem, 0, 28, NULL); LineTo(mem, W, 28);
    MoveToEx(mem, 0, 54, NULL); LineTo(mem, W, 54);
    SelectObject(mem, op); DeleteObject(sep);

    // 6-tab bar (y = 29..54)
    SelectObject(mem, smallFont);
    int tabW = (W - 8) / FLIM_TAB_COUNT;
    for (int i = 0; i < FLIM_TAB_COUNT; i++) {
        RECT tr = { 4 + i * tabW, 31, 4 + (i + 1) * tabW - 2, 52 };
        ov_draw_box_btn(mem, tr, FLIM_TABS[i], g_hudTab == i, 1, i);
    }

    int y = 62;
    // U9 Lag Nudge banner (visible on any tab if triggered)
    if (g_lagNudgeActive) {
        RECT nr = { 8, y, W - 8, y + 24 };
        HBRUSH nb = CreateSolidBrush(FLIM_CLR_SURFACE);
        HPEN np = CreatePen(PS_SOLID, 1, FLIM_CLR_FG);
        HGDIOBJ ob = SelectObject(mem, nb), op2 = SelectObject(mem, np);
        Rectangle(mem, nr.left, nr.top, nr.right, nr.bottom);
        SelectObject(mem, ob); SelectObject(mem, op2); DeleteObject(nb); DeleteObject(np);
        SetTextColor(mem, FLIM_CLR_FG);
        RECT tr = { 14, y, W - 36, y + 24 };
        DrawTextW(mem, L"[!] Ping >150ms ha 10s: considere alternar turnos (Pass-the-beat)", -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        RECT xr = { W - 30, y + 3, W - 12, y + 21 };
        ov_draw_box_btn(mem, xr, L"x", 0, 5, 0);
        y += 30;
    }

    if (g_hudTab == 0) {
        // ---- TAB 0: PRESENCA + U13 PERSONALIZACAO DO MOUSE ----
        SelectObject(mem, boldFont);
        SetTextColor(mem, FLIM_CLR_FG);
        RECT hdr = { 10, y, W - 10, y + 18 };
        wchar_t title[96];
        if (netState == 2 /* NET_ON */ && pingMs >= 0) swprintf_s(title, 96, L":: PARTICIPANTES ONLINE (ping %ldms)", pingMs);
        else if (netState == 2) wcscpy_s(title, 96, L":: PARTICIPANTES ONLINE");
        else wcscpy_s(title, 96, L":: OFFLINE (conecte ou hosteie uma sala)");
        DrawTextW(mem, title, -1, &hdr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        y += 22;

        SelectObject(mem, smallFont);
        int shown = 0;
        if (netState == 2 && peersJson && peersJson[0]) {
            const char *p = strstr(peersJson, "\"name\":\"");
            while (p && shown < 6) {
                char nm[64]; wchar_t rawW[64], row[96];
                const char *q = strchr(p + 8, '"');
                if (!q) break;
                size_t len = (size_t)(q - (p + 8));
                if (len >= sizeof(nm)) len = sizeof(nm) - 1;
                memcpy(nm, p + 8, len); nm[len] = 0;
                const char *rl = strstr(q, "\"role\":\"");
                int isL = rl && strncmp(rl + 8, "leader", 6) == 0 && (!strstr(q, "\"name\":\"") || rl < strstr(q, "\"name\":\""));
                MultiByteToWideChar(CP_UTF8, 0, nm, -1, rawW, 64);
                swprintf_s(row, 96, isL ? L"  [*] %s  (host)" : L"  [.] %s  (membro)", rawW);
                SetTextColor(mem, isL ? FLIM_CLR_FG : FLIM_CLR_MUTED);
                RECT rr = { 10, y, W - 10, y + 16 };
                DrawTextW(mem, row, -1, &rr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                y += 17; shown++;
                p = strstr(q, "\"name\":\"");
            }
        }
        if (!shown) {
            SetTextColor(mem, FLIM_CLR_MUTED);
            RECT rr = { 10, y, W - 10, y + 16 };
            DrawTextW(mem, L"  (nenhum participante conectado)", -1, &rr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            y += 20;
        }

        // U13 Cursor Customization section
        y += 8;
        SelectObject(mem, boldFont);
        SetTextColor(mem, FLIM_CLR_FG);
        RECT ch = { 10, y, W - 10, y + 18 };
        DrawTextW(mem, L":: CURSOR REMOTO (U13 - local, zero lag)", -1, &ch, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        y += 22;

        SelectObject(mem, smallFont);
        SetTextColor(mem, FLIM_CLR_MUTED);
        RECT l1 = { 10, y, 90, y + 20 };
        DrawTextW(mem, L"Forma:", -1, &l1, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        for (int i = 0; i < 4; i++) {
            RECT br = { 92 + i * 74, y, 92 + i * 74 + 68, y + 20 };
            ov_draw_box_btn(mem, br, U13_SHAPES[i], g_curShape == i, 2, i);
        }
        y += 26;

        SetTextColor(mem, FLIM_CLR_MUTED);
        RECT l2 = { 10, y, 90, y + 20 };
        DrawTextW(mem, L"Cor:", -1, &l2, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        for (int i = 0; i < 7; i++) {
            RECT br = { 92 + i * 54, y, 92 + i * 54 + 50, y + 20 };
            ov_draw_box_btn(mem, br, U13_COLORS[i], g_curColorIdx == i, 3, i);
        }
        y += 26;

        SetTextColor(mem, FLIM_CLR_MUTED);
        RECT l3 = { 10, y, 90, y + 20 };
        DrawTextW(mem, L"Texto:", -1, &l3, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        for (int i = 0; i < 4; i++) {
            RECT br = { 92 + i * 74, y, 92 + i * 74 + 68, y + 20 };
            ov_draw_box_btn(mem, br, U13_TCOLORS[i], g_curTextIdx == i, 4, i);
        }
        y += 30;
        SetTextColor(mem, FLIM_CLR_MUTED);
        RECT hint = { 10, H - 22, W - 10, H - 6 };
        DrawTextW(mem, L"Atalho: Ctrl+Alt+O alterna o overlay | Arraste pelo ::", -1, &hint, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    } else {
        // Tabs 1..5 ready for Passo 2 server feeds
        SelectObject(mem, boldFont);
        SetTextColor(mem, FLIM_CLR_FG);
        RECT hdr = { 10, y, W - 10, y + 20 };
        wchar_t hbuf[96];
        swprintf_s(hbuf, 96, L":: %s", FLIM_TABS[g_hudTab]);
        DrawTextW(mem, hbuf, -1, &hdr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        y += 28;
        SelectObject(mem, smallFont);
        SetTextColor(mem, FLIM_CLR_MUTED);
        RECT body = { 10, y, W - 10, H - 24 };
        const wchar_t *desc =
            g_hudTab == 1 ? L"Votacao cega (S2) e enquete rapida 30-60s (S15).\nPronto para conectar ao server no Passo 2." :
            g_hudTab == 2 ? L"Comentarios @mention (S6), fila de revisao (S16) e Sticky Notes.\nPronto para conectar ao server no Passo 2." :
            g_hudTab == 3 ? L"Log de decisoes (S5) e checklist de aprovacao por track (U11).\nPronto para conectar ao server no Passo 2." :
            g_hudTab == 4 ? L"Split-sheet / contagem de contribuicoes por autor e export CSV (S7).\nPronto para conectar ao server no Passo 2." :
                            L"Resumo de fim de sessao em Markdown (S8) e catch-up digest (S9).\nPronto para conectar ao server no Passo 2.";
        DrawTextW(mem, desc, -1, &body, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
    }
}
