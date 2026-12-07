// Shared native Dark Monochrome styling for Win32 dialogs (launcher + engine).
#pragma once
#include <windows.h>
#include <dwmapi.h>
#include <uxtheme.h>
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "uxtheme.lib")

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

#define FLIM_CLR_BG       RGB(0x11, 0x12, 0x14)
#define FLIM_CLR_SURFACE  RGB(0x1B, 0x1D, 0x21)
#define FLIM_CLR_HOVER    RGB(0x28, 0x2B, 0x31)
#define FLIM_CLR_PRESS    RGB(0x0B, 0x0C, 0x0E)
#define FLIM_CLR_BORDER   RGB(0x38, 0x3C, 0x44)
#define FLIM_CLR_BORDERHI RGB(0x6E, 0x74, 0x80)
#define FLIM_CLR_FG       RGB(0xF0, 0xF2, 0xF5)
#define FLIM_CLR_MUTED    RGB(0x8C, 0x92, 0x9C)

static HBRUSH g_flimDarkBg = NULL;
static HBRUSH g_flimDarkEdit = NULL;

static BOOL CALLBACK flim_dark_child_cb(HWND c, LPARAM lp) {
    wchar_t cls[32];
    (void)lp;
    if (GetClassNameW(c, cls, 32) && _wcsicmp(cls, L"Button") == 0) {
        LONG st = GetWindowLongW(c, GWL_STYLE) & BS_TYPEMASK;
        if (st == BS_AUTOCHECKBOX || st == BS_CHECKBOX || st == BS_AUTORADIOBUTTON || st == BS_RADIOBUTTON) {
            SetWindowTheme(c, L"", L""); // allow WM_CTLCOLORSTATIC/BTN light text on dark bg
        }
    }
    return TRUE;
}

static void flim_dark_init(HWND dlg) {
    BOOL dark = TRUE;
    DwmSetWindowAttribute(dlg, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    if (!g_flimDarkBg)   g_flimDarkBg   = CreateSolidBrush(FLIM_CLR_BG);
    if (!g_flimDarkEdit) g_flimDarkEdit = CreateSolidBrush(FLIM_CLR_SURFACE);
    EnumChildWindows(dlg, flim_dark_child_cb, 0);
}

static INT_PTR flim_dark_ctlcolor(UINT m, WPARAM wp) {
    HDC dc = (HDC)wp;
    if (m == WM_CTLCOLORDLG || m == WM_CTLCOLORSTATIC || m == WM_CTLCOLORBTN) {
        SetTextColor(dc, FLIM_CLR_FG);
        SetBkColor(dc, FLIM_CLR_BG);
        return (INT_PTR)(g_flimDarkBg ? g_flimDarkBg : GetStockObject(BLACK_BRUSH));
    }
    if (m == WM_CTLCOLOREDIT || m == WM_CTLCOLORLISTBOX) {
        SetTextColor(dc, FLIM_CLR_FG);
        SetBkColor(dc, FLIM_CLR_SURFACE);
        return (INT_PTR)(g_flimDarkEdit ? g_flimDarkEdit : GetStockObject(DKGRAY_BRUSH));
    }
    return 0;
}
