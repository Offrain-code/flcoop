// C++ + Dear ImGui (DirectX 11) HUD & 5-tab collaborative overlay for flcoop (ImKit monochrome style):
//   STATUS | CHAT | VOTACAO | HISTORICO | CONFIG
// All modal/window actions are returned as deferred action codes so nothing ever re-enters NewFrame().
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>
#include <d3d11.h>
#include <dxgi.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <cstdint>
#include <atomic>
#include <string>
#include <vector>
#include <mutex>

#include "../third_party/imgui/imgui.h"
#include "../third_party/imgui/imgui_impl_win32.h"
#include "../third_party/imgui/imgui_impl_dx11.h"
#include "flim_imgui.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "shell32.lib")

#ifndef FLIM_NAME_MAX
#define FLIM_NAME_MAX 24
#endif

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// ---------------- DirectX 11 & Font state ----------------
static HWND                    g_hwnd       = nullptr;
static ID3D11Device           *g_d3dDev     = nullptr;
static ID3D11DeviceContext    *g_d3dCtx     = nullptr;
static IDXGISwapChain         *g_swap       = nullptr;
static ID3D11RenderTargetView *g_rtv        = nullptr;
static ImFont                 *g_fontReg    = nullptr;
static ImFont                 *g_fontBold   = nullptr;
static ImFont                 *g_fontLg     = nullptr;
static int                     g_initOk     = 0;
static int                     g_inRender   = 0;
static int                     g_curW       = 0;
static int                     g_curH       = 0;
static bool                    g_deviceLost = false;

// Header interactive button rects (for whole-bar HTCAPTION drag excluding buttons)
static const int MAX_HDR_BTNS = 8;
static RECT      g_hdrBtnRects[MAX_HDR_BTNS];
static int       g_hdrBtnCount = 0;
static int       g_hdrHeight   = 40;

// ---------------- Coop state (parsed from server coop_state) ----------------
struct OvPoll {
    int id = 0;
    std::string question;
    std::vector<std::string> options;
    bool blind = false;
    std::string by;
    std::string byId;
    int closesInSec = 0;
    ULONGLONG receivedAt = 0;
    bool closed = false;
    int votedCount = 0;
    std::vector<int> counts;
    int myVote = -1;
};

struct OvChatMsg {
    int id = 0;
    std::string fromId;
    std::string by;
    std::string color;
    std::string text;
    std::string time;
};

struct OvHistoryItem {
    int id = 0;
    std::string by;
    std::string color;
    std::string text;
    std::string time;
};

struct OvZone {
    int id = 0;
    std::string ownerId;
    std::string ownerName;
    std::string ownerColor;
    std::string scope; // "pl_range" | "pl_rect" | "pat"
    int arr = 0;
    int pat = 0;
    int barStart = 0;
    int barEnd = 0;
    int trackStart = 1;
    int trackEnd = 1;
    bool idle = false;
};

struct OvMissingVst {
    std::string userId;
    std::string by;
    std::vector<std::string> plugins;
};

struct OvStickyNote {
    int id = 0;
    std::string fromId;
    std::string by;
    std::string color;
    std::string w;
    int p = 0;
    int x = 0;
    int y = 0;
    std::string text;
    std::string time;
};

struct OvInvite {
    std::string code;
    bool oneTime = true;
    int leftSec = 0;
    ULONGLONG receivedAt = 0;
};

struct OvCheckpoint {
    int id = 0;
    std::string version;
    std::string label;
    std::string by;
    std::string time;
    std::string summary;
};

struct OvTodoItem {
    int id = 0;
    std::string text;
    bool done = false;
    std::string by;
    std::string doneBy;
    std::string time;
};

struct OvState {
    std::vector<OvPoll>        polls;
    std::vector<OvChatMsg>     chat;
    std::vector<OvHistoryItem> history;
    std::vector<OvZone>        zones;
    std::vector<OvMissingVst>  missingVsts;
    std::vector<OvStickyNote>  notes;
    std::vector<OvInvite>      invites;
    std::vector<OvCheckpoint>  checkpoints;
    std::vector<OvTodoItem>    todos;
    bool syncPlay = false;
    std::string catchup;
    int totalOps = 0;
    std::string notice;
    bool noticeErr = false;
    ULONGLONG noticeUntil = 0;
};

struct PeerRow { std::string id, name, role, color; };

static std::mutex            g_ovMtx;
static OvState               g_ov;
static std::atomic<uint64_t> g_ovGen{ 1 };

// UI-thread cached snapshots (eliminates per-frame deep-copy and JSON re-parsing)
static OvState               g_ovCache;
static uint64_t              g_ovCacheGen = 0;
static std::string           g_peersCacheRaw;
static std::vector<PeerRow>  g_peersCache;

// UI-local widget state (UI thread only)
static int  g_activeTab         = 0; // 0=STATUS, 1=CHAT, 2=VOTACAO, 3=HISTORICO, 4=CONFIG

static char g_chatInput[240]    = "";
static char g_cpLabelInput[64]  = "";
static char g_todoInput[128]    = "";

// Phase 5: Unified Option 1 modal/popup state
static std::mutex  g_popMtx;
static int         g_popKind    = FLIM_POP_NONE;
static int         g_popTab     = 0; // 0 = Entrar na Sala, 1 = Criar Sala
static std::string g_popTitle;
static std::string g_popBody;
static std::string g_popExtra1;
static int         g_popId1     = 0;
static char        g_popConnUrl[512]   = "";
static char        g_popConnPw[128]    = "";
static char        g_popHostUrl[512]   = "";
static char        g_popHostPw[128]    = "";
static char        g_popHostOwner[128] = "";
static char        g_popName[64]       = "";
static bool        g_popLocalHost      = true;
static bool        g_popShowOwner      = false;
static char        g_popCmdSearch[96]  = "";
static bool        g_popFocusInput     = false;
static bool        g_popShowColorWheel = false;
static std::string g_popErrMsg;
static std::string g_popCopiedMsg;
static ULONGLONG   g_popCopiedUntil    = 0;
static int  g_lastChatCount     = 0;
static bool g_chatScrollBottom  = false;
static bool g_chatRefocus       = false;

static bool g_showNewPollForm   = false;
static char g_pollQuestion[128] = "";
static char g_pollOpts[4][48]   = { "Sim", "Nao", "", "" };
static int  g_pollOptCount      = 2;
static bool g_pollBlind         = true;
static int  g_pollDurIdx        = 1; // 0=30s, 1=45s, 2=60s, 3=Manual
static const int g_pollDurs[4]  = { 30, 45, 60, 0 };

// STATUS 2-step confirmation for Passar host / Remover
static std::string g_confirmAction;
static std::string g_confirmTargetId;
static ULONGLONG   g_confirmUntil = 0;

// CONFIG profile & hotkey state
static char  g_profName[FLIM_NAME_MAX * 4 + 1] = "";
static bool  g_profLoaded       = false;
static float g_profCol[3]       = { 0.24f, 0.78f, 1.0f };
static std::string g_profSavedMsg;
static bool        g_profSavedErr   = false;
static ULONGLONG   g_profSavedUntil = 0;

// Hotkey remapping capture in CONFIG tab (-1 = none, 0=HUD, 1=Chat, 2=Claim, 3=Note)
static int         g_hkCapturing    = -1;
static std::string g_hkSavedMsg;
static bool        g_hkSavedErr     = false;
static ULONGLONG   g_hkSavedUntil   = 0;
static std::string g_invCopiedMsg;
static ULONGLONG   g_invCopiedUntil = 0;

// ---------------- Helpers ----------------
static COLORREF parse_hex_colorref(const std::string &hex, COLORREF fallback) {
    const char *s = hex.c_str();
    if (*s == '#') s++;
    if (strlen(s) != 6) return fallback;
    char *end = nullptr;
    unsigned long v = strtoul(s, &end, 16);
    if (!end || *end != 0) return fallback;
    return RGB((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF);
}

static ImVec4 parse_hex_color(const std::string &hex, ImVec4 fallback) {
    const char *s = hex.c_str();
    if (*s == '#') s++;
    if (strlen(s) != 6) return fallback;
    char *end = nullptr;
    unsigned long v = strtoul(s, &end, 16);
    if (!end || *end != 0) return fallback;
    return ImVec4(((v >> 16) & 0xFF) / 255.0f, ((v >> 8) & 0xFF) / 255.0f, (v & 0xFF) / 255.0f, 1.0f);
}

static void make_initials(const std::string &name, char out[3]) {
    out[0] = '?'; out[1] = 0; out[2] = 0;
    int n = 0;
    for (size_t i = 0; i < name.size() && n < 2; i++) {
        unsigned char c = (unsigned char)name[i];
        if (isalnum(c)) out[n++] = (char)toupper(c);
    }
    if (n > 0) out[n] = 0;
}

static void draw_avatar_circle(const std::string &name, ImVec4 col, float radius) {
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImVec2 center(p.x + radius, p.y + radius);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec4 fill(col.x * 0.28f + 0.14f, col.y * 0.28f + 0.14f, col.z * 0.28f + 0.14f, 1.0f);
    dl->AddCircleFilled(center, radius, ImGui::ColorConvertFloat4ToU32(fill), 24);
    dl->AddCircle(center, radius, ImGui::ColorConvertFloat4ToU32(ImVec4(col.x, col.y, col.z, 0.70f)), 24, 1.2f);
    char ini[3];
    make_initials(name, ini);
    ImVec2 ts = ImGui::CalcTextSize(ini);
    dl->AddText(ImVec2(center.x - ts.x * 0.5f, center.y - ts.y * 0.5f),
                IM_COL32(236, 236, 240, 255), ini);
    ImGui::Dummy(ImVec2(radius * 2.0f, radius * 2.0f));
}

static void record_hdr_btn() {
    if (g_hdrBtnCount >= MAX_HDR_BTNS) return;
    ImVec2 mn = ImGui::GetItemRectMin();
    ImVec2 mx = ImGui::GetItemRectMax();
    RECT r;
    r.left   = (LONG)mn.x - 2;
    r.top    = (LONG)mn.y - 2;
    r.right  = (LONG)mx.x + 2;
    r.bottom = (LONG)mx.y + 2;
    g_hdrBtnRects[g_hdrBtnCount++] = r;
}

static ImVec4 get_my_color_vec() {
    return ImVec4(g_profCol[0], g_profCol[1], g_profCol[2], 1.0f);
}

static ImVec4 get_accent_color(const FlimImGuiCtx *ctx, const std::vector<PeerRow> &peers) {
    if (ctx && ctx->netState == 2) {
        for (const auto &pr : peers) {
            if (pr.role == "leader" && !pr.color.empty()) {
                return parse_hex_color(pr.color, get_my_color_vec());
            }
        }
    }
    return get_my_color_vec();
}

static ImVec4 contrast_text_for(ImVec4 bg) {
    float lum = 0.299f * bg.x + 0.587f * bg.y + 0.114f * bg.z;
    return lum > 0.56f ? ImVec4(0.067f, 0.086f, 0.110f, 1.0f) : ImVec4(0.961f, 0.969f, 0.980f, 1.0f);
}

static ImVec4 scale_col(ImVec4 c, float mul, float a = -1.0f) {
    float r = c.x * mul; if (r > 1.0f) r = 1.0f;
    float g = c.y * mul; if (g > 1.0f) g = 1.0f;
    float b = c.z * mul; if (b > 1.0f) b = 1.0f;
    return ImVec4(r, g, b, a >= 0.0f ? a : c.w);
}

static void draw_dot(ImVec4 col, float radius = 4.0f, float rowH = 18.0f) {
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddCircleFilled(
        ImVec2(p.x + radius + 1.0f, p.y + rowH * 0.5f), radius,
        ImGui::ColorConvertFloat4ToU32(col), 20);
    ImGui::Dummy(ImVec2(radius * 2.0f + 2.0f, rowH));
}

static void draw_section_label(const char *title) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.565f, 0.612f, 0.675f, 1.0f)); // #909CAC
    if (g_fontBold) ImGui::PushFont(g_fontBold);
    ImGui::TextUnformatted(title);
    if (g_fontBold) ImGui::PopFont();
    ImGui::PopStyleColor();
}

static void draw_inline_tag(const char *text, ImVec4 bg, ImVec4 txtCol) {
    ImVec2 ts = ImGui::CalcTextSize(text);
    ImVec2 p = ImGui::GetCursorScreenPos();
    float padX = 6.0f, h = 18.0f;
    float w = ts.x + padX * 2.0f;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), ImGui::ColorConvertFloat4ToU32(bg), 4.0f);
    dl->AddRect(p, ImVec2(p.x + w, p.y + h), IM_COL32(70, 82, 96, 180), 4.0f, 0, 1.0f);
    dl->AddText(ImVec2(p.x + padX, p.y + (h - ts.y) * 0.5f - 0.5f), ImGui::ColorConvertFloat4ToU32(txtCol), text);
    ImGui::Dummy(ImVec2(w, h));
}

static void draw_status_pill(const char *text, ImVec4 dotCol, float height = 26.0f) {
    ImVec2 ts = ImGui::CalcTextSize(text);
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = 12.0f + 10.0f + 6.0f + ts.x + 12.0f;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec4 bg(dotCol.x * 0.18f + 0.08f, dotCol.y * 0.18f + 0.09f, dotCol.z * 0.18f + 0.11f, 1.0f);
    ImVec4 bdr(dotCol.x, dotCol.y, dotCol.z, 0.45f);
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + height), ImGui::ColorConvertFloat4ToU32(bg), height * 0.5f);
    dl->AddRect(p, ImVec2(p.x + w, p.y + height), ImGui::ColorConvertFloat4ToU32(bdr), height * 0.5f, 0, 1.0f);
    dl->AddCircleFilled(ImVec2(p.x + 14.0f, p.y + height * 0.5f), 4.0f, ImGui::ColorConvertFloat4ToU32(dotCol), 18);
    dl->AddText(ImVec2(p.x + 24.0f, p.y + (height - ts.y) * 0.5f - 0.5f),
                ImGui::ColorConvertFloat4ToU32(ImVec4(dotCol.x * 0.55f + 0.45f, dotCol.y * 0.55f + 0.45f, dotCol.z * 0.55f + 0.45f, 1.0f)),
                text);
    ImGui::Dummy(ImVec2(w, height));
}

static bool draw_cta_button(const char *label, ImVec4 accent, ImVec2 size = ImVec2(0, 32.0f)) {
    ImVec4 txtCol = contrast_text_for(accent);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 7.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(14.0f, 6.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_Button,        accent);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, scale_col(accent, 1.12f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,  scale_col(accent, 0.88f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text,          txtCol);
    if (g_fontBold) ImGui::PushFont(g_fontBold);
    bool clicked = ImGui::Button(label, size);
    if (g_fontBold) ImGui::PopFont();
    ImGui::PopStyleColor(4);
    ImGui::PopStyleVar(3);
    return clicked;
}

static bool draw_sec_button(const char *label, ImVec2 size = ImVec2(0, 26.0f), bool active = false,
                            ImVec4 accent = ImVec4(0.239f, 0.784f, 1.0f, 1.0f)) {
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 4.0f));
    if (active) {
        ImVec4 tint(accent.x * 0.22f + 0.12f, accent.y * 0.22f + 0.14f, accent.z * 0.22f + 0.16f, 1.0f);
        ImGui::PushStyleColor(ImGuiCol_Button,        tint);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, scale_col(tint, 1.15f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive,  scale_col(tint, 0.90f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text,          ImVec4(0.95f, 0.96f, 0.98f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border,        ImVec4(accent.x, accent.y, accent.z, 0.85f));
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.149f, 0.176f, 0.208f, 1.0f)); // #262D35
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.188f, 0.224f, 0.267f, 1.0f)); // #303944
        ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(0.118f, 0.141f, 0.169f, 1.0f)); // #1E242B
        ImGui::PushStyleColor(ImGuiCol_Text,          ImVec4(0.902f, 0.922f, 0.945f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border,        ImVec4(0.231f, 0.267f, 0.314f, 1.0f)); // #3B4450
    }
    bool clicked = ImGui::Button(label, size);
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar(2);
    return clicked;
}

static bool draw_amber_button(const char *label, ImVec2 size = ImVec2(0, 28.0f)) {
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f, 4.0f));
    ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.180f, 0.153f, 0.110f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.240f, 0.200f, 0.135f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(0.150f, 0.125f, 0.090f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text,          ImVec4(0.960f, 0.780f, 0.390f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Border,        ImVec4(0.820f, 0.600f, 0.220f, 0.85f));
    bool clicked = ImGui::Button(label, size);
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar(2);
    return clicked;
}

static bool draw_danger_button(const char *label, ImVec2 size = ImVec2(0, 26.0f)) {
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 4.0f));
    ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.45f, 0.15f, 0.16f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.58f, 0.19f, 0.20f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(0.38f, 0.12f, 0.13f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text,          ImVec4(0.98f, 0.94f, 0.94f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Border,        ImVec4(0.82f, 0.32f, 0.32f, 0.85f));
    bool clicked = ImGui::Button(label, size);
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar(2);
    return clicked;
}

static bool draw_toggle_switch(const char *id, bool *v, ImVec4 accent) {
    float h = 20.0f;
    float w = 36.0f;
    float r = h * 0.5f;
    ImVec2 p = ImGui::GetCursorScreenPos();
    bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
    if (clicked) *v = !(*v);
    bool hov = ImGui::IsItemHovered();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec4 trackCol = *v ? (hov ? scale_col(accent, 1.10f, 1.0f) : accent)
                         : (hov ? ImVec4(0.25f, 0.29f, 0.35f, 1.0f) : ImVec4(0.20f, 0.24f, 0.29f, 1.0f));
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), ImGui::ColorConvertFloat4ToU32(trackCol), r);
    if (!(*v)) dl->AddRect(p, ImVec2(p.x + w, p.y + h), IM_COL32(72, 82, 95, 220), r, 0, 1.0f);
    float cx = *v ? (p.x + w - r) : (p.x + r);
    dl->AddCircleFilled(ImVec2(cx, p.y + r), r - 2.5f, IM_COL32(246, 248, 252, 255), 20);
    return clicked;
}

static bool draw_underline_tabs(const char *const *names, int count, int &activeIdx, ImVec4 accent, bool equalWidth = false) {
    bool changed = false;
    float totalW = ImGui::GetContentRegionAvail().x;
    float tabH = 30.0f;
    ImVec2 startP = ImGui::GetCursorScreenPos();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float colW = totalW / (float)count;

    for (int i = 0; i < count; i++) {
        if (i > 0) ImGui::SameLine(0, 0);
        ImVec2 p = ImGui::GetCursorScreenPos();
        float w = equalWidth ? colW : (ImGui::CalcTextSize(names[i]).x + 22.0f);
        if (equalWidth && i == count - 1) w = (startP.x + totalW) - p.x;
        ImGui::PushID(i + 4100);
        bool clicked = ImGui::InvisibleButton("##utab", ImVec2(w, tabH));
        bool hov = ImGui::IsItemHovered();
        bool act = (activeIdx == i);
        if (clicked && !act) { activeIdx = i; changed = true; }

        if (act && g_fontBold) ImGui::PushFont(g_fontBold);
        ImVec2 ts = ImGui::CalcTextSize(names[i]);
        ImVec4 tc = act ? accent : (hov ? ImVec4(0.88f, 0.91f, 0.94f, 1.0f) : ImVec4(0.58f, 0.63f, 0.70f, 1.0f));
        dl->AddText(ImVec2(p.x + (w - ts.x) * 0.5f, p.y + (tabH - ts.y) * 0.5f - 2.0f),
                    ImGui::ColorConvertFloat4ToU32(tc), names[i]);
        if (act && g_fontBold) ImGui::PopFont();

        if (act) {
            dl->AddRectFilled(ImVec2(p.x + 2.0f, p.y + tabH - 2.5f),
                              ImVec2(p.x + w - 2.0f, p.y + tabH),
                              ImGui::ColorConvertFloat4ToU32(accent), 1.0f);
        }
        ImGui::PopID();
    }
    dl->AddLine(ImVec2(startP.x, startP.y + tabH), ImVec2(startP.x + totalW, startP.y + tabH),
                IM_COL32(48, 56, 67, 255), 1.0f);
    return changed;
}

// ---------------- Minimal safe JSON scanner ----------------
static void skip_ws(const char *&p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
}

static void append_utf8_cp(std::string &out, unsigned cp) {
    if (cp < 0x80) {
        out.push_back((char)cp);
    } else if (cp < 0x800) {
        out.push_back((char)(0xC0 | (cp >> 6)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back((char)(0xE0 | (cp >> 12)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back((char)(0xF0 | (cp >> 18)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
}

static bool parse_hex4(const char *s, unsigned &out) {
    if (!s[0] || !s[1] || !s[2] || !s[3]) return false;
    for (int i = 0; i < 4; i++) {
        if (!isxdigit((unsigned char)s[i])) return false;
    }
    char hx[5] = { s[0], s[1], s[2], s[3], 0 };
    out = (unsigned)strtoul(hx, nullptr, 16);
    return true;
}

static bool parse_jstr(const char *&p, std::string &out) {
    skip_ws(p);
    if (*p != '"') return false;
    p++;
    out.clear();
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
                case '"':  out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/'); break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u': {
                    unsigned cp = 0;
                    if (parse_hex4(p + 1, cp)) {
                        p += 4;
                        // Decode UTF-16 surrogate pair (\uD800..\uDBFF followed by \uDC00..\uDFFF)
                        if (cp >= 0xD800 && cp <= 0xDBFF && p[1] == '\\' && p[2] == 'u') {
                            unsigned lo = 0;
                            if (parse_hex4(p + 3, lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                                cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                                p += 6;
                            }
                        }
                        append_utf8_cp(out, cp);
                    }
                    break;
                }
                default: out.push_back(*p); break;
            }
            p++;
        } else {
            out.push_back(*p++);
        }
    }
    if (*p == '"') p++;
    return true;
}

static bool parse_jint(const char *&p, int &out) {
    skip_ws(p);
    char *end = nullptr;
    long v = strtol(p, &end, 10);
    if (end == p) return false;
    out = (int)v;
    p = end;
    return true;
}

static bool parse_jbool(const char *&p, bool &out) {
    skip_ws(p);
    if (strncmp(p, "true", 4) == 0) { out = true; p += 4; return true; }
    if (strncmp(p, "false", 5) == 0) { out = false; p += 5; return true; }
    return false;
}

static void skip_jval(const char *&p);
static void skip_jobj(const char *&p) {
    skip_ws(p);
    if (*p != '{') return;
    p++;
    while (*p) {
        skip_ws(p);
        if (*p == '}') { p++; return; }
        std::string k;
        if (!parse_jstr(p, k)) break;
        skip_ws(p);
        if (*p == ':') p++;
        skip_jval(p);
        skip_ws(p);
        if (*p == ',') p++;
    }
}

static void skip_jarr(const char *&p) {
    skip_ws(p);
    if (*p != '[') return;
    p++;
    while (*p) {
        skip_ws(p);
        if (*p == ']') { p++; return; }
        skip_jval(p);
        skip_ws(p);
        if (*p == ',') p++;
    }
}

static void skip_jval(const char *&p) {
    skip_ws(p);
    if (*p == '"') { std::string s; parse_jstr(p, s); }
    else if (*p == '{') skip_jobj(p);
    else if (*p == '[') skip_jarr(p);
    else {
        while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\r' && *p != '\n' && *p != '\t') p++;
    }
}

static std::string json_escape(const char *s) {
    std::string r;
    if (!s) return r;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"') r += "\\\"";
        else if (*p == '\\') r += "\\\\";
        else if (*p == '\n') r += "\\n";
        else if (*p == '\r') r += "\\r";
        else if (*p == '\t') r += "\\t";
        else if (*p >= 0x20) r.push_back((char)*p);
    }
    return r;
}

// ---------------- Export file + clipboard helper ----------------
static void copy_utf8_to_clipboard(const std::string &utf8) {
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return;
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, (size_t)wlen * sizeof(wchar_t));
    if (!hg) return;
    wchar_t *dst = (wchar_t *)GlobalLock(hg);
    if (dst) {
        MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, dst, wlen);
        GlobalUnlock(hg);
        if (OpenClipboard(nullptr)) {
            EmptyClipboard();
            SetClipboardData(CF_UNICODETEXT, hg);
            CloseClipboard();
            return;
        }
    }
    GlobalFree(hg);
}

static std::string read_utf8_from_clipboard(void) {
    std::string out;
    if (!OpenClipboard(nullptr)) return out;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (h) {
        const wchar_t *w = (const wchar_t *)GlobalLock(h);
        if (w) {
            int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
            if (n > 1) {
                out.resize((size_t)(n - 1));
                WideCharToMultiByte(CP_UTF8, 0, w, -1, &out[0], n, nullptr, nullptr);
            }
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    while (!out.empty() && (out.back() == '\r' || out.back() == '\n' || out.back() == ' ' || out.back() == '\t')) out.pop_back();
    size_t s = 0;
    while (s < out.size() && (out[s] == '\r' || out[s] == '\n' || out[s] == ' ' || out[s] == '\t')) s++;
    if (s > 0) out.erase(0, s);
    return out;
}

static std::string save_export_file(const std::string &filename, const std::string &content, bool &wroteOk) {
    wroteOk = false;
    copy_utf8_to_clipboard(content);

    wchar_t appData[MAX_PATH] = {0};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appData))) return "";
    std::wstring dir = std::wstring(appData) + L"\\flcoop";
    CreateDirectoryW(dir.c_str(), nullptr);
    dir += L"\\exports";
    CreateDirectoryW(dir.c_str(), nullptr);

    std::string safeName;
    for (char c : filename) {
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
            safeName.push_back('_');
        else safeName.push_back(c);
    }
    if (safeName.empty()) safeName = "flcoop-historico.md";

    int wlen = MultiByteToWideChar(CP_UTF8, 0, safeName.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return safeName;
    std::wstring wname((size_t)wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, safeName.c_str(), -1, &wname[0], wlen);
    if (!wname.empty() && wname.back() == 0) wname.pop_back();

    std::wstring full = dir + L"\\" + wname;
    HANDLE hf = CreateFileW(full.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        if (WriteFile(hf, content.data(), (DWORD)content.size(), &wr, nullptr) && wr == (DWORD)content.size()) {
            wroteOk = true;
        }
        CloseHandle(hf);
    }
    return safeName;
}

// ---------------- DX11 helpers ----------------
static void create_rtv() {
    if (!g_swap || !g_d3dDev) return;
    ID3D11Texture2D *bb = nullptr;
    if (SUCCEEDED(g_swap->GetBuffer(0, IID_PPV_ARGS(&bb))) && bb) {
        g_d3dDev->CreateRenderTargetView(bb, nullptr, &g_rtv);
        bb->Release();
    }
}

static void cleanup_rtv() {
    if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; }
}

static int create_dx11_device(HWND hwnd, int w, int h) {
    if (!hwnd) return 0;
    if (w < 16) w = 420;
    if (h < 16) h = 38;

    DXGI_SWAP_CHAIN_DESC sd;
    ZeroMemory(&sd, sizeof(sd));
    sd.BufferCount = 2;
    sd.BufferDesc.Width = (UINT)w;
    sd.BufferDesc.Height = (UINT)h;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL fl;
    const D3D_FEATURE_LEVEL levels[2] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2,
        D3D11_SDK_VERSION, &sd, &g_swap, &g_d3dDev, &fl, &g_d3dCtx);
    if (FAILED(hr)) {
        hr = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2,
            D3D11_SDK_VERSION, &sd, &g_swap, &g_d3dDev, &fl, &g_d3dCtx);
        if (FAILED(hr)) return 0;
    }

    create_rtv();
    return g_rtv ? 1 : 0;
}

static void release_dx11_device() {
    cleanup_rtv();
    if (g_swap)   { g_swap->Release();   g_swap   = nullptr; }
    if (g_d3dCtx) { g_d3dCtx->Release(); g_d3dCtx = nullptr; }
    if (g_d3dDev) { g_d3dDev->Release(); g_d3dDev = nullptr; }
}

static int recreate_dx11_device() {
    if (!g_initOk || !g_hwnd) return 0;
    if (ImGui::GetCurrentContext() && ImGui::GetIO().BackendRendererUserData)
        ImGui_ImplDX11_Shutdown();
    release_dx11_device();
    RECT rc;
    int w = g_curW, h = g_curH;
    if (GetClientRect(g_hwnd, &rc) && rc.right > 0 && rc.bottom > 0) {
        w = rc.right;
        h = rc.bottom;
    }
    if (!create_dx11_device(g_hwnd, w, h)) return 0;
    g_curW = w;
    g_curH = h;
    ImGui_ImplDX11_Init(g_d3dDev, g_d3dCtx);
    g_deviceLost = false;
    return 1;
}

static void apply_flim_imkit_theme() {
    ImGuiStyle &s = ImGui::GetStyle();
    s.WindowPadding     = ImVec2(14, 10);
    s.FramePadding      = ImVec2(10, 5);
    s.ItemSpacing       = ImVec2(8, 7);
    s.ItemInnerSpacing  = ImVec2(6, 5);
    s.ButtonTextAlign   = ImVec2(0.5f, 0.5f);
    s.ScrollbarSize     = 7.0f;
    s.WindowRounding    = 0.0f;
    s.ChildRounding     = 8.0f;
    s.FrameRounding     = 6.0f;
    s.PopupRounding     = 8.0f;
    s.ScrollbarRounding = 6.0f;
    s.GrabRounding      = 6.0f;
    s.TabRounding       = 6.0f;
    s.WindowBorderSize  = 1.0f;
    s.ChildBorderSize   = 1.0f;
    s.FrameBorderSize   = 1.0f;

    // Option 1 — Solido Nativo (FL Studio 2025): #1C2127 bg, #232A32 cards, #262D35 fields, #343D48 1px border
    ImVec4 *c = s.Colors;
    c[ImGuiCol_Text]                 = ImVec4(0.941f, 0.949f, 0.961f, 1.00f); // #F0F2F5
    c[ImGuiCol_TextDisabled]         = ImVec4(0.580f, 0.627f, 0.690f, 1.00f); // #94A0B0
    c[ImGuiCol_WindowBg]             = ImVec4(0.110f, 0.129f, 0.153f, 1.00f); // #1C2127
    c[ImGuiCol_ChildBg]              = ImVec4(0.137f, 0.165f, 0.196f, 1.00f); // #232A32
    c[ImGuiCol_PopupBg]              = ImVec4(0.110f, 0.129f, 0.153f, 1.00f); // #1C2127
    c[ImGuiCol_Border]               = ImVec4(0.208f, 0.243f, 0.286f, 1.00f); // #353E49
    c[ImGuiCol_BorderShadow]         = ImVec4(0.000f, 0.000f, 0.000f, 0.00f);
    c[ImGuiCol_FrameBg]              = ImVec4(0.149f, 0.176f, 0.208f, 1.00f); // #262D35
    c[ImGuiCol_FrameBgHovered]       = ImVec4(0.184f, 0.220f, 0.259f, 1.00f); // #2F3842
    c[ImGuiCol_FrameBgActive]        = ImVec4(0.212f, 0.255f, 0.302f, 1.00f);
    c[ImGuiCol_Button]               = ImVec4(0.149f, 0.176f, 0.208f, 1.00f); // #262D35
    c[ImGuiCol_ButtonHovered]        = ImVec4(0.188f, 0.224f, 0.267f, 1.00f); // #303944
    c[ImGuiCol_ButtonActive]         = ImVec4(0.118f, 0.141f, 0.169f, 1.00f); // #1E242B
    c[ImGuiCol_Header]               = ImVec4(0.184f, 0.220f, 0.259f, 1.00f);
    c[ImGuiCol_HeaderHovered]        = ImVec4(0.220f, 0.263f, 0.314f, 1.00f);
    c[ImGuiCol_HeaderActive]         = ImVec4(0.255f, 0.306f, 0.365f, 1.00f);
    c[ImGuiCol_CheckMark]            = ImVec4(0.239f, 0.784f, 1.000f, 1.00f);
    c[ImGuiCol_SliderGrab]           = ImVec4(0.604f, 0.647f, 0.706f, 1.00f);
    c[ImGuiCol_SliderGrabActive]     = ImVec4(0.941f, 0.949f, 0.961f, 1.00f);
    c[ImGuiCol_Separator]            = ImVec4(0.196f, 0.231f, 0.275f, 1.00f); // #323B46
    c[ImGuiCol_ScrollbarBg]          = ImVec4(0.110f, 0.129f, 0.153f, 0.60f);
    c[ImGuiCol_ScrollbarGrab]        = ImVec4(0.231f, 0.267f, 0.314f, 1.00f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.310f, 0.360f, 0.420f, 1.00f);
    c[ImGuiCol_ScrollbarGrabActive]  = ImVec4(0.400f, 0.460f, 0.530f, 1.00f);
    c[ImGuiCol_PlotHistogram]        = ImVec4(0.239f, 0.784f, 1.000f, 1.00f);
    c[ImGuiCol_ModalWindowDimBg]     = ImVec4(0.055f, 0.067f, 0.082f, 0.72f);
}

// ---------------- C API implementation ----------------
extern "C" int flim_imgui_init(HWND hwnd, int w, int h) {
    if (g_initOk) return 1;
    if (w < 16) w = 420;
    if (h < 16) h = 38;
    g_hwnd = hwnd;

    if (!create_dx11_device(hwnd, w, h)) {
        release_dx11_device();
        g_hwnd = nullptr;
        return 0;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

    // Load clean Windows Segoe UI fonts (regular + bold + large bold) with Latin-1 support
    g_fontReg = g_fontBold = g_fontLg = nullptr;
    if (GetFileAttributesA("C:\\Windows\\Fonts\\segoeui.ttf") != INVALID_FILE_ATTRIBUTES) {
        g_fontReg = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 15.5f, nullptr, io.Fonts->GetGlyphRangesDefault());
    }
    if (GetFileAttributesA("C:\\Windows\\Fonts\\segoeuib.ttf") != INVALID_FILE_ATTRIBUTES) {
        g_fontBold = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeuib.ttf", 15.0f, nullptr, io.Fonts->GetGlyphRangesDefault());
        g_fontLg   = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeuib.ttf", 19.5f, nullptr, io.Fonts->GetGlyphRangesDefault());
    }
    if (!g_fontReg) g_fontReg = io.Fonts->AddFontDefault();

    apply_flim_imkit_theme();

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_d3dDev, g_d3dCtx);

    g_curW = w;
    g_curH = h;
    g_deviceLost = false;
    g_initOk = 1;
    return 1;
}

extern "C" void flim_imgui_shutdown(void) {
    if (!g_initOk) return;
    if (ImGui::GetCurrentContext() && ImGui::GetIO().BackendRendererUserData)
        ImGui_ImplDX11_Shutdown();
    if (ImGui::GetCurrentContext() && ImGui::GetIO().BackendPlatformUserData)
        ImGui_ImplWin32_Shutdown();
    if (ImGui::GetCurrentContext()) ImGui::DestroyContext();
    release_dx11_device();
    g_fontReg = g_fontBold = g_fontLg = nullptr;
    g_hwnd = nullptr;
    g_deviceLost = false;
    g_initOk = 0;
}

extern "C" void flim_imgui_resize(int w, int h) {
    if (!g_initOk || w <= 0 || h <= 0 || g_inRender) return;
    if (g_deviceLost || !g_swap) {
        g_curW = w;
        g_curH = h;
        recreate_dx11_device();
        return;
    }
    if (w == g_curW && h == g_curH) return;
    if (g_d3dCtx) { g_d3dCtx->OMSetRenderTargets(0, nullptr, nullptr); g_d3dCtx->Flush(); }
    cleanup_rtv();
    HRESULT hr = g_swap->ResizeBuffers(0, (UINT)w, (UINT)h, DXGI_FORMAT_UNKNOWN, 0);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        g_curW = w;
        g_curH = h;
        recreate_dx11_device();
        return;
    }
    if (SUCCEEDED(hr)) {
        create_rtv();
        g_curW = w;
        g_curH = h;
    }
}

extern "C" int flim_imgui_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!g_initOk || g_inRender) return 0;
    return ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp) ? 1 : 0;
}

extern "C" int flim_imgui_can_drag_header(int x, int y) {
    if (!g_initOk || flim_imgui_has_popup() || y < 0 || y >= g_hdrHeight) return 0;
    for (int i = 0; i < g_hdrBtnCount; i++) {
        if (x >= g_hdrBtnRects[i].left && x <= g_hdrBtnRects[i].right &&
            y >= g_hdrBtnRects[i].top  && y <= g_hdrBtnRects[i].bottom) {
            return 0;
        }
    }
    return 1;
}

static std::atomic<int> g_resetUiPending{0};

extern "C" void flim_imgui_reset_state(void) {
    {
        std::lock_guard<std::mutex> lk(g_ovMtx);
        g_ov = OvState();
        g_ovGen.fetch_add(1, std::memory_order_release);
    }
    g_resetUiPending.store(1, std::memory_order_release);
}

extern "C" int flim_imgui_get_notes(FlimNoteDraw *out, int maxOut, const char *myId, int isLeader) {
    if (!out || maxOut <= 0) return 0;
    std::lock_guard<std::mutex> lk(g_ovMtx);
    int n = 0;
    for (const auto &nt : g_ov.notes) {
        if (n >= maxOut) break;
        FlimNoteDraw &d = out[n++];
        d.id = nt.id;
        d.pl = (nt.w == "pl") ? 1 : 0;
        d.p = nt.p;
        d.x = nt.x;
        d.y = nt.y;
        d.canDel = (isLeader || (myId && myId[0] && nt.fromId == myId)) ? 1 : 0;
        d.color = parse_hex_colorref(nt.color, RGB(0xF5, 0xD7, 0x6E));
        strncpy_s(d.text, sizeof(d.text), nt.text.c_str(), _TRUNCATE);
        strncpy_s(d.by, sizeof(d.by), nt.by.c_str(), _TRUNCATE);
        strncpy_s(d.time, sizeof(d.time), nt.time.c_str(), _TRUNCATE);
    }
    return n;
}

extern "C" int flim_imgui_get_zones(FlimZoneDraw *out, int maxOut, const char *myId, int isLeader) {
    if (!out || maxOut <= 0) return 0;
    std::lock_guard<std::mutex> lk(g_ovMtx);
    int n = 0;
    for (const auto &zn : g_ov.zones) {
        if (n >= maxOut) break;
        FlimZoneDraw &d = out[n++];
        d.id = zn.id;
        d.scope = (zn.scope == "pat") ? FLIM_ZONE_PAT
                : (zn.scope == "pl_rect" ? FLIM_ZONE_PL_RECT : FLIM_ZONE_PL_RANGE);
        d.arr = zn.arr;
        d.pat = zn.pat;
        d.barStart = zn.barStart;
        d.barEnd = zn.barEnd;
        d.trackStart = zn.trackStart;
        d.trackEnd = zn.trackEnd;
        d.idle = zn.idle ? 1 : 0;
        d.isMine = (myId && myId[0] && zn.ownerId == myId) ? 1 : 0;
        d.canRelease = (isLeader || d.isMine) ? 1 : 0;
        d.color = parse_hex_colorref(zn.ownerColor, RGB(0x45, 0xC8, 0xF5));
        strncpy_s(d.ownerName, sizeof(d.ownerName), zn.ownerName.c_str(), _TRUNCATE);
        strncpy_s(d.ownerId, sizeof(d.ownerId), zn.ownerId.c_str(), _TRUNCATE);
    }
    return n;
}

// ---------------- Parse server coop_state JSON ----------------
extern "C" void flim_imgui_on_coop_state(const char *json) {
    if (!json) return;
    OvState next;
    ULONGLONG now64 = GetTickCount64();
    const char *p = json;
    skip_ws(p);
    if (*p != '{') return;
    p++;
    while (*p) {
        skip_ws(p);
        if (*p == '}') break;
        std::string key;
        if (!parse_jstr(p, key)) break;
        skip_ws(p); if (*p == ':') p++;
        skip_ws(p);

        if (key == "catchup") {
            parse_jstr(p, next.catchup);
        } else if (key == "totalOps") {
            parse_jint(p, next.totalOps);
        } else if (key == "polls" && *p == '[') {
            p++;
            while (*p) {
                skip_ws(p); if (*p == ']') { p++; break; }
                if (*p == '{') {
                    p++;
                    OvPoll pl;
                    pl.receivedAt = now64;
                    while (*p) {
                        skip_ws(p); if (*p == '}') { p++; break; }
                        std::string k; if (!parse_jstr(p, k)) break;
                        skip_ws(p); if (*p == ':') p++;
                        skip_ws(p);
                        if (k == "id") parse_jint(p, pl.id);
                        else if (k == "question") parse_jstr(p, pl.question);
                        else if (k == "by") parse_jstr(p, pl.by);
                        else if (k == "byId") parse_jstr(p, pl.byId);
                        else if (k == "blind") parse_jbool(p, pl.blind);
                        else if (k == "closed") parse_jbool(p, pl.closed);
                        else if (k == "closesInSec") parse_jint(p, pl.closesInSec);
                        else if (k == "votedCount") parse_jint(p, pl.votedCount);
                        else if (k == "myVote") parse_jint(p, pl.myVote);
                        else if (k == "options" && *p == '[') {
                            p++;
                            while (*p) {
                                skip_ws(p); if (*p == ']') { p++; break; }
                                std::string o; parse_jstr(p, o); pl.options.push_back(o);
                                skip_ws(p); if (*p == ',') p++;
                            }
                        } else if (k == "counts" && *p == '[') {
                            p++;
                            while (*p) {
                                skip_ws(p); if (*p == ']') { p++; break; }
                                int c = 0; parse_jint(p, c); pl.counts.push_back(c);
                                skip_ws(p); if (*p == ',') p++;
                            }
                        } else skip_jval(p);
                        skip_ws(p); if (*p == ',') p++;
                    }
                    next.polls.push_back(std::move(pl));
                } else skip_jval(p);
                skip_ws(p); if (*p == ',') p++;
            }
        } else if (key == "chat" && *p == '[') {
            p++;
            while (*p) {
                skip_ws(p); if (*p == ']') { p++; break; }
                if (*p == '{') {
                    p++;
                    OvChatMsg cm;
                    while (*p) {
                        skip_ws(p); if (*p == '}') { p++; break; }
                        std::string k; if (!parse_jstr(p, k)) break;
                        skip_ws(p); if (*p == ':') p++;
                        skip_ws(p);
                        if (k == "id") parse_jint(p, cm.id);
                        else if (k == "fromId") parse_jstr(p, cm.fromId);
                        else if (k == "by") parse_jstr(p, cm.by);
                        else if (k == "color") parse_jstr(p, cm.color);
                        else if (k == "text") parse_jstr(p, cm.text);
                        else if (k == "time") parse_jstr(p, cm.time);
                        else skip_jval(p);
                        skip_ws(p); if (*p == ',') p++;
                    }
                    next.chat.push_back(std::move(cm));
                } else skip_jval(p);
                skip_ws(p); if (*p == ',') p++;
            }
        } else if (key == "history" && *p == '[') {
            p++;
            while (*p) {
                skip_ws(p); if (*p == ']') { p++; break; }
                if (*p == '{') {
                    p++;
                    OvHistoryItem hi;
                    while (*p) {
                        skip_ws(p); if (*p == '}') { p++; break; }
                        std::string k; if (!parse_jstr(p, k)) break;
                        skip_ws(p); if (*p == ':') p++;
                        skip_ws(p);
                        if (k == "id") parse_jint(p, hi.id);
                        else if (k == "by") parse_jstr(p, hi.by);
                        else if (k == "color") parse_jstr(p, hi.color);
                        else if (k == "text") parse_jstr(p, hi.text);
                        else if (k == "time") parse_jstr(p, hi.time);
                        else skip_jval(p);
                        skip_ws(p); if (*p == ',') p++;
                    }
                    next.history.push_back(std::move(hi));
                } else skip_jval(p);
                skip_ws(p); if (*p == ',') p++;
            }
        } else if (key == "zones" && *p == '[') {
            p++;
            while (*p) {
                skip_ws(p); if (*p == ']') { p++; break; }
                if (*p == '{') {
                    p++;
                    OvZone zn;
                    while (*p) {
                        skip_ws(p); if (*p == '}') { p++; break; }
                        std::string k; if (!parse_jstr(p, k)) break;
                        skip_ws(p); if (*p == ':') p++;
                        skip_ws(p);
                        if (k == "id") parse_jint(p, zn.id);
                        else if (k == "ownerId") parse_jstr(p, zn.ownerId);
                        else if (k == "ownerName") parse_jstr(p, zn.ownerName);
                        else if (k == "ownerColor") parse_jstr(p, zn.ownerColor);
                        else if (k == "scope") parse_jstr(p, zn.scope);
                        else if (k == "arr") parse_jint(p, zn.arr);
                        else if (k == "pat") parse_jint(p, zn.pat);
                        else if (k == "barStart") parse_jint(p, zn.barStart);
                        else if (k == "barEnd") parse_jint(p, zn.barEnd);
                        else if (k == "trackStart") parse_jint(p, zn.trackStart);
                        else if (k == "trackEnd") parse_jint(p, zn.trackEnd);
                        else if (k == "idle") parse_jbool(p, zn.idle);
                        else skip_jval(p);
                        skip_ws(p); if (*p == ',') p++;
                    }
                    if (zn.id > 0 && !zn.scope.empty()) next.zones.push_back(std::move(zn));
                } else skip_jval(p);
                skip_ws(p); if (*p == ',') p++;
            }
        } else if (key == "missingVsts" && *p == '[') {
            p++;
            while (*p) {
                skip_ws(p); if (*p == ']') { p++; break; }
                if (*p == '{') {
                    p++;
                    OvMissingVst mv;
                    while (*p) {
                        skip_ws(p); if (*p == '}') { p++; break; }
                        std::string k; if (!parse_jstr(p, k)) break;
                        skip_ws(p); if (*p == ':') p++;
                        skip_ws(p);
                        if (k == "userId") parse_jstr(p, mv.userId);
                        else if (k == "by") parse_jstr(p, mv.by);
                        else if (k == "plugins" && *p == '[') {
                            p++;
                            while (*p) {
                                skip_ws(p); if (*p == ']') { p++; break; }
                                std::string pn; parse_jstr(p, pn);
                                if (!pn.empty()) mv.plugins.push_back(std::move(pn));
                                skip_ws(p); if (*p == ',') p++;
                            }
                        } else skip_jval(p);
                        skip_ws(p); if (*p == ',') p++;
                    }
                    if (!mv.plugins.empty()) next.missingVsts.push_back(std::move(mv));
                } else skip_jval(p);
                skip_ws(p); if (*p == ',') p++;
            }
        } else if (key == "notes" && *p == '[') {
            p++;
            while (*p) {
                skip_ws(p); if (*p == ']') { p++; break; }
                if (*p == '{') {
                    p++;
                    OvStickyNote nt;
                    while (*p) {
                        skip_ws(p); if (*p == '}') { p++; break; }
                        std::string k; if (!parse_jstr(p, k)) break;
                        skip_ws(p); if (*p == ':') p++;
                        skip_ws(p);
                        if (k == "id") parse_jint(p, nt.id);
                        else if (k == "fromId") parse_jstr(p, nt.fromId);
                        else if (k == "by") parse_jstr(p, nt.by);
                        else if (k == "color") parse_jstr(p, nt.color);
                        else if (k == "w") parse_jstr(p, nt.w);
                        else if (k == "p") parse_jint(p, nt.p);
                        else if (k == "x") parse_jint(p, nt.x);
                        else if (k == "y") parse_jint(p, nt.y);
                        else if (k == "text") parse_jstr(p, nt.text);
                        else if (k == "time") parse_jstr(p, nt.time);
                        else skip_jval(p);
                        skip_ws(p); if (*p == ',') p++;
                    }
                    if (!nt.text.empty()) next.notes.push_back(std::move(nt));
                } else skip_jval(p);
                skip_ws(p); if (*p == ',') p++;
            }
        } else if (key == "invites" && *p == '[') {
            p++;
            while (*p) {
                skip_ws(p); if (*p == ']') { p++; break; }
                if (*p == '{') {
                    p++;
                    OvInvite iv;
                    iv.receivedAt = now64;
                    while (*p) {
                        skip_ws(p); if (*p == '}') { p++; break; }
                        std::string k; if (!parse_jstr(p, k)) break;
                        skip_ws(p); if (*p == ':') p++;
                        skip_ws(p);
                        if (k == "code") parse_jstr(p, iv.code);
                        else if (k == "oneTime") parse_jbool(p, iv.oneTime);
                        else if (k == "leftSec") parse_jint(p, iv.leftSec);
                        else skip_jval(p);
                        skip_ws(p); if (*p == ',') p++;
                    }
                    if (!iv.code.empty()) next.invites.push_back(std::move(iv));
                } else skip_jval(p);
                skip_ws(p); if (*p == ',') p++;
            }
        } else if (key == "checkpoints" && *p == '[') {
            p++;
            while (*p) {
                skip_ws(p); if (*p == ']') { p++; break; }
                if (*p == '{') {
                    p++;
                    OvCheckpoint cp;
                    while (*p) {
                        skip_ws(p); if (*p == '}') { p++; break; }
                        std::string k; if (!parse_jstr(p, k)) break;
                        skip_ws(p); if (*p == ':') p++;
                        skip_ws(p);
                        if (k == "id") parse_jint(p, cp.id);
                        else if (k == "version") parse_jstr(p, cp.version);
                        else if (k == "label") parse_jstr(p, cp.label);
                        else if (k == "by") parse_jstr(p, cp.by);
                        else if (k == "time") parse_jstr(p, cp.time);
                        else if (k == "summary") parse_jstr(p, cp.summary);
                        else skip_jval(p);
                        skip_ws(p); if (*p == ',') p++;
                    }
                    if (cp.id > 0) next.checkpoints.push_back(std::move(cp));
                } else skip_jval(p);
                skip_ws(p); if (*p == ',') p++;
            }
        } else if (key == "todos" && *p == '[') {
            p++;
            while (*p) {
                skip_ws(p); if (*p == ']') { p++; break; }
                if (*p == '{') {
                    p++;
                    OvTodoItem td;
                    while (*p) {
                        skip_ws(p); if (*p == '}') { p++; break; }
                        std::string k; if (!parse_jstr(p, k)) break;
                        skip_ws(p); if (*p == ':') p++;
                        skip_ws(p);
                        if (k == "id") parse_jint(p, td.id);
                        else if (k == "text") parse_jstr(p, td.text);
                        else if (k == "done") parse_jbool(p, td.done);
                        else if (k == "by") parse_jstr(p, td.by);
                        else if (k == "doneBy") parse_jstr(p, td.doneBy);
                        else if (k == "time") parse_jstr(p, td.time);
                        else skip_jval(p);
                        skip_ws(p); if (*p == ',') p++;
                    }
                    if (td.id > 0 && !td.text.empty()) next.todos.push_back(std::move(td));
                } else skip_jval(p);
                skip_ws(p); if (*p == ',') p++;
            }
        } else if (key == "syncPlay") {
            parse_jbool(p, next.syncPlay);
        } else {
            skip_jval(p);
        }
        skip_ws(p);
        if (*p == ',') p++;
    }

    std::lock_guard<std::mutex> lk(g_ovMtx);
    if (next.catchup.empty() && !g_ov.catchup.empty()) next.catchup = g_ov.catchup;
    next.notice = g_ov.notice;
    next.noticeErr = g_ov.noticeErr;
    next.noticeUntil = g_ov.noticeUntil;
    g_ov = std::move(next);
    g_ovGen.fetch_add(1, std::memory_order_release);
}

extern "C" void flim_imgui_on_coop_export(const char *json) {
    if (!json) return;
    std::string filename, content;
    const char *p = json;
    skip_ws(p);
    if (*p != '{') return;
    p++;
    while (*p) {
        skip_ws(p); if (*p == '}') break;
        std::string k; if (!parse_jstr(p, k)) break;
        skip_ws(p); if (*p == ':') p++;
        skip_ws(p);
        if (k == "filename") parse_jstr(p, filename);
        else if (k == "content") parse_jstr(p, content);
        else skip_jval(p);
        skip_ws(p); if (*p == ',') p++;
    }
    if (content.empty()) return;
    bool wroteOk = false;
    std::string saved = save_export_file(filename, content, wroteOk);
    std::lock_guard<std::mutex> lk(g_ovMtx);
    if (wroteOk) {
        g_ov.notice = "Exportado para %APPDATA%\\flcoop\\exports\\" + saved + " (e copiado!)";
        g_ov.noticeErr = false;
    } else {
        g_ov.notice = "Falha ao gravar arquivo; conteudo copiado para area de transferencia.";
        g_ov.noticeErr = true;
    }
    g_ov.noticeUntil = GetTickCount64() + 6000;
    g_ovGen.fetch_add(1, std::memory_order_release);
}

    // Phase 5: Unified Option 1 modal popup C API
extern "C" void flim_imgui_open_popup(int kind, const char *title, const char *body, const char *extra1, int id1) {
    std::lock_guard<std::mutex> lk(g_popMtx);
    g_popKind = kind;
    g_popTab = (kind == FLIM_POP_HOST) ? 1 : 0;
    g_popTitle = title ? title : "";
    g_popBody = body ? body : "";
    g_popExtra1 = extra1 ? extra1 : "";
    g_popId1 = id1;
    g_popErrMsg.clear();
    g_popCmdSearch[0] = 0;
    g_popFocusInput = true;
    if (kind == FLIM_POP_HOST && id1 == 1) g_popShowOwner = true;
    else if (kind == FLIM_POP_HOST) g_popShowOwner = false;
}

extern "C" int flim_imgui_has_popup(void) {
    std::lock_guard<std::mutex> lk(g_popMtx);
    return g_popKind != FLIM_POP_NONE ? 1 : 0;
}

static void close_popup() {
    std::lock_guard<std::mutex> lk(g_popMtx);
    g_popKind = FLIM_POP_NONE;
    g_popErrMsg.clear();
}

// ---------------- Peer list parser for STATUS tab ----------------
static std::vector<PeerRow> parse_peers_json(const char *json) {
    std::vector<PeerRow> out;
    if (!json) return out;
    const char *p = strstr(json, "\"peers\"");
    if (!p) return out;
    p = strchr(p, '[');
    if (!p) return out;
    p++;
    while (*p) {
        skip_ws(p); if (*p == ']') break;
        if (*p == '{') {
            p++;
            PeerRow r;
            while (*p) {
                skip_ws(p); if (*p == '}') { p++; break; }
                std::string k; if (!parse_jstr(p, k)) break;
                skip_ws(p); if (*p == ':') p++;
                skip_ws(p);
                if (k == "id") parse_jstr(p, r.id);
                else if (k == "name") parse_jstr(p, r.name);
                else if (k == "role") parse_jstr(p, r.role);
                else if (k == "color") parse_jstr(p, r.color);
                else skip_jval(p);
                skip_ws(p); if (*p == ',') p++;
            }
            if (!r.name.empty()) out.push_back(std::move(r));
        } else skip_jval(p);
        skip_ws(p); if (*p == ',') p++;
    }
    return out;
}

static void send_coop(const FlimImGuiCtx *ctx, const std::string &payload) {
    if (ctx && ctx->on_ws_send && ctx->netState == 2) ctx->on_ws_send(payload.c_str());
}

// ---------------- Profile & status helpers ----------------
static int utf8_codepoint_len(const char *s) {
    int count = 0;
    if (!s) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if ((*p & 0xC0) != 0x80) count++;
    }
    return count;
}

static void trim_utf8_max_cp(char *buf, int maxCp) {
    if (!buf || maxCp < 0) return;
    int cp = 0;
    unsigned char *p = (unsigned char *)buf;
    while (*p) {
        if ((*p & 0xC0) != 0x80) {
            if (cp >= maxCp) { *p = 0; return; }
            cp++;
        }
        p++;
    }
}

static bool validate_profile_name(const char *utf8, std::string &errOut) {
    if (!utf8 || !utf8[0]) {
        errOut = "Nome vazio: digite ao menos 1 letra ou numero.";
        return false;
    }
    int cpLen = utf8_codepoint_len(utf8);
    if (cpLen > FLIM_NAME_MAX) {
        errOut = "Maximo de 24 caracteres.";
        return false;
    }
    wchar_t wbuf[128] = {0};
    int wn = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wbuf, 128);
    if (wn <= 1) {
        errOut = "Nome invalido.";
        return false;
    }
    bool hasAlnum = false;
    for (int i = 0; wbuf[i]; i++) {
        wchar_t c = wbuf[i];
        if (c >= 0xD800 && c <= 0xDFFF) {
            errOut = "Emojis nao sao suportados no nome.";
            return false;
        }
        if (IsCharAlphaNumericW(c)) hasAlnum = true;
    }
    if (!hasAlnum) {
        errOut = "Use ao menos 1 letra ou numero.";
        return false;
    }
    return true;
}

static bool contains_icase(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nlen) return true;
    }
    return false;
}

static bool status_is_error(const char *s) {
    return contains_icase(s, "erro") || contains_icase(s, "fail") ||
           contains_icase(s, "kicked") || contains_icase(s, "recus") ||
           contains_icase(s, "remov") || contains_icase(s, "inval");
}

static bool status_is_reconnecting(const char *s) {
    return contains_icase(s, "recon");
}

static void refresh_cached_state(const FlimImGuiCtx *ctx) {
    const char *rawPeers = (ctx && ctx->peersJson) ? ctx->peersJson : "";
    if (g_peersCacheRaw != rawPeers) {
        g_peersCacheRaw = rawPeers;
        g_peersCache = parse_peers_json(rawPeers);
    }
    uint64_t curGen = g_ovGen.load(std::memory_order_acquire);
    if (g_ovCacheGen != curGen) {
        std::lock_guard<std::mutex> lk(g_ovMtx);
        g_ovCache = g_ov;
        g_ovCacheGen = g_ovGen.load(std::memory_order_relaxed);
    }
}

// ---------------- Modular HUD Sections ----------------
static void render_header(const FlimImGuiCtx *ctx, const std::vector<PeerRow> &peers, int &deferredAct) {
    float hdrTopY = ImGui::GetCursorPosY();
    if (g_fontLg) ImGui::PushFont(g_fontLg);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("flcoop");
    if (g_fontLg) ImGui::PopFont();
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) deferredAct = FLIM_ACT_OPEN_MENU;

    // Connection status indicator dot + clear network badge
    ImGui::SameLine(0, 10);
    ImVec2 dotPos = ImGui::GetCursorScreenPos();
    bool isErr = (ctx->netState == 0) && status_is_error(ctx->statusUtf8);
    ImU32 dotCol = (ctx->netState == 2) ? IM_COL32(110, 215, 145, 255)
                 : (ctx->netState == 1) ? IM_COL32(235, 195, 95, 255)
                 : isErr                ? IM_COL32(235, 105, 105, 255)
                                        : IM_COL32(130, 130, 142, 255);
    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(dotPos.x + 4.0f, dotPos.y + 11.0f), 3.5f, dotCol, 16);
    ImGui::Dummy(ImVec2(10.0f, 18.0f));
    ImGui::SameLine(0, 4);

    char stBuf[160];
    static std::string g_hovPeerText;
    static ImVec4      g_hovPeerCol(1, 1, 1, 1);
    std::string hovTxt = g_hovPeerText;
    ImVec4 hovCol = g_hovPeerCol;
    bool showHovInline = (!ctx->expanded && ctx->netState == 2 && !hovTxt.empty());
    g_hovPeerText.clear();
    if (ctx->netState == 2) {
        int pc = (int)peers.size();
        int zc = (int)g_ovCache.zones.size();
        int vm = ctx->visualMode ? *ctx->visualMode : 0;
        bool following = (ctx->followPeerId && ctx->followPeerId[0] != 0);
        if (!ctx->expanded) {
            if (following) snprintf(stBuf, sizeof(stBuf), "Seguindo ao vivo");
            else if (ctx->pingMs >= 0) snprintf(stBuf, sizeof(stBuf), "Online · %ldms", ctx->pingMs);
            else snprintf(stBuf, sizeof(stBuf), "Online");
        } else {
            char zBuf[64] = "";
            if (zc > 0) snprintf(zBuf, sizeof(zBuf), " · %d %s", zc, zc == 1 ? "zona" : "zonas");
            if (vm == 2) strncat_s(zBuf, sizeof(zBuf), " · Foco", _TRUNCATE);
            if (following) strncat_s(zBuf, sizeof(zBuf), " · Seguindo", _TRUNCATE);
            if (g_ovCache.syncPlay || (ctx->syncPlayEnabled && *ctx->syncPlayEnabled))
                strncat_s(zBuf, sizeof(zBuf), " · SyncPlay", _TRUNCATE);
            if (ctx->pingMs >= 0)
                snprintf(stBuf, sizeof(stBuf), "Online · %s · %d part. · %ldms%s",
                         ctx->isLeader ? "Host" : "Membro", pc > 0 ? pc : 1, ctx->pingMs, zBuf);
            else
                snprintf(stBuf, sizeof(stBuf), "Online · %s · %d part.%s",
                         ctx->isLeader ? "Host" : "Membro", pc > 0 ? pc : 1, zBuf);
        }
    } else if (ctx->netState == 1) {
        snprintf(stBuf, sizeof(stBuf), "%s",
                 status_is_reconnecting(ctx->statusUtf8) ? "Reconectando..." : "Conectando...");
    } else if (isErr) {
        snprintf(stBuf, sizeof(stBuf), "Erro · %s", ctx->statusUtf8 ? ctx->statusUtf8 : "falha");
    } else {
        snprintf(stBuf, sizeof(stBuf), "Offline");
    }

    ImGui::AlignTextToFramePadding();
    if (showHovInline) {
        ImGui::TextColored(hovCol, "%s", hovTxt.c_str());
    } else if (isErr) {
        ImGui::TextColored(ImVec4(0.95f, 0.48f, 0.48f, 1.0f), "%s", stBuf);
    } else if (ctx->netState == 1) {
        ImGui::TextColored(ImVec4(0.95f, 0.82f, 0.42f, 1.0f), "%s", stBuf);
    } else {
        ImGui::TextDisabled("%s", stBuf);
    }
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) deferredAct = FLIM_ACT_OPEN_MENU;

    // Right-aligned action buttons: [Jam] [Ctrl+K] [Host] [Conectar/Sair] [Recolher/Expandir]
    float btnH = 24.0f;
    float wJam    = (ctx->netState == 2) ? 44.0f : 0.0f;
    float wCmd    = (ctx->netState == 2 && ctx->expanded) ? 54.0f : 0.0f;
    float wToggle = 74.0f;
    float wConn   = (ctx->netState == 2 || ctx->netState == 1) ? 52.0f : 74.0f;
    float wHost   = (ctx->netState == 0) ? 50.0f : 0.0f;
    float rightEdge = (float)g_curW - (ctx->expanded ? 14.0f : 10.0f);
    float startX = rightEdge - wToggle - 6.0f - wConn
                 - (wHost > 0 ? (wHost + 6.0f) : 0.0f)
                 - (wCmd > 0 ? (wCmd + 6.0f) : 0.0f)
                 - (wJam > 0 ? (wJam + 6.0f) : 0.0f);

    // Compact bar clickable peer presence dots (pinned to fixed right X so inline hover text never shifts them!)
    if (ctx->netState == 2 && !peers.empty()) {
        int nOthers = 0;
        for (const auto &pr : peers) {
            if (ctx->myId && pr.id == ctx->myId) continue;
            if (++nOthers >= 5) break;
        }
        float dotsW = (nOthers > 0) ? (nOthers * 18.0f + (nOthers - 1) * 5.0f) : 0.0f;
        float dotsStartX = startX - dotsW - 10.0f;
        if (dotsStartX > ImGui::GetCursorPosX() + 6.0f) {
            ImGui::SameLine(dotsStartX);
            int shown = 0;
            double phase = (double)(GetTickCount64() % 1200) / 1200.0;
            float pulse = 0.5f + 0.5f * (float)sin(phase * 6.2831853);
            ImDrawList *dl = ImGui::GetWindowDrawList();
            ImVec4 accent = get_accent_color(ctx, peers);
            for (const auto &pr : peers) {
                if (ctx->myId && pr.id == ctx->myId) continue;
                if (shown >= 5) break;
                if (shown > 0) ImGui::SameLine(0, 5.0f);
                ImGui::PushID(pr.id.c_str());
                ImVec2 p0 = ImGui::GetCursorScreenPos();
                if (ImGui::InvisibleButton("##pdot", ImVec2(18.0f, 22.0f))) {
                    if (ctx->on_toggle_follow_peer) ctx->on_toggle_follow_peer(pr.id.c_str());
                }
                record_hdr_btn();
                bool hov = ImGui::IsItemHovered();
                bool isFollowed = (ctx->followPeerId && ctx->followPeerId[0] && pr.id == ctx->followPeerId);
                ImVec4 pCol = parse_hex_color(pr.color, accent);
                char actBuf[24] = "";
                int actLvl = ctx->get_peer_activity ? ctx->get_peer_activity(pr.id.c_str(), actBuf, sizeof(actBuf)) : 0;
                ImVec2 ctr(p0.x + 9.0f, p0.y + 11.0f);
                if (isFollowed) {
                    dl->AddCircle(ctr, 8.2f, IM_COL32((int)(pCol.x * 255), (int)(pCol.y * 255), (int)(pCol.z * 255), 255), 20, 2.0f);
                } else if (actLvl > 0) {
                    float rOuter = (actLvl >= 2) ? (6.5f + 2.8f * pulse) : (6.0f + 1.8f * pulse);
                    ImU32 ringC = IM_COL32((int)(pCol.x * 255), (int)(pCol.y * 255), (int)(pCol.z * 255),
                                           (int)((actLvl >= 2 ? 210 : 140) * (1.0f - 0.35f * pulse)));
                    dl->AddCircle(ctr, rOuter, ringC, 20, actLvl >= 2 ? 1.8f : 1.3f);
                }
                if (hov) {
                    dl->AddCircle(ctr, 7.5f, IM_COL32(240, 244, 250, 170), 20, 1.2f);
                }
                dl->AddCircleFilled(ctr, 4.8f, IM_COL32((int)(pCol.x * 255), (int)(pCol.y * 255), (int)(pCol.z * 255), 255), 18);
                if (hov) {
                    char loc[96] = "";
                    bool hasLoc = ctx->get_peer_loc && ctx->get_peer_loc(pr.id.c_str(), loc, sizeof(loc)) && loc[0];
                    if (!ctx->expanded) {
                        char inf[180];
                        if (isFollowed) snprintf(inf, sizeof(inf), "%s · seguindo", pr.name.c_str());
                        else if (actLvl >= 2) snprintf(inf, sizeof(inf), "%s · Jam", pr.name.c_str());
                        else if (hasLoc) snprintf(inf, sizeof(inf), "%s · %s", pr.name.c_str(), loc);
                        else snprintf(inf, sizeof(inf), "%s · seguir", pr.name.c_str());
                        g_hovPeerText = inf;
                        g_hovPeerCol = pCol;
                    } else {
                        ImGui::BeginTooltip();
                        ImGui::TextColored(pCol, "%s", pr.name.c_str());
                        if (actLvl >= 2) ImGui::TextUnformatted("Tocando ao vivo (Live Jam)");
                        if (hasLoc) ImGui::TextDisabled("%s", loc);
                        ImGui::TextDisabled(isFollowed ? "Clique para sair do modo seguir" : "Clique para seguir ao vivo");
                        ImGui::EndTooltip();
                    }
                }
                ImGui::PopID();
                shown++;
            }
        }
    }

    if (startX > ImGui::GetCursorPosX() + 6.0f) ImGui::SameLine(startX);
    else ImGui::SameLine();

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f, 3.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f);

    if (wJam > 0) {
        bool jamOn = (ctx->liveJamEnabled && *ctx->liveJamEnabled != 0);
        ImVec4 accent = get_accent_color(ctx, peers);
        if (jamOn) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(accent.x * 0.34f, accent.y * 0.34f, accent.z * 0.34f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(accent.x * 0.45f, accent.y * 0.45f, accent.z * 0.45f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Border, accent);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
        }
        if (ImGui::Button("Jam", ImVec2(wJam, btnH))) {
            if (ctx->on_toggle_live_jam) ctx->on_toggle_live_jam(jamOn ? 0 : 1);
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(jamOn ? "Live Jam ligado: ouvindo teclado dos colegas (clique para silenciar)"
                                    : "Live Jam silenciado (clique para ouvir teclado dos colegas)");
        }
        if (jamOn) {
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(3);
        }
        record_hdr_btn();
        ImGui::SameLine(0, 6);
    }

    if (wCmd > 0) {
        if (ImGui::Button("Ctrl+K", ImVec2(wCmd, btnH))) {
            flim_imgui_open_popup(FLIM_POP_CMD_PALETTE, "Acoes Rapidas", "", "", 0);
        }
        record_hdr_btn();
        ImGui::SameLine(0, 6);
    }

    if (ctx->netState == 0) {
        if (ImGui::Button("Host", ImVec2(wHost, btnH))) {
            deferredAct = (GetKeyState(VK_CONTROL) < 0) ? FLIM_ACT_HOST_CTRL : FLIM_ACT_HOST;
        }
        record_hdr_btn();
        ImGui::SameLine(0, 6);
    }

    const char *btnLbl = (ctx->netState == 2 || ctx->netState == 1) ? "Sair" : "Conectar";
    if (ImGui::Button(btnLbl, ImVec2(wConn, btnH))) deferredAct = FLIM_ACT_CONNECT;
    record_hdr_btn();

    ImGui::SameLine(0, 6);
    if (ImGui::Button(ctx->expanded ? "Recolher" : "Expandir", ImVec2(wToggle, btnH))) {
        deferredAct = FLIM_ACT_TOGGLE_EXPAND;
    }
    record_hdr_btn();

    ImGui::PopStyleVar(2);
    g_hdrHeight = ctx->expanded ? (int)(hdrTopY + 34.0f) : g_curH;
}

static void render_banners(const FlimImGuiCtx *ctx, const OvState &st) {
    // U9 Lag-aware nudge banner
    if (ctx->lagNudgeActive && *ctx->lagNudgeActive) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.22f, 0.18f, 0.12f, 1.0f));
        ImGui::BeginChild("##u9_nudge", ImVec2(0, 30), ImGuiChildFlags_Border, ImGuiWindowFlags_NoScrollbar);
        ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.35f, 1.0f), "Latencia >150ms ha 10s: considere alternar turnos");
        ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - 24);
        if (ImGui::SmallButton("x##u9")) {
            if (ctx->lagNudgeDismissed) *ctx->lagNudgeDismissed = 1;
            *ctx->lagNudgeActive = 0;
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }

    // E6 Missing VSTs local alert banner
    if (ctx->localMissingVsts && ctx->localMissingVsts[0] &&
        (!ctx->vstBannerDismissed || !*ctx->vstBannerDismissed)) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.20f, 0.12f, 0.12f, 1.0f));
        ImGui::BeginChild("##e6_vst", ImVec2(0, 30), ImGuiChildFlags_Border, ImGuiWindowFlags_NoScrollbar);
        ImGui::Text("[VST] Ausentes no seu PC: %s", ctx->localMissingVsts);
        ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - 24);
        if (ImGui::SmallButton("x##e6") && ctx->vstBannerDismissed) {
            *ctx->vstBannerDismissed = 1;
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }

    // Phase 2: Zone lock banner if another peer currently owns our active pattern
    bool showedZoneBanner = false;
    if (ctx->netState == 2 && ctx->curPat >= 1) {
        for (const auto &zn : st.zones) {
            if (zn.scope == "pat" && zn.pat == ctx->curPat && ctx->myId && zn.ownerId != ctx->myId) {
                ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.15f, 0.16f, 0.19f, 1.0f));
                ImGui::BeginChild("##p2_zone", ImVec2(0, 30), ImGuiChildFlags_Border, ImGuiWindowFlags_NoScrollbar);
                ImVec4 ocol = parse_hex_color(zn.ownerColor, ImVec4(0.95f, 0.85f, 0.45f, 1.0f));
                ImGui::Text("[ZONA] Pattern %d travada por ", zn.pat);
                ImGui::SameLine(0, 0);
                ImGui::TextColored(ocol, "%s", zn.ownerName.c_str());
                if (zn.idle) { ImGui::SameLine(); ImGui::TextDisabled("(ociosa)"); }
                ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - 96);
                if (ImGui::SmallButton("Pedir acesso")) {
                    send_coop(ctx, "{\"t\":\"coop\",\"action\":\"zone.request_access\",\"data\":{\"id\":" +
                              std::to_string(zn.id) + "}}");
                }
                ImGui::EndChild();
                ImGui::PopStyleColor();
                showedZoneBanner = true;
                break;
            }
        }
    }
    (void)showedZoneBanner;
}

// ---------------- TAB 0: STATUS ----------------
static void render_tab_status(const FlimImGuiCtx *ctx, const OvState &st, const std::vector<PeerRow> &peers, ULONGLONG now64, int &deferredAct) {
    if (!g_confirmTargetId.empty() && now64 >= g_confirmUntil) {
        g_confirmAction.clear();
        g_confirmTargetId.clear();
    }

    ImVec4 accent = get_accent_color(ctx, peers);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 4.0f));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::BeginChild("##tab_status", ImVec2(0, -28), false);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();

    // 1. Session Health Row: Vector Status Pill (left) + Checkpoint & Resync (right)
    if (ctx->netState == 2) {
        ImVec4 sCol = ImVec4(0.28f, 0.84f, 0.50f, 1.0f);
        char sLbl[96];
        if (ctx->syncState == 1) {
            sCol = ImVec4(0.95f, 0.78f, 0.28f, 1.0f);
            snprintf(sLbl, sizeof(sLbl), "Ajustando %s...", (ctx->syncDetail && ctx->syncDetail[0]) ? ctx->syncDetail : "estado");
        } else if (ctx->syncState == 2) {
            sCol = ImVec4(0.95f, 0.38f, 0.38f, 1.0f);
            snprintf(sLbl, sizeof(sLbl), "Divergencia (%s)", (ctx->syncDetail && ctx->syncDetail[0]) ? ctx->syncDetail : "projeto");
        } else {
            snprintf(sLbl, sizeof(sLbl), "Sincronizado");
        }

        draw_status_pill(sLbl, sCol, 26.0f);
        float avail = ImGui::GetContentRegionAvail().x;
        float rightBtnsW = 94.0f + 6.0f + 114.0f;
        if (avail > rightBtnsW + 8.0f) {
            ImGui::SameLine(ImGui::GetCursorPosX() + avail - rightBtnsW);
        } else {
            ImGui::SameLine();
        }
        if (draw_sec_button("Checkpoint", ImVec2(94.0f, 26.0f), false, accent)) {
            if (ctx->on_save_checkpoint) ctx->on_save_checkpoint("Checkpoint rapido");
        }
        ImGui::SameLine(0, 6.0f);
        if (draw_sec_button("Ressincronizar", ImVec2(114.0f, 26.0f), false, accent)) {
            deferredAct = FLIM_ACT_RESYNC_NOW;
        }
        ImGui::Spacing();
    }

    // Active Sample Transfer Progress Bar (only when active)
    if (ctx->xferActive && ctx->xferTotal > 0) {
        float frac = (float)((double)ctx->xferDone / (double)ctx->xferTotal);
        if (frac < 0.0f) frac = 0.0f;
        if (frac > 1.0f) frac = 1.0f;
        char xLbl[96];
        snprintf(xLbl, sizeof(xLbl), "%s samples: %.1f / %.1f MB",
                 (ctx->xferWhat && ctx->xferWhat[0]) ? ctx->xferWhat : "Transferindo",
                 (double)ctx->xferDone / 1048576.0, (double)ctx->xferTotal / 1048576.0);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 8.0f));
        ImGui::BeginChild("##xfer_bar", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
        ImGui::ProgressBar(frac, ImVec2(-1, 18), xLbl);
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::Spacing();
    }

    // Local Host Watchdog alert + Restart Tunnel (only when tunnel down)
    if (ctx->lhostActive && !ctx->lhostTunnelAlive) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.24f, 0.13f, 0.13f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border,  ImVec4(0.65f, 0.25f, 0.25f, 0.90f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 8.0f));
        ImGui::BeginChild("##lhost_wd", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ImVec4(1.0f, 0.52f, 0.48f, 1.0f),
                           ctx->lhostSrvAlive ? "Tunel cloudflared caiu (servidor local ativo)" : "Servidor local parado");
        if (ctx->lhostSrvAlive) {
            ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - 108.0f);
            if (draw_danger_button("Recriar tunel", ImVec2(108.0f, 26.0f))) {
                deferredAct = FLIM_ACT_RESTART_TUNNEL;
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(2);
        ImGui::Spacing();
    }

    // Official MIDI bridge actionable alert (only shown when attention is needed)
    if (ctx->bridgeDiagUtf8 && ctx->bridgeDiagUtf8[0] &&
        (ctx->bridgeScriptStale || (ctx->bridgeOnlyMode && !ctx->bridgeReady))) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.22f, 0.18f, 0.10f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border,  ImVec4(0.68f, 0.52f, 0.20f, 0.90f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 8.0f));
        ImGui::BeginChild("##mb_warn", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
        ImGui::TextColored(ImVec4(0.98f, 0.80f, 0.36f, 1.0f),
                           ctx->bridgeScriptStale ? "Ponte MIDI: script desatualizado" : "Ponte MIDI inativa (modo resiliente)");
        ImGui::TextWrapped("%s", ctx->bridgeDiagUtf8);
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(2);
        ImGui::Spacing();
    }

    if (!st.catchup.empty()) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.18f, 0.16f, 0.11f, 1.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 8.0f));
        ImGui::BeginChild("##catchup", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
        ImGui::TextColored(ImVec4(0.95f, 0.85f, 0.45f, 1.0f), "Resumo: %s", st.catchup.c_str());
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        ImGui::Spacing();
    }

    // 2. Section: PRODUTORES
    {
        draw_section_label("PRODUTORES");
        if (ctx->netState == 2 && ctx->isLeader) {
            if (!g_invCopiedMsg.empty() && now64 < g_invCopiedUntil) {
                ImGui::SameLine(0, 10.0f);
                ImGui::TextColored(ImVec4(0.45f, 0.88f, 0.58f, 1.0f), "%s", g_invCopiedMsg.c_str());
            }
            float avail = ImGui::GetContentRegionAvail().x;
            if (avail > 128.0f) ImGui::SameLine(ImGui::GetCursorPosX() + avail - 118.0f);
            else ImGui::SameLine();
            if (draw_sec_button("+ Convite curto", ImVec2(118.0f, 24.0f), false, accent)) {
                send_coop(ctx, "{\"t\":\"coop\",\"action\":\"invite.create\",\"data\":{\"oneTime\":true,\"ttlSec\":300}}");
            }
        }
        ImGui::Spacing();

        if (ctx->netState == 2 && !peers.empty()) {
            for (size_t pi = 0; pi < peers.size(); pi++) {
                const auto &pr = peers[pi];
                ImVec4 col = parse_hex_color(pr.color, ImVec4(0.82f, 0.84f, 0.88f, 1.0f));
                bool isMe = (ctx->myId && pr.id == ctx->myId);
                ImGui::PushID(pr.id.empty() ? "##peer_empty" : pr.id.c_str());
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 8.0f));
                ImGui::BeginChild("##peer_row", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);

                draw_dot(col, 4.5f, 24.0f);
                ImGui::SameLine(0, 8.0f);
                if (g_fontBold) ImGui::PushFont(g_fontBold);
                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(ImVec4(0.95f, 0.96f, 0.98f, 1.0f), "%s", pr.name.c_str());
                if (g_fontBold) ImGui::PopFont();

                if (pr.role == "leader") {
                    ImGui::SameLine(0, 8.0f);
                    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 3.0f);
                    draw_inline_tag("HOST", ImVec4(0.18f, 0.22f, 0.27f, 1.0f), ImVec4(0.82f, 0.86f, 0.92f, 1.0f));
                }

                char metaBuf[128] = "";
                if (isMe) {
                    if (ctx->pingMs >= 0) snprintf(metaBuf, sizeof(metaBuf), "voce · %ldms", ctx->pingMs);
                    else snprintf(metaBuf, sizeof(metaBuf), "voce");
                } else {
                    char locBuf[96] = "";
                    bool hasLoc = (ctx->get_peer_loc && ctx->get_peer_loc(pr.id.c_str(), locBuf, (int)sizeof(locBuf)) && locBuf[0]);
                    snprintf(metaBuf, sizeof(metaBuf), "%s", hasLoc ? locBuf : "na sala");
                }
                ImGui::SameLine(0, 8.0f);
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("· %s", metaBuf);

                if (!isMe) {
                    bool isFollowing = (ctx->followPeerId && pr.id == ctx->followPeerId);
                    bool confirmingThis = (ctx->isLeader && !g_confirmAction.empty() && g_confirmTargetId == pr.id && now64 < g_confirmUntil);
                    float rightW = confirmingThis ? 190.0f : (ctx->isLeader ? 214.0f : 102.0f);
                    float avail = ImGui::GetContentRegionAvail().x;
                    if (avail > rightW + 6.0f) ImGui::SameLine(ImGui::GetCursorPosX() + avail - rightW);
                    else ImGui::SameLine();

                    if (confirmingThis) {
                        bool isKick = (g_confirmAction == "kick");
                        if (isKick ? draw_danger_button("Confirmar", ImVec2(96.0f, 24.0f))
                                   : draw_cta_button("Confirmar", col, ImVec2(96.0f, 24.0f))) {
                            if (isKick)
                                send_coop(ctx, "{\"t\":\"coop\",\"action\":\"peer.kick\",\"data\":{\"targetId\":\"" + json_escape(pr.id.c_str()) + "\"}}");
                            else
                                send_coop(ctx, "{\"t\":\"coop\",\"action\":\"host.transfer\",\"data\":{\"targetId\":\"" + json_escape(pr.id.c_str()) + "\"}}");
                            g_confirmAction.clear();
                            g_confirmTargetId.clear();
                        }
                        ImGui::SameLine(0, 6.0f);
                        if (draw_sec_button("Cancelar", ImVec2(82.0f, 24.0f), false, accent)) {
                            g_confirmAction.clear();
                            g_confirmTargetId.clear();
                        }
                    } else {
                        if (draw_sec_button("Ir", ImVec2(36.0f, 24.0f), false, col)) {
                            if (ctx->on_jump_peer) ctx->on_jump_peer(pr.id.c_str());
                        }
                        ImGui::SameLine(0, 6.0f);
                        if (draw_sec_button(isFollowing ? "Seguindo" : "Seguir", ImVec2(66.0f, 24.0f), isFollowing, col)) {
                            if (ctx->on_toggle_follow_peer) ctx->on_toggle_follow_peer(pr.id.c_str());
                        }
                        if (ctx->isLeader) {
                            ImGui::SameLine(0, 6.0f);
                            if (draw_sec_button("Host", ImVec2(48.0f, 24.0f), false, accent)) {
                                g_confirmAction = "transfer";
                                g_confirmTargetId = pr.id;
                                g_confirmUntil = now64 + 5000;
                            }
                            ImGui::SameLine(0, 6.0f);
                            if (draw_sec_button("x", ImVec2(26.0f, 24.0f), false, accent)) {
                                g_confirmAction = "kick";
                                g_confirmTargetId = pr.id;
                                g_confirmUntil = now64 + 5000;
                            }
                        }
                    }
                }

                ImGui::EndChild();
                ImGui::PopStyleVar();
                ImGui::PopID();
            }

            // Active short invites (host only)
            if (ctx->isLeader && !st.invites.empty()) {
                for (size_t ii = 0; ii < st.invites.size(); ii++) {
                    const auto &iv = st.invites[ii];
                    int rem = iv.leftSec - (int)((now64 >= iv.receivedAt) ? ((now64 - iv.receivedAt) / 1000) : 0);
                    if (rem <= 0) continue;
                    std::string disp = iv.code.size() == 6 ? (iv.code.substr(0, 3) + "-" + iv.code.substr(3)) : iv.code;
                    ImGui::PushID((int)ii + 600);
                    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 7.0f));
                    ImGui::BeginChild("##inv_row", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
                    ImGui::AlignTextToFramePadding();
                    ImGui::Text("Convite %s", disp.c_str());
                    ImGui::SameLine(0, 6.0f);
                    ImGui::TextDisabled("(%ds)", rem);
                    float avail = ImGui::GetContentRegionAvail().x;
                    if (avail > 188.0f) ImGui::SameLine(ImGui::GetCursorPosX() + avail - 186.0f);
                    else ImGui::SameLine();
                    if (draw_sec_button("Copiar link", ImVec2(82.0f, 24.0f), false, accent)) {
                        std::string full = (ctx->baseLinkUrl && ctx->baseLinkUrl[0])
                            ? (std::string(ctx->baseLinkUrl) + "/i/" + iv.code)
                            : disp;
                        copy_utf8_to_clipboard(full);
                        g_invCopiedMsg = "Link copiado!";
                        g_invCopiedUntil = now64 + 3000;
                    }
                    ImGui::SameLine(0, 6.0f);
                    if (draw_sec_button("Codigo", ImVec2(66.0f, 24.0f), false, accent)) {
                        copy_utf8_to_clipboard(disp);
                        g_invCopiedMsg = "Codigo copiado!";
                        g_invCopiedUntil = now64 + 3000;
                    }
                    ImGui::SameLine(0, 6.0f);
                    if (draw_sec_button("x", ImVec2(26.0f, 24.0f), false, accent)) {
                        send_coop(ctx, "{\"t\":\"coop\",\"action\":\"invite.revoke\",\"data\":{\"code\":\"" + json_escape(iv.code.c_str()) + "\"}}");
                    }
                    ImGui::EndChild();
                    ImGui::PopStyleVar();
                    ImGui::PopID();
                }
            }
        } else {
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
            ImGui::BeginChild("##card_peers_off", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
            if (ctx->netState == 1)
                ImGui::TextColored(ImVec4(0.95f, 0.82f, 0.42f, 1.0f), "%s", status_is_reconnecting(ctx->statusUtf8) ? "Reconectando a sala..." : "Conectando a sala...");
            else
                ImGui::TextDisabled("Offline. Clique em Conectar ou Host na barra superior.");
            ImGui::EndChild();
            ImGui::PopStyleVar();
        }
    }

    // 3. Section: ZONAS TRAVADAS (cards colored by each zone owner)
    if (ctx->netState == 2) {
        ImGui::Spacing();
        draw_section_label("ZONAS TRAVADAS");
        if (!st.zones.empty()) {
            bool hasMine = false;
            for (const auto &zn : st.zones) if (ctx->myId && zn.ownerId == ctx->myId) { hasMine = true; break; }
            if (hasMine || ctx->isLeader) {
                float avail = ImGui::GetContentRegionAvail().x;
                const char *relLbl = (ctx->isLeader && !hasMine) ? "Soltar todas da sala" : "Soltar todas";
                float rw = (ctx->isLeader && !hasMine) ? 140.0f : 96.0f;
                if (avail > rw + 8.0f) ImGui::SameLine(ImGui::GetCursorPosX() + avail - rw);
                else ImGui::SameLine();
                if (draw_sec_button(relLbl, ImVec2(rw, 24.0f), false, accent)) {
                    send_coop(ctx, ctx->isLeader && !hasMine
                        ? "{\"t\":\"coop\",\"action\":\"zone.release_all\",\"data\":{\"all\":true}}"
                        : "{\"t\":\"coop\",\"action\":\"zone.release_all\",\"data\":{}}");
                }
            }
        }
        ImGui::Spacing();

        if (st.zones.empty()) {
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
            ImGui::BeginChild("##card_zones_empty", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
            ImGui::TextDisabled("Nenhuma zona travada. Ctrl+Alt+arraste na Playlist ou Ctrl+Alt+K no Piano Roll.");
            ImGui::EndChild();
            ImGui::PopStyleVar();
        } else {
            for (size_t zi = 0; zi < st.zones.size(); zi++) {
                const auto &zn = st.zones[zi];
                bool isMine = (ctx->myId && zn.ownerId == ctx->myId);
                bool canRel = isMine || (ctx->isLeader != 0);
                ImVec4 ocol = parse_hex_color(zn.ownerColor, accent);
                char loc[72];
                if (zn.scope == "pat") {
                    snprintf(loc, sizeof(loc), "Pattern %d", zn.pat);
                } else {
                    int b0 = zn.barStart / 384 + 1;
                    int b1 = (zn.barEnd + 383) / 384;
                    if (b1 < b0) b1 = b0;
                    if (zn.scope == "pl_rect") {
                        if (zn.trackStart == zn.trackEnd)
                            snprintf(loc, sizeof(loc), "Track %d · c.%d-%d", zn.trackStart, b0, b1);
                        else
                            snprintf(loc, sizeof(loc), "Tracks %d-%d · c.%d-%d", zn.trackStart, zn.trackEnd, b0, b1);
                    } else {
                        snprintf(loc, sizeof(loc), "Comp. %d-%d", b0, b1);
                    }
                }
                ImGui::PushID(zn.id + 7000);
                ImVec4 cardBg(ocol.x * 0.13f + 0.125f, ocol.y * 0.13f + 0.148f, ocol.z * 0.13f + 0.176f, 1.0f);
                ImVec4 cardBdr(ocol.x, ocol.y, ocol.z, 0.55f);
                ImGui::PushStyleColor(ImGuiCol_ChildBg, cardBg);
                ImGui::PushStyleColor(ImGuiCol_Border,  cardBdr);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 8.0f));
                ImGui::BeginChild("##zn_card", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
                ImVec2 cMin = ImGui::GetWindowPos();
                ImVec2 cSz  = ImGui::GetWindowSize();
                ImGui::GetWindowDrawList()->AddRectFilled(
                    ImVec2(cMin.x + 1.0f, cMin.y + 3.0f),
                    ImVec2(cMin.x + 4.5f, cMin.y + cSz.y - 3.0f),
                    ImGui::ColorConvertFloat4ToU32(ocol), 2.0f);

                if (g_fontBold) ImGui::PushFont(g_fontBold);
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(loc);
                if (g_fontBold) ImGui::PopFont();
                ImGui::SameLine(0, 6.0f);
                ImGui::TextColored(ocol, "· %s", zn.ownerName.c_str());
                if (zn.idle) {
                    ImGui::SameLine(0, 6.0f);
                    ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.38f, 1.0f), "(ociosa)");
                }

                float rightW = 36.0f + (!isMine ? 62.0f : 0.0f) + (canRel ? 32.0f : 0.0f);
                float avail = ImGui::GetContentRegionAvail().x;
                if (avail > rightW + 6.0f) ImGui::SameLine(ImGui::GetCursorPosX() + avail - rightW);
                else ImGui::SameLine();

                if (draw_sec_button("Ir", ImVec2(36.0f, 24.0f), false, ocol) && ctx->on_jump_zone) {
                    int sc = zn.scope == "pat" ? FLIM_ZONE_PAT : (zn.scope == "pl_rect" ? FLIM_ZONE_PL_RECT : FLIM_ZONE_PL_RANGE);
                    ctx->on_jump_zone(sc, zn.arr, zn.pat, zn.barStart, zn.trackStart);
                }
                if (!isMine) {
                    ImGui::SameLine(0, 6.0f);
                    if (draw_sec_button("Pedir", ImVec2(56.0f, 24.0f), false, ocol)) {
                        send_coop(ctx, "{\"t\":\"coop\",\"action\":\"zone.request_access\",\"data\":{\"id\":" + std::to_string(zn.id) + "}}");
                    }
                }
                if (canRel) {
                    ImGui::SameLine(0, 6.0f);
                    if (draw_sec_button("x", ImVec2(26.0f, 24.0f), false, ocol)) {
                        send_coop(ctx, "{\"t\":\"coop\",\"action\":\"zone.release\",\"data\":{\"id\":" + std::to_string(zn.id) + "}}");
                    }
                }
                ImGui::EndChild();
                ImGui::PopStyleVar();
                ImGui::PopStyleColor(2);
                ImGui::PopID();
            }
        }
    }

    // 4. Section: PROJETO & CHECKPOINTS
    if (ctx->netState == 2) {
        ImGui::Spacing();
        draw_section_label("PROJETO & CHECKPOINTS");
        ImGui::Spacing();
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
        ImGui::BeginChild("##card_proj_cp", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);

        bool spOn = st.syncPlay || (ctx->syncPlayEnabled && *ctx->syncPlayEnabled != 0);
        if (draw_toggle_switch("##syncplay_sw", &spOn, accent)) {
            if (ctx->syncPlayEnabled) *ctx->syncPlayEnabled = spOn ? 1 : 0;
            if (ctx->on_toggle_sync_play) ctx->on_toggle_sync_play(spOn ? 1 : 0);
        }
        ImGui::SameLine(0, 8.0f);
        ImGui::TextUnformatted("Sync Play");
        ImGui::SameLine(0, 6.0f);
        ImGui::TextDisabled("· Espaco sincroniza Play/Pause");
        {
            float avail = ImGui::GetContentRegionAvail().x;
            if (avail > 106.0f) ImGui::SameLine(ImGui::GetCursorPosX() + avail - 102.0f);
            else ImGui::SameLine();
            if (draw_sec_button("Exportar .zip", ImVec2(102.0f, 24.0f), false, accent)) {
                if (ctx->on_export_zip) ctx->on_export_zip();
            }
        }

        ImGui::Spacing();
        float rowW = ImGui::GetContentRegionAvail().x;
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
        ImGui::SetNextItemWidth(rowW - 140.0f);
        bool enterCp = ImGui::InputTextWithHint("##cp_lbl", "Rotulo do checkpoint (ex: Antes do drop)...", g_cpLabelInput, sizeof(g_cpLabelInput), ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::PopStyleVar();
        ImGui::SameLine(0, 8.0f);
        bool clickCp = draw_sec_button("Salvar Checkpoint", ImVec2(132.0f, 28.0f), false, accent);
        if (enterCp || clickCp) {
            if (ctx->on_save_checkpoint) ctx->on_save_checkpoint(g_cpLabelInput);
            g_cpLabelInput[0] = 0;
        }

        if (st.checkpoints.empty()) {
            ImGui::Spacing();
            ImGui::TextDisabled("Nenhum checkpoint salvo ainda nesta sessao.");
        } else {
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();
            for (int ci = (int)st.checkpoints.size() - 1; ci >= 0; ci--) {
                const auto &cp = st.checkpoints[ci];
                ImGui::PushID(cp.id + 8500);
                if (g_fontBold) ImGui::PushFont(g_fontBold);
                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(accent, "%s", cp.version.c_str());
                if (g_fontBold) ImGui::PopFont();
                ImGui::SameLine(0, 6.0f);
                ImGui::Text("%s", cp.label.c_str());
                ImGui::SameLine(0, 6.0f);
                ImGui::TextDisabled("· %s · %s", cp.by.c_str(), cp.time.c_str());
                if (!cp.summary.empty() && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", cp.summary.c_str());
                if (ctx->isLeader) {
                    float avail = ImGui::GetContentRegionAvail().x;
                    if (avail > 84.0f) ImGui::SameLine(ImGui::GetCursorPosX() + avail - 78.0f);
                    else ImGui::SameLine();
                    if (draw_sec_button("Restaurar", ImVec2(78.0f, 24.0f), false, accent)) {
                        std::string desc = cp.version + " - " + cp.label + " (" + cp.by + " · " + cp.time + ")";
                        flim_imgui_open_popup(FLIM_POP_RESTORE_CP, "Restaurar Checkpoint", desc.c_str(), cp.summary.c_str(), cp.id);
                    }
                }
                ImGui::PopID();
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
    }

    // 5. Section: STICKY NOTES
    if (ctx->netState == 2) {
        ImGui::Spacing();
        draw_section_label("STICKY NOTES");
        if (ctx->showGridNotes) {
            float avail = ImGui::GetContentRegionAvail().x;
            float swBlockW = 122.0f;
            if (avail > swBlockW + 8.0f) ImGui::SameLine(ImGui::GetCursorPosX() + avail - swBlockW);
            else ImGui::SameLine();
            ImGui::TextDisabled("Mostrar pins");
            ImGui::SameLine(0, 8.0f);
            bool showPins = (*ctx->showGridNotes != 0);
            if (draw_toggle_switch("##grid_notes_sw", &showPins, accent)) {
                *ctx->showGridNotes = showPins ? 1 : 0;
                if (ctx->on_toggle_grid_notes) ctx->on_toggle_grid_notes(*ctx->showGridNotes);
            }
        }
        ImGui::Spacing();

        if (st.notes.empty()) {
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
            ImGui::BeginChild("##card_notes_empty", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
            char hkN = (ctx->hkNote && *ctx->hkNote) ? *ctx->hkNote : 'N';
            ImGui::TextDisabled("Nenhuma nota fixada. Use Ctrl+Alt+%c na Playlist ou Piano Roll.", hkN);
            ImGui::EndChild();
            ImGui::PopStyleVar();
        } else {
            for (int ni = (int)st.notes.size() - 1; ni >= 0; ni--) {
                const auto &nt = st.notes[ni];
                ImGui::PushID(nt.id + 1200);
                ImVec4 ncol = parse_hex_color(nt.color, accent);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 8.0f));
                ImGui::BeginChild("##note_card", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
                ImVec2 cMin = ImGui::GetWindowPos();
                ImVec2 cSz  = ImGui::GetWindowSize();
                ImGui::GetWindowDrawList()->AddRectFilled(
                    ImVec2(cMin.x + 1.0f, cMin.y + 3.0f),
                    ImVec2(cMin.x + 4.0f, cMin.y + cSz.y - 3.0f),
                    ImGui::ColorConvertFloat4ToU32(ncol), 2.0f);

                char loc[32];
                if (nt.w == "pl") snprintf(loc, sizeof(loc), "PL c.%d", nt.x >= 0 ? (nt.x / 384 + 1) : 1);
                else snprintf(loc, sizeof(loc), "Pat %d", nt.p);
                bool canDel = ctx->isLeader || (ctx->myId && nt.fromId == ctx->myId);
                if (canDel) {
                    ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x - 32.0f);
                    ImGui::TextUnformatted(nt.text.c_str());
                    ImGui::PopTextWrapPos();
                    ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - 26.0f);
                    if (draw_sec_button("x", ImVec2(26.0f, 22.0f), false, ncol)) {
                        send_coop(ctx, "{\"t\":\"coop\",\"action\":\"note.del\",\"data\":{\"id\":" + std::to_string(nt.id) + "}}");
                    }
                } else {
                    ImGui::TextWrapped("%s", nt.text.c_str());
                }
                ImGui::TextColored(ncol, "%s", nt.by.c_str());
                ImGui::SameLine(0, 6.0f);
                ImGui::TextDisabled("· %s · %s", loc, nt.time.c_str());
                ImGui::EndChild();
                ImGui::PopStyleVar();
                ImGui::PopID();
            }
        }
    }

    // 6. Section: CHECKLIST DA SESSAO
    if (ctx->netState == 2) {
        int doneCnt = 0;
        for (const auto &td : st.todos) if (td.done) doneCnt++;
        char hdr[48];
        if (!st.todos.empty()) snprintf(hdr, sizeof(hdr), "CHECKLIST DA SESSAO (%d/%d)", doneCnt, (int)st.todos.size());
        else snprintf(hdr, sizeof(hdr), "CHECKLIST DA SESSAO");
        ImGui::Spacing();
        draw_section_label(hdr);
        ImGui::Spacing();
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
        ImGui::BeginChild("##card_todos", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
        float rowW = ImGui::GetContentRegionAvail().x;
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
        ImGui::SetNextItemWidth(rowW - 96.0f);
        bool enterTodo = ImGui::InputTextWithHint("##todo_in", "Nova tarefa da sessao (Enter adiciona)...", g_todoInput, sizeof(g_todoInput),
                                                  ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::PopStyleVar();
        ImGui::SameLine(0, 8.0f);
        bool clickTodo = draw_sec_button("Adicionar", ImVec2(88.0f, 28.0f), false, accent);
        if ((enterTodo || clickTodo) && g_todoInput[0]) {
            send_coop(ctx, "{\"t\":\"coop\",\"action\":\"todo.add\",\"data\":{\"text\":\"" + json_escape(g_todoInput) + "\"}}");
            g_todoInput[0] = 0;
        }
        if (st.todos.empty()) {
            ImGui::Spacing();
            ImGui::TextDisabled("Nenhuma tarefa adicionada ainda.");
        } else {
            ImGui::Spacing();
            for (const auto &td : st.todos) {
                ImGui::PushID(td.id + 9200);
                bool d = td.done;
                if (ImGui::Checkbox("##chk", &d)) {
                    send_coop(ctx, "{\"t\":\"coop\",\"action\":\"todo.toggle\",\"data\":{\"id\":" + std::to_string(td.id) + "}}");
                }
                ImGui::SameLine(0, 8.0f);
                if (td.done) ImGui::TextDisabled("%s", td.text.c_str());
                else ImGui::TextUnformatted(td.text.c_str());
                ImGui::SameLine(0, 6.0f);
                if (td.done && !td.doneBy.empty()) ImGui::TextDisabled("· feito por %s", td.doneBy.c_str());
                else ImGui::TextDisabled("· %s", td.by.c_str());
                float avail = ImGui::GetContentRegionAvail().x;
                if (avail > 28.0f) ImGui::SameLine(ImGui::GetCursorPosX() + avail - 24.0f);
                else ImGui::SameLine();
                if (draw_sec_button("x", ImVec2(24.0f, 22.0f), false, accent)) {
                    send_coop(ctx, "{\"t\":\"coop\",\"action\":\"todo.del\",\"data\":{\"id\":" + std::to_string(td.id) + "}}");
                }
                ImGui::PopID();
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
    }

    // 7. Section: RAIO-X DE PLUGINS (compact status row + open modal)
    if (ctx->netState == 2 || !st.missingVsts.empty() || (ctx->localMissingVsts && ctx->localMissingVsts[0])) {
        ImGui::Spacing();
        draw_section_label("RAIO-X DE PLUGINS (VST CHECK)");
        ImGui::Spacing();
        bool hasMissing = !st.missingVsts.empty() || (ctx->localMissingVsts && ctx->localMissingVsts[0]);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 9.0f));
        ImGui::BeginChild("##card_vsts", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
        draw_dot(hasMissing ? ImVec4(0.95f, 0.72f, 0.28f, 1.0f) : ImVec4(0.32f, 0.84f, 0.50f, 1.0f), 4.0f, 24.0f);
        ImGui::SameLine(0, 8.0f);
        ImGui::AlignTextToFramePadding();
        if (hasMissing)
            ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.40f, 1.0f), "Plugins ausentes detectados na sala");
        else
            ImGui::TextDisabled("Todos os plugins do projeto estao disponiveis");
        float avail = ImGui::GetContentRegionAvail().x;
        if (avail > 106.0f) ImGui::SameLine(ImGui::GetCursorPosX() + avail - 102.0f);
        else ImGui::SameLine();
        if (draw_sec_button("Abrir Raio-X", ImVec2(102.0f, 24.0f), hasMissing, hasMissing ? ImVec4(0.95f, 0.72f, 0.28f, 1.0f) : accent)) {
            flim_imgui_open_popup(FLIM_POP_VST_CHECK, "Plugins Faltando", "", "", 0);
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
    }

    ImGui::EndChild();
    ImGui::Separator();
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f);
    if (ctx->netState == 2) {
        draw_dot(ImVec4(0.32f, 0.84f, 0.50f, 1.0f), 3.5f, 18.0f);
        ImGui::SameLine(0, 6.0f);
        if (ctx->pingMs >= 0)
            ImGui::TextColored(ImVec4(0.55f, 0.90f, 0.65f, 1.0f), "Sync ativa · Ping %ld ms · %d edicoes", ctx->pingMs, st.totalOps);
        else
            ImGui::TextColored(ImVec4(0.55f, 0.90f, 0.65f, 1.0f), "Sync ativa · %d edicoes", st.totalOps);
    } else if (ctx->netState == 1) {
        draw_dot(ImVec4(0.95f, 0.82f, 0.42f, 1.0f), 3.5f, 18.0f);
        ImGui::SameLine(0, 6.0f);
        ImGui::TextColored(ImVec4(0.95f, 0.82f, 0.42f, 1.0f), "Sync: conectando...");
    } else {
        draw_dot(ImVec4(0.52f, 0.56f, 0.62f, 1.0f), 3.5f, 18.0f);
        ImGui::SameLine(0, 6.0f);
        ImGui::TextDisabled("Sync: offline");
    }
}

// ---------------- TAB 1: CHAT ----------------
static void render_tab_chat(const FlimImGuiCtx *ctx, const OvState &st, const std::vector<PeerRow> &peers) {
    bool isOnline = (ctx->netState == 2);
    ImVec4 accent = get_accent_color(ctx, peers);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
    ImGui::BeginChild("##chat_feed", ImVec2(0, -64), ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
    if (st.chat.empty()) {
        if (isOnline)
            ImGui::TextDisabled("Nenhuma mensagem ainda. Mande um oi para a sala!");
        else if (ctx->netState == 1)
            ImGui::TextDisabled("Conectando ao chat da sala...");
        else
            ImGui::TextDisabled("Conecte-se a uma sala para conversar com os colaboradores.");
    } else {
        for (const auto &cm : st.chat) {
            bool isMe = (ctx->myId && cm.fromId == ctx->myId);
            ImVec4 authorCol = parse_hex_color(cm.color, accent);
            ImGui::PushID(cm.id);

            draw_avatar_circle(cm.by, authorCol, 13.0f);
            ImGui::SameLine(0, 10.0f);
            ImGui::BeginGroup();
            if (g_fontBold) ImGui::PushFont(g_fontBold);
            ImGui::TextColored(authorCol, "%s", cm.by.c_str());
            if (g_fontBold) ImGui::PopFont();
            ImGui::SameLine(0, 8.0f);
            ImGui::TextDisabled("%s", cm.time.c_str());

            ImVec4 bBg = isMe ? ImVec4(authorCol.x * 0.14f + 0.14f, authorCol.y * 0.14f + 0.16f, authorCol.z * 0.14f + 0.19f, 1.0f)
                              : ImVec4(0.115f, 0.137f, 0.165f, 1.0f);
            ImGui::PushStyleColor(ImGuiCol_ChildBg, bBg);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 7.0f));
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 7.0f);
            ImGui::BeginChild("##msg_bubble", ImVec2(ImGui::GetContentRegionAvail().x - 4.0f, 0),
                              ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
            ImGui::TextWrapped("%s", cm.text.c_str());
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor();
            ImGui::EndGroup();

            ImGui::Spacing();
            ImGui::PopID();
        }
    }
    if (g_chatScrollBottom) {
        ImGui::SetScrollHereY(1.0f);
        g_chatScrollBottom = false;
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();

    // Bottom input bar: matched 30px height for input + Send CTA
    ImGui::Spacing();
    float availW = ImGui::GetContentRegionAvail().x;
    ImGui::BeginDisabled(!isOnline);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 7.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f, 7.0f));
    if (g_chatRefocus && isOnline) {
        ImGui::SetKeyboardFocusHere();
        g_chatRefocus = false;
    }
    ImGui::SetNextItemWidth(availW - 92.0f);
    bool enter = ImGui::InputTextWithHint("##chat_in", isOnline ? "Digite a mensagem..." : "Chat indisponivel offline",
                                          g_chatInput, sizeof(g_chatInput), ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::PopStyleVar(2);
    ImGui::SameLine(0, 8.0f);
    bool sendClick = draw_cta_button("Enviar", accent, ImVec2(84.0f, 30.0f));
    ImGui::EndDisabled();

    if (isOnline && (enter || sendClick)) {
        if (g_chatInput[0]) {
            send_coop(ctx, "{\"t\":\"coop\",\"action\":\"chat.send\",\"data\":{\"text\":\"" +
                      json_escape(g_chatInput) + "\"}}");
            g_chatInput[0] = 0;
            g_chatScrollBottom = true;
        }
        if (enter) g_chatRefocus = true;
    }

    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f);
    if (isOnline) {
        draw_dot(ImVec4(0.32f, 0.84f, 0.50f, 1.0f), 3.5f, 18.0f);
        ImGui::SameLine(0, 6.0f);
        ImGui::TextDisabled("Chat sincronizado");
    } else if (ctx->netState == 1) {
        draw_dot(ImVec4(0.95f, 0.82f, 0.42f, 1.0f), 3.5f, 18.0f);
        ImGui::SameLine(0, 6.0f);
        ImGui::TextColored(ImVec4(0.95f, 0.82f, 0.42f, 1.0f), "Conectando ao chat...");
    } else {
        draw_dot(ImVec4(0.52f, 0.56f, 0.62f, 1.0f), 3.5f, 18.0f);
        ImGui::SameLine(0, 6.0f);
        ImGui::TextDisabled("Offline · conecte-se para enviar mensagens");
    }
}

// ---------------- TAB 2: VOTACAO ----------------
static void render_tab_votacao(const FlimImGuiCtx *ctx, const OvState &st, const std::vector<PeerRow> &peers, ULONGLONG now64) {
    bool isOnline = (ctx->netState == 2);
    ImVec4 accent = get_accent_color(ctx, peers);

    int activePollIdx = -1;
    for (int pi = (int)st.polls.size() - 1; pi >= 0; pi--) {
        if (!st.polls[pi].closed) { activePollIdx = pi; break; }
    }

    bool hasClosed = false;
    for (const auto &pl : st.polls) if (pl.closed) { hasClosed = true; break; }

    bool canClosePoll = false;
    if (activePollIdx >= 0 && isOnline) {
        const OvPoll &ap = st.polls[activePollIdx];
        bool isCreator = (ctx->myId && ctx->myId[0] && !ap.byId.empty() && ap.byId == ctx->myId) ||
                         (ctx->myName && ctx->myName[0] && ap.by == ctx->myName);
        canClosePoll = (ctx->isLeader != 0) || isCreator;
    }

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::BeginChild("##tab_poll", ImVec2(0, -28), false);
    ImGui::PopStyleColor();

    if (activePollIdx < 0 && !hasClosed) {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
        ImGui::BeginChild("##poll_empty", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
        if (isOnline)
            ImGui::TextDisabled("Nenhuma enquete nesta sessao. Crie uma abaixo para decidir com a sala.");
        else
            ImGui::TextDisabled("Conecte-se a uma sala para criar ou votar em enquetes.");
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::Spacing();
    }

    if (activePollIdx >= 0) {
        const OvPoll &pl = st.polls[activePollIdx];
        ImGui::PushID(pl.id);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 10.0f));
        ImGui::BeginChild("##active_poll_card", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
        ImGui::TextDisabled("Enquete ativa · por %s%s", pl.by.c_str(), pl.blind ? " · voto anonimo" : "");
        if (g_fontLg) ImGui::PushFont(g_fontLg);
        ImGui::TextWrapped("%s", pl.question.c_str());
        if (g_fontLg) ImGui::PopFont();

        if (pl.closesInSec > 0) {
            int elapsed = (int)((now64 >= pl.receivedAt) ? ((now64 - pl.receivedAt) / 1000) : 0);
            int rem = pl.closesInSec - elapsed;
            if (rem < 0) rem = 0;
            ImGui::Text("Encerrando em %d s", rem);
        } else {
            ImGui::TextDisabled("Encerramento manual · %d votos", pl.votedCount);
        }
        ImGui::Spacing();

        int totalVotes = 0;
        for (int c : pl.counts) totalVotes += c;

        for (size_t oi = 0; oi < pl.options.size(); oi++) {
            bool mine = (pl.myVote == (int)oi);
            int cnt = (!pl.counts.empty() && oi < pl.counts.size()) ? pl.counts[oi] : -1;
            float frac = (cnt >= 0 && totalVotes > 0) ? ((float)cnt / (float)totalVotes) : 0.0f;

            ImGui::PushID((int)oi);
            if (mine) {
                draw_dot(accent, 3.5f, 18.0f);
                ImGui::SameLine(0, 6.0f);
            }
            if (mine && g_fontBold) ImGui::PushFont(g_fontBold);
            ImGui::TextUnformatted(pl.options[oi].c_str());
            if (mine && g_fontBold) ImGui::PopFont();

            char statTxt[48];
            if (cnt >= 0) {
                int pct = totalVotes > 0 ? (int)(frac * 100.0f + 0.5f) : 0;
                snprintf(statTxt, sizeof(statTxt), "%d votos · %d%%", cnt, pct);
            } else {
                snprintf(statTxt, sizeof(statTxt), "%s", mine ? "seu voto" : (isOnline ? "clique para votar" : "offline"));
            }
            float sw = ImGui::CalcTextSize(statTxt).x;
            ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - sw);
            ImGui::TextDisabled("%s", statTxt);

            ImVec2 barPos = ImGui::GetCursorScreenPos();
            float barW = ImGui::GetContentRegionAvail().x;
            float barH = 11.0f;
            ImGui::BeginDisabled(!isOnline);
            if (ImGui::InvisibleButton("##vote_bar", ImVec2(barW, barH + 4.0f)) && isOnline) {
                send_coop(ctx, "{\"t\":\"coop\",\"action\":\"poll.vote\",\"data\":{\"pollId\":" +
                          std::to_string(pl.id) + ",\"optionIdx\":" + std::to_string(oi) + "}}");
            }
            ImGui::EndDisabled();
            bool hov = isOnline && ImGui::IsItemHovered();
            ImDrawList *dl = ImGui::GetWindowDrawList();
            ImU32 trackCol = hov ? IM_COL32(58, 66, 78, 255) : IM_COL32(42, 49, 58, 255);
            dl->AddRectFilled(barPos, ImVec2(barPos.x + barW, barPos.y + barH), trackCol, 5.5f);
            float fillW = (cnt >= 0) ? (barW * frac) : (mine ? barW : 0.0f);
            if (fillW > 2.0f) {
                ImU32 fillCol = mine ? ImGui::ColorConvertFloat4ToU32(accent)
                                     : ImGui::ColorConvertFloat4ToU32(ImVec4(accent.x, accent.y, accent.z, 0.55f));
                dl->AddRectFilled(barPos, ImVec2(barPos.x + fillW, barPos.y + barH), fillCol, 5.5f);
            }
            ImGui::Spacing();
            ImGui::PopID();
        }

        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopID();
        ImGui::Spacing();
    }

    // Action row: Criar enquete + | Encerrar enquete
    float halfW = (ImGui::GetContentRegionAvail().x - 10.0f) * 0.5f;
    ImGui::BeginDisabled(!isOnline);
    if (draw_sec_button(g_showNewPollForm ? "Fechar formulario" : "Criar enquete +", ImVec2(halfW, 30.0f), !g_showNewPollForm, accent)) {
        g_showNewPollForm = !g_showNewPollForm;
    }
    ImGui::EndDisabled();

    ImGui::SameLine(0, 10.0f);
    ImGui::BeginDisabled(!canClosePoll);
    if (draw_sec_button("Encerrar enquete", ImVec2(halfW, 30.0f), false, accent) && canClosePoll && activePollIdx >= 0) {
        send_coop(ctx, "{\"t\":\"coop\",\"action\":\"poll.close\",\"data\":{\"pollId\":" +
                  std::to_string(st.polls[activePollIdx].id) + "}}");
    }
    ImGui::EndDisabled();

    if (isOnline && (g_showNewPollForm || activePollIdx < 0)) {
        ImGui::Spacing();
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 12.0f));
        ImGui::BeginChild("##new_poll_form", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
        draw_section_label("NOVA ENQUETE");
        ImGui::Spacing();
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
        ImGui::InputTextWithHint("##pq", "Pergunta da enquete...", g_pollQuestion, sizeof(g_pollQuestion));

        static const char *optHints[4] = { "Opcao A", "Opcao B", "Opcao C", "Opcao D" };
        for (int oi = 0; oi < g_pollOptCount; oi++) {
            ImGui::PushID(oi + 800);
            float rowW = ImGui::GetContentRegionAvail().x;
            bool canRemove = (oi >= 2 && g_pollOptCount > 2);
            ImGui::SetNextItemWidth(canRemove ? (rowW - 34.0f) : rowW);
            ImGui::InputTextWithHint("##popt", optHints[oi], g_pollOpts[oi], sizeof(g_pollOpts[oi]));
            if (canRemove) {
                ImGui::SameLine(0, 6.0f);
                if (draw_sec_button("-", ImVec2(28.0f, 28.0f), false, accent)) {
                    for (int k = oi; k < g_pollOptCount - 1; k++) {
                        strncpy_s(g_pollOpts[k], sizeof(g_pollOpts[k]), g_pollOpts[k + 1], _TRUNCATE);
                    }
                    g_pollOpts[g_pollOptCount - 1][0] = 0;
                    g_pollOptCount--;
                    ImGui::PopID();
                    break;
                }
            }
            ImGui::PopID();
        }
        ImGui::PopStyleVar();
        if (g_pollOptCount < 4) {
            if (draw_sec_button("+ Adicionar opcao", ImVec2(138.0f, 26.0f), false, accent)) {
                g_pollOpts[g_pollOptCount][0] = 0;
                g_pollOptCount++;
            }
        }

        ImGui::Spacing();
        draw_toggle_switch("##poll_blind_sw", &g_pollBlind, accent);
        ImGui::SameLine(0, 8.0f);
        ImGui::TextUnformatted("Voto anonimo");
        ImGui::SameLine(0, 14.0f);
        static const char *durLbls[4] = { "30s", "45s", "60s", "Manual" };
        ImGui::SetNextItemWidth(84.0f);
        if (ImGui::BeginCombo("##pdur", durLbls[g_pollDurIdx])) {
            for (int i = 0; i < 4; i++) {
                if (ImGui::Selectable(durLbls[i], g_pollDurIdx == i)) g_pollDurIdx = i;
            }
            ImGui::EndCombo();
        }
        float avail = ImGui::GetContentRegionAvail().x;
        if (avail > 106.0f) ImGui::SameLine(ImGui::GetCursorPosX() + avail - 98.0f);
        else ImGui::SameLine(0, 10.0f);
        bool canLaunch = (g_pollQuestion[0] != 0);
        ImGui::BeginDisabled(!canLaunch);
        if (draw_cta_button("Lancar", accent, ImVec2(98.0f, 28.0f)) && canLaunch) {
            std::vector<std::string> opts;
            for (int oi = 0; oi < g_pollOptCount; oi++) {
                if (g_pollOpts[oi][0]) opts.push_back(g_pollOpts[oi]);
            }
            if (opts.size() < 2) {
                opts.clear();
                opts.push_back("Sim");
                opts.push_back("Nao");
            }
            std::string optsJson = "[";
            for (size_t i = 0; i < opts.size(); i++) {
                if (i > 0) optsJson += ",";
                optsJson += "\"" + json_escape(opts[i].c_str()) + "\"";
            }
            optsJson += "]";
            std::string msg = "{\"t\":\"coop\",\"action\":\"poll.create\",\"data\":{\"question\":\"" +
                json_escape(g_pollQuestion) + "\",\"options\":" + optsJson + ",\"blind\":" +
                (g_pollBlind ? "true" : "false") + ",\"durationSec\":" + std::to_string(g_pollDurs[g_pollDurIdx]) + "}}";
            send_coop(ctx, msg);
            g_pollQuestion[0] = 0;
            g_showNewPollForm = false;
        }
        ImGui::EndDisabled();
        ImGui::EndChild();
        ImGui::PopStyleVar();
    }

    if (hasClosed) {
        ImGui::Spacing();
        draw_section_label("ENQUETES ANTERIORES");
        ImGui::Spacing();
        for (int pi = (int)st.polls.size() - 1; pi >= 0; pi--) {
            const OvPoll &pl = st.polls[pi];
            if (!pl.closed) continue;
            ImGui::PushID(pl.id + 5000);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 8.0f));
            ImGui::BeginChild("##closed_poll", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
            ImGui::TextWrapped("%s", pl.question.c_str());
            ImGui::TextDisabled("(%d votos · por %s)", pl.votedCount, pl.by.c_str());
            for (size_t oi = 0; oi < pl.options.size(); oi++) {
                if (oi > 0) ImGui::SameLine(0, 12.0f);
                int cnt = (!pl.counts.empty() && oi < pl.counts.size()) ? pl.counts[oi] : 0;
                ImGui::TextDisabled("%s: %d", pl.options[oi].c_str(), cnt);
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopID();
        }
    }

    ImGui::EndChild();
    ImGui::Separator();
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f);
    if (activePollIdx >= 0)
        ImGui::TextDisabled("Total: %d votos · Visivel apenas para colaboradores", st.polls[activePollIdx].votedCount);
    else if (isOnline)
        ImGui::TextDisabled("Nenhuma enquete ativa no momento");
    else
        ImGui::TextDisabled("Votacao offline");
}

// ---------------- TAB 3: HISTORICO ----------------
static void render_tab_historico(const FlimImGuiCtx *ctx, const OvState &st, const std::vector<PeerRow> &peers, ULONGLONG now64) {
    bool isOnline = (ctx->netState == 2);
    ImVec4 accent = get_accent_color(ctx, peers);

    if (!st.notice.empty() && now64 < st.noticeUntil) {
        ImVec4 nCol = st.noticeErr ? ImVec4(0.95f, 0.48f, 0.48f, 1.0f) : ImVec4(0.55f, 0.90f, 0.65f, 1.0f);
        ImGui::TextColored(nCol, "%s", st.notice.c_str());
        ImGui::Spacing();
    }

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 8.0f));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::BeginChild("##hist_feed", ImVec2(0, -38), false);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    if (st.history.empty()) {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
        ImGui::BeginChild("##hist_empty", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
        if (isOnline)
            ImGui::TextDisabled("Nenhum evento registrado ainda.");
        else
            ImGui::TextDisabled("Conecte-se a uma sala para acompanhar o historico de eventos.");
        ImGui::EndChild();
        ImGui::PopStyleVar();
    } else {
        for (int hi = (int)st.history.size() - 1; hi >= 0; hi--) {
            const OvHistoryItem &ev = st.history[hi];
            ImVec4 col = parse_hex_color(ev.color, accent);
            ImGui::PushID(ev.id + 7000);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 8.0f));
            ImGui::BeginChild("##ev_card", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
            draw_dot(col, 3.5f, 18.0f);
            ImGui::SameLine(0, 6.0f);
            if (g_fontBold) ImGui::PushFont(g_fontBold);
            ImGui::TextColored(col, "%s", ev.by.c_str());
            if (g_fontBold) ImGui::PopFont();
            ImGui::SameLine(0, 6.0f);
            ImGui::TextWrapped("%s", ev.text.c_str());
            ImGui::TextDisabled("%s", ev.time.c_str());
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopID();
        }
    }
    ImGui::EndChild();

    ImGui::Separator();
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f);
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Total: %d eventos · %d edicoes", (int)st.history.size(), st.totalOps);
    float avail = ImGui::GetContentRegionAvail().x;
    if (avail > 224.0f) ImGui::SameLine(ImGui::GetCursorPosX() + avail - 220.0f);
    else ImGui::SameLine();

    ImGui::BeginDisabled(!isOnline);
    if (draw_sec_button("Atualizar", ImVec2(82.0f, 26.0f), false, accent) && isOnline) {
        send_coop(ctx, "{\"t\":\"coop\",\"action\":\"sync\"}");
    }
    ImGui::SameLine(0, 6.0f);
    if (draw_sec_button("Exportar .md", ImVec2(132.0f, 26.0f), false, accent) && isOnline) {
        send_coop(ctx, "{\"t\":\"coop\",\"action\":\"export\",\"data\":{\"format\":\"md\"}}");
    }
    ImGui::EndDisabled();
}

// ---------------- TAB 4: CONFIG (Personalizar + Atalhos) ----------------
static void render_tab_config(const FlimImGuiCtx *ctx, ULONGLONG now64) {
    ImVec4 myCol = get_my_color_vec();

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::BeginChild("##tab_config", ImVec2(0, -10), false);
    ImGui::PopStyleColor();

    // Card 1: Personalizar
    draw_section_label("PERSONALIZAR PERFIL");
    ImGui::Spacing();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 12.0f));
    ImGui::BeginChild("##cfg_profile", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::TextDisabled("Ajuste seu nome e a cor exibida nos seus cards, zonas e cursor");
    ImGui::Spacing();

    int curLen = utf8_codepoint_len(g_profName);
    char cntBuf[16];
    snprintf(cntBuf, sizeof(cntBuf), "%d/%d", curLen, FLIM_NAME_MAX);
    float cntW = ImGui::CalcTextSize(cntBuf).x + 12.0f;

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - cntW);
    if (ImGui::InputTextWithHint("##pname", "Seu nome (ate 24 caracteres)...", g_profName, sizeof(g_profName))) {
        trim_utf8_max_cp(g_profName, FLIM_NAME_MAX);
        curLen = utf8_codepoint_len(g_profName);
        snprintf(cntBuf, sizeof(cntBuf), "%d/%d", curLen, FLIM_NAME_MAX);
    }
    ImGui::PopStyleVar();
    ImGui::SameLine(0, 8.0f);
    ImGui::AlignTextToFramePadding();
    if (curLen >= FLIM_NAME_MAX)
        ImGui::TextColored(ImVec4(0.95f, 0.82f, 0.42f, 1.0f), "%s", cntBuf);
    else
        ImGui::TextDisabled("%s", cntBuf);
    ImGui::Spacing();

    ImGui::SetNextItemWidth(196.0f);
    ImGuiColorEditFlags cf = ImGuiColorEditFlags_PickerHueWheel |
                             ImGuiColorEditFlags_NoAlpha |
                             ImGuiColorEditFlags_NoSidePreview |
                             ImGuiColorEditFlags_NoInputs |
                             ImGuiColorEditFlags_NoLabel;
    ImGui::ColorPicker3("##fl_wheel", g_profCol, cf);

    ImGui::SameLine(0, 18.0f);
    ImGui::BeginGroup();
    int r8 = (int)(g_profCol[0] * 255.0f + 0.5f);
    int g8 = (int)(g_profCol[1] * 255.0f + 0.5f);
    int b8 = (int)(g_profCol[2] * 255.0f + 0.5f);
    ImVec4 previewCol(g_profCol[0], g_profCol[1], g_profCol[2], 1.0f);

    ImGui::TextDisabled("Cor selecionada:");
    ImGui::ColorButton("##sw", previewCol, ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoPicker, ImVec2(22, 22));
    ImGui::SameLine(0, 8.0f);
    if (g_fontBold) ImGui::PushFont(g_fontBold);
    ImGui::AlignTextToFramePadding();
    ImGui::Text("#%02X%02X%02X", r8, g8, b8);
    if (g_fontBold) ImGui::PopFont();

    ImGui::Spacing();
    ImGui::TextDisabled("Preview na sala:");
    draw_status_pill(g_profName[0] ? g_profName : "Voce", previewCol, 24.0f);
    ImGui::TextColored(previewCol, "%s:", g_profName[0] ? g_profName : "Voce");
    ImGui::SameLine(0, 5.0f);
    ImGui::TextUnformatted("olha esse 808");

    ImGui::Spacing();
    if (draw_cta_button("Aplicar", previewCol, ImVec2(128.0f, 30.0f))) {
        std::string err;
        if (!validate_profile_name(g_profName, err)) {
            g_profSavedMsg = err;
            g_profSavedErr = true;
            g_profSavedUntil = now64 + 4000;
        } else {
            COLORREF newRgb = RGB(r8, g8, b8);
            if (ctx->on_apply_profile) ctx->on_apply_profile(g_profName, newRgb);
            g_profSavedMsg = (ctx->netState == 2) ? "Aplicado!" : "Salvo!";
            g_profSavedErr = false;
            g_profSavedUntil = now64 + 3000;
        }
    }
    if (!g_profSavedMsg.empty() && now64 < g_profSavedUntil) {
        ImVec4 msgCol = g_profSavedErr ? ImVec4(0.95f, 0.48f, 0.48f, 1.0f) : ImVec4(0.55f, 0.90f, 0.65f, 1.0f);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 190.0f);
        ImGui::TextColored(msgCol, "%s", g_profSavedMsg.c_str());
        ImGui::PopTextWrapPos();
    }
    ImGui::EndGroup();
    ImGui::EndChild();
    ImGui::PopStyleVar();

    ImGui::Spacing();

    // Card 2: Intensidade Visual
    {
        int vm = ctx->visualMode ? *ctx->visualMode : 0;
        draw_section_label("INTENSIDADE VISUAL");
        ImGui::Spacing();
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 12.0f));
        ImGui::BeginChild("##cfg_vis", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
        const char *vmDesc = (vm == 0) ? "Brilhos ease-out, fantasmas em remocoes, pilula de knobs e radar de borda."
                           : (vm == 1) ? "Brilhos e fantasmas mais suaves (50% menos opacidade)."
                                       : "Modo Foco: desliga brilhos, pilula de knobs e radar sem desconectar.";
        ImGui::TextDisabled("%s", vmDesc);
        ImGui::Spacing();
        if (draw_sec_button("Completo", ImVec2(104.0f, 28.0f), vm == 0, myCol)) {
            if (ctx->visualMode) *ctx->visualMode = 0;
            if (ctx->on_set_visual_mode) ctx->on_set_visual_mode(0);
        }
        ImGui::SameLine(0, 8.0f);
        if (draw_sec_button("Sutil", ImVec2(88.0f, 28.0f), vm == 1, myCol)) {
            if (ctx->visualMode) *ctx->visualMode = 1;
            if (ctx->on_set_visual_mode) ctx->on_set_visual_mode(1);
        }
        ImGui::SameLine(0, 8.0f);
        if (draw_sec_button("Modo Foco", ImVec2(110.0f, 28.0f), vm == 2, myCol)) {
            if (ctx->visualMode) *ctx->visualMode = 2;
            if (ctx->on_set_visual_mode) ctx->on_set_visual_mode(2);
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
    }

    ImGui::Spacing();

    // Card 3: Armazenamento & Cache
    {
        int am = ctx->autosaveMin ? *ctx->autosaveMin : 0;
        draw_section_label("ARMAZENAMENTO & CACHE");
        ImGui::Spacing();
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 12.0f));
        ImGui::BeginChild("##cfg_cache", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
        double mb = (double)ctx->cacheBytes / (1024.0 * 1024.0);
        if (mb >= 1024.0)
            ImGui::TextDisabled("Cache: %.2f GB (%d arquivos) · Documentos\\flcoop\\Projetos\\", mb / 1024.0, ctx->cacheFiles);
        else
            ImGui::TextDisabled("Cache: %.1f MB (%d arquivos) · Documentos\\flcoop\\Projetos\\", mb, ctx->cacheFiles);
        ImGui::Spacing();

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Autosave (Host):");
        ImGui::SameLine(0, 8.0f);
        if (draw_sec_button("Desligado", ImVec2(92.0f, 26.0f), am == 0, myCol)) {
            if (ctx->autosaveMin) *ctx->autosaveMin = 0;
            if (ctx->on_set_autosave) ctx->on_set_autosave(0);
        }
        ImGui::SameLine(0, 6.0f);
        if (draw_sec_button("10 min", ImVec2(72.0f, 26.0f), am == 10, myCol)) {
            if (ctx->autosaveMin) *ctx->autosaveMin = 10;
            if (ctx->on_set_autosave) ctx->on_set_autosave(10);
        }
        ImGui::SameLine(0, 6.0f);
        if (draw_sec_button("15 min", ImVec2(72.0f, 26.0f), am == 15, myCol)) {
            if (ctx->autosaveMin) *ctx->autosaveMin = 15;
            if (ctx->on_set_autosave) ctx->on_set_autosave(15);
        }

        ImGui::Spacing();
        if (draw_sec_button("Limpar cache antigo (> 30 dias)", ImVec2(240.0f, 28.0f), false, myCol)) {
            if (ctx->on_clean_cache) ctx->on_clean_cache(30);
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
    }

    ImGui::Spacing();

    // Card 4: Atalhos
    char hHud   = (ctx->hkHud   && *ctx->hkHud)   ? *ctx->hkHud   : 'O';
    char hChat  = (ctx->hkChat  && *ctx->hkChat)  ? *ctx->hkChat  : 'T';
    char hClaim = (ctx->hkClaim && *ctx->hkClaim) ? *ctx->hkClaim : 'K';
    char hNote  = (ctx->hkNote  && *ctx->hkNote)  ? *ctx->hkNote  : 'N';

    static const char *hkSlotNames[4] = { "HUD", "Cursor Chat", "Claim", "Sticky Note" };
    if (g_hkCapturing >= 0 && g_hkCapturing < 4) {
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            g_hkCapturing = -1;
        } else {
            for (int k = 0; k < 26; k++) {
                if (ImGui::IsKeyPressed((ImGuiKey)(ImGuiKey_A + k))) {
                    char picked = (char)('A' + k);
                    char *slots[4] = { &hHud, &hChat, &hClaim, &hNote };
                    int dupIdx = -1;
                    for (int s = 0; s < 4; s++) {
                        if (s != g_hkCapturing && *slots[s] == picked) { dupIdx = s; break; }
                    }
                    if (dupIdx >= 0) {
                        char warn[96];
                        snprintf(warn, sizeof(warn), "Ctrl+Alt+%c ja usado por %s.", picked, hkSlotNames[dupIdx]);
                        g_hkSavedMsg = warn;
                        g_hkSavedErr = true;
                        g_hkSavedUntil = now64 + 3500;
                    } else {
                        *slots[g_hkCapturing] = picked;
                        if (ctx->hkHud)   *ctx->hkHud   = hHud;
                        if (ctx->hkChat)  *ctx->hkChat  = hChat;
                        if (ctx->hkClaim) *ctx->hkClaim = hClaim;
                        if (ctx->hkNote)  *ctx->hkNote  = hNote;
                        if (ctx->on_save_hotkeys) ctx->on_save_hotkeys(hHud, hChat, hClaim, hNote);
                        g_hkCapturing = -1;
                        g_hkSavedMsg = "Atalho salvo!";
                        g_hkSavedErr = false;
                        g_hkSavedUntil = now64 + 3000;
                    }
                    break;
                }
            }
        }
    }

    draw_section_label("ATALHOS DE TECLADO");
    if (!g_hkSavedMsg.empty() && now64 < g_hkSavedUntil) {
        ImGui::SameLine(0, 10.0f);
        ImVec4 hkCol = g_hkSavedErr ? ImVec4(0.95f, 0.48f, 0.48f, 1.0f) : ImVec4(0.55f, 0.90f, 0.65f, 1.0f);
        ImGui::TextColored(hkCol, "%s", g_hkSavedMsg.c_str());
    }
    ImGui::Spacing();

    auto drawShortcutRow = [&](int slotIdx, const char *comboTxt, const char *desc, bool editable) {
        ImGui::PushID(slotIdx + 900);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 6.0f));
        ImGui::BeginChild("##hk_row", ImVec2(0, 38.0f), ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.11f, 0.13f, 0.16f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.11f, 0.13f, 0.16f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.11f, 0.13f, 0.16f, 1.0f));
        if (editable && g_hkCapturing == slotIdx) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.85f, 0.40f, 1.0f));
            ImGui::Button("Aperte A-Z...", ImVec2(118.0f, 24.0f));
            ImGui::PopStyleColor();
        } else {
            ImGui::Button(comboTxt, ImVec2(118.0f, 24.0f));
        }
        ImGui::PopStyleColor(3);
        ImGui::PopStyleVar();

        ImGui::SameLine(0, 12.0f);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(desc);

        float avail = ImGui::GetContentRegionAvail().x;
        if (avail > 92.0f) ImGui::SameLine(ImGui::GetCursorPosX() + avail - 88.0f);
        else ImGui::SameLine();
        if (editable) {
            if (draw_sec_button(g_hkCapturing == slotIdx ? "Cancelar" : "Remapear", ImVec2(88.0f, 24.0f), g_hkCapturing == slotIdx, myCol)) {
                g_hkCapturing = (g_hkCapturing == slotIdx) ? -1 : slotIdx;
            }
        } else {
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("Fixo");
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopID();
    };

    char bHud[24], bChat[24], bClaim[24], bNote[24];
    snprintf(bHud,   sizeof(bHud),   "Ctrl+Alt+%c", hHud);
    snprintf(bChat,  sizeof(bChat),  "Ctrl+Alt+%c", hChat);
    snprintf(bClaim, sizeof(bClaim), "Ctrl+Alt+%c", hClaim);
    snprintf(bNote,  sizeof(bNote),  "Ctrl+Alt+%c", hNote);

    drawShortcutRow(0,  bHud,              "Expandir / recolher HUD", true);
    drawShortcutRow(1,  bChat,             "Cursor Chat",             true);
    drawShortcutRow(2,  bClaim,            "Travar Pattern (Zona)",   true);
    drawShortcutRow(3,  bNote,             "Sticky Note na grade",    true);
    drawShortcutRow(-1, "Ctrl+Alt+Clique", "Ping visual na grade",    false);

    ImGui::Spacing();
    if (draw_sec_button("Restaurar padroes", ImVec2(148.0f, 28.0f), false, myCol)) {
        g_hkCapturing = -1;
        if (ctx->hkHud)   *ctx->hkHud   = 'O';
        if (ctx->hkChat)  *ctx->hkChat  = 'T';
        if (ctx->hkClaim) *ctx->hkClaim = 'K';
        if (ctx->hkNote)  *ctx->hkNote  = 'N';
        if (ctx->on_save_hotkeys) ctx->on_save_hotkeys('O', 'T', 'K', 'N');
        g_hkSavedMsg = "Padroes restaurados (O, T, K, N)!";
        g_hkSavedErr = false;
        g_hkSavedUntil = now64 + 3000;
    }

    ImGui::Spacing();
    ImGui::Spacing();
    draw_section_label("PONTE MIDI OFICIAL (DIAGNOSTICO)");
    ImGui::Spacing();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
    ImGui::BeginChild("##cfg_bridge_diag", ImVec2(0, 0),
                      ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
    {
        ImVec4 bCol = !ctx->bridgeReady ? ImVec4(0.95f, 0.42f, 0.40f, 1.0f)
                    : ctx->bridgeScriptStale ? ImVec4(0.96f, 0.78f, 0.28f, 1.0f)
                    : ImVec4(0.28f, 0.84f, 0.50f, 1.0f);
        const char *bLbl = !ctx->bridgeReady ? "Ponte inativa"
                         : ctx->bridgeScriptStale ? "Ativa (script desatualizado)"
                         : ctx->bridgeOnlyMode ? "Ativa · Somente Ponte MIDI"
                         : "Ativa · Nativo + Ponte MIDI";
        draw_status_pill(bLbl, bCol, 24.0f);
        if (ctx->bridgeReady) {
            ImGui::SameLine(0, 10.0f);
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("RTT %d ms  |  Drops TX %d", ctx->bridgeRttMs, ctx->bridgeTxDropped);
        }
        if (ctx->bridgeDiagUtf8 && ctx->bridgeDiagUtf8[0]) {
            ImGui::Spacing();
            ImGui::TextWrapped("%s", ctx->bridgeDiagUtf8);
        }
        ImGui::Spacing();
        if (draw_sec_button("Abrir logs do engine", ImVec2(160.0f, 26.0f), false, myCol)) {
            if (ctx->on_open_logs) ctx->on_open_logs();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();

    ImGui::EndChild();
}

// ---------------- Phase 5: Unified Option 1 Popups & Command Palette ----------------
static void render_unified_popups(const FlimImGuiCtx *ctx, const OvState &st, const std::vector<PeerRow> &peers, ULONGLONG now64, int &deferredAct) {
    int kind = FLIM_POP_NONE;
    std::string title, body, extra1;
    int id1 = 0;
    {
        std::lock_guard<std::mutex> lk(g_popMtx);
        kind = g_popKind;
        title = g_popTitle;
        body = g_popBody;
        extra1 = g_popExtra1;
        id1 = g_popId1;
    }
    if (kind == FLIM_POP_NONE) return;

    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        close_popup();
        return;
    }

    if (!g_popName[0] && ctx->myName && ctx->myName[0]) {
        strncpy_s(g_popName, sizeof(g_popName), ctx->myName, _TRUNCATE);
    }

    ImVec4 myCol = get_my_color_vec();
    ImVec4 accent = (kind == FLIM_POP_CONNECT || kind == FLIM_POP_HOST) ? myCol : get_accent_color(ctx, peers);

    // Dim backdrop + centered Option 1 card (#1C2127 bg, #353E49 1px border, Segoe UI)
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2((float)g_curW, (float)g_curH));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.055f, 0.067f, 0.082f, 0.80f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::Begin("##flim_pop_dim", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings);

    float cardW = (kind == FLIM_POP_CONNECT || kind == FLIM_POP_HOST || kind == FLIM_POP_HOSTED || kind == FLIM_POP_VST_CHECK || kind == FLIM_POP_CMD_PALETTE)
                  ? 452.0f : 390.0f;
    if (cardW > (float)g_curW - 24.0f) cardW = (float)g_curW - 24.0f;
    float cardX = ((float)g_curW - cardW) * 0.5f;
    float cardY = 16.0f;

    ImGui::SetCursorPos(ImVec2(cardX, cardY));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.110f, 0.129f, 0.153f, 1.0f)); // #1C2127
    ImGui::PushStyleColor(ImGuiCol_Border,  ImVec4(0.220f, 0.258f, 0.306f, 1.0f)); // #38424E
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f, 14.0f));
    ImGui::BeginChild("##flim_pop_card", ImVec2(cardW, (float)g_curH - 32.0f),
                      ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);

    // Header row: colored vector dot + title + crisp aligned close button
    draw_dot(accent, 5.0f, 24.0f);
    ImGui::SameLine(0, 8.0f);
    if (g_fontLg) ImGui::PushFont(g_fontLg);
    const char *hdrTxt = (kind == FLIM_POP_CONNECT || kind == FLIM_POP_HOST) ? (g_popTab == 0 ? "flcoop · Conectar" : "flcoop · Criar Sala")
                       : !title.empty() ? title.c_str()
                       : (kind == FLIM_POP_HOSTED) ? "Sala Criada"
                       : (kind == FLIM_POP_DISCONNECT) ? "Desconectar"
                       : (kind == FLIM_POP_ACCESS_REQ) ? "Pedido de Acesso"
                       : (kind == FLIM_POP_VST_CHECK) ? "Plugins Faltando"
                       : (kind == FLIM_POP_RESTORE_CP) ? "Restaurar Checkpoint"
                       : (kind == FLIM_POP_CTX_MENU) ? "flcoop"
                       : (kind == FLIM_POP_CMD_PALETTE) ? "Acoes Rapidas (Ctrl+K)"
                       : "flcoop";
    ImGui::TextUnformatted(hdrTxt);
    if (g_fontLg) ImGui::PopFont();
    {
        float avail = ImGui::GetContentRegionAvail().x;
        if (avail > 30.0f) ImGui::SameLine(ImGui::GetCursorPosX() + avail - 26.0f);
        else ImGui::SameLine();
        if (draw_sec_button("x##pop_close", ImVec2(26.0f, 24.0f), false, accent)) {
            close_popup();
        }
    }
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (kind == FLIM_POP_CONNECT || kind == FLIM_POP_HOST) {
        // Underline tabs: Entrar na Sala | Criar Sala (dynamic accent)
        static const char *popTabs[2] = { "Entrar na Sala", "Criar Sala" };
        if (draw_underline_tabs(popTabs, 2, g_popTab, accent, true)) {
            g_popErrMsg.clear();
        }
        ImGui::Spacing();

        // Identity block: Seu nome + Cor (swatches + optional full wheel)
        ImGui::TextDisabled("Seu nome e cor");
        {
            float rowW = ImGui::GetContentRegionAvail().x;
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
            ImGui::SetNextItemWidth(rowW - 36.0f);
            if (ImGui::InputTextWithHint("##pop_name", "Seu nome na sala...", g_popName, sizeof(g_popName))) {
                trim_utf8_max_cp(g_popName, FLIM_NAME_MAX);
            }
            ImGui::PopStyleVar();
            ImGui::SameLine(0, 8.0f);
            if (ImGui::ColorButton("##pop_cur_col", myCol, ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoPicker, ImVec2(28.0f, 28.0f))) {
                g_popShowColorWheel = !g_popShowColorWheel;
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Clique para abrir seletor livre de cor");
        }

        // 8 quick color presets + '+' custom toggle
        static const float kPresets[8][3] = {
            { 0.239f, 0.784f, 1.000f }, // Cyan
            { 0.659f, 0.333f, 0.969f }, // Purple
            { 0.961f, 0.620f, 0.043f }, // Amber
            { 0.133f, 0.773f, 0.369f }, // Green
            { 0.925f, 0.282f, 0.600f }, // Pink
            { 0.937f, 0.267f, 0.267f }, // Red
            { 0.231f, 0.510f, 0.965f }, // Blue
            { 0.078f, 0.722f, 0.651f }  // Teal
        };
        for (int ci = 0; ci < 8; ci++) {
            if (ci > 0) ImGui::SameLine(0, 8.0f);
            ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::PushID(ci + 6100);
            if (ImGui::InvisibleButton("##cpre", ImVec2(20.0f, 20.0f))) {
                g_profCol[0] = kPresets[ci][0];
                g_profCol[1] = kPresets[ci][1];
                g_profCol[2] = kPresets[ci][2];
                myCol = get_my_color_vec();
                accent = myCol;
            }
            bool sel = (fabsf(g_profCol[0] - kPresets[ci][0]) < 0.04f &&
                        fabsf(g_profCol[1] - kPresets[ci][1]) < 0.04f &&
                        fabsf(g_profCol[2] - kPresets[ci][2]) < 0.04f);
            ImDrawList *dl = ImGui::GetWindowDrawList();
            ImVec2 ctr(p.x + 10.0f, p.y + 10.0f);
            dl->AddCircleFilled(ctr, 7.5f, ImGui::ColorConvertFloat4ToU32(ImVec4(kPresets[ci][0], kPresets[ci][1], kPresets[ci][2], 1.0f)), 20);
            if (sel) dl->AddCircle(ctr, 9.5f, IM_COL32(245, 248, 252, 255), 24, 1.8f);
            ImGui::PopID();
        }
        ImGui::SameLine(0, 10.0f);
        if (draw_sec_button(g_popShowColorWheel ? "Ocultar roda" : "Outra cor...", ImVec2(96.0f, 22.0f), g_popShowColorWheel, accent)) {
            g_popShowColorWheel = !g_popShowColorWheel;
        }

        if (g_popShowColorWheel) {
            ImGui::Spacing();
            ImGui::SetNextItemWidth(148.0f);
            ImGuiColorEditFlags cf = ImGuiColorEditFlags_PickerHueWheel | ImGuiColorEditFlags_NoAlpha |
                                     ImGuiColorEditFlags_NoSidePreview | ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel;
            ImGui::ColorPicker3("##pop_wheel", g_profCol, cf);
            myCol = get_my_color_vec();
            accent = myCol;
        }
        ImGui::Spacing();

        auto persistPopIdentity = [&]() {
            if (ctx->on_apply_profile && g_popName[0]) {
                int r8 = (int)(g_profCol[0] * 255.0f + 0.5f);
                int g8 = (int)(g_profCol[1] * 255.0f + 0.5f);
                int b8 = (int)(g_profCol[2] * 255.0f + 0.5f);
                strncpy_s(g_profName, sizeof(g_profName), g_popName, _TRUNCATE);
                ctx->on_apply_profile(g_popName, RGB(r8, g8, b8));
            }
        };

        if (g_popTab == 0) {
            ImGui::TextDisabled("Codigo ou link da sala");
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
            float pasteW = 66.0f;
            float inW = ImGui::GetContentRegionAvail().x - pasteW - 6.0f;
            if (inW < 120.0f) inW = 120.0f;
            ImGui::SetNextItemWidth(inW);
            if (g_popFocusInput) { ImGui::SetKeyboardFocusHere(); g_popFocusInput = false; }
            bool ent1 = ImGui::InputTextWithHint("##pop_curl", "https://... ou codigo A7K9M2", g_popConnUrl, sizeof(g_popConnUrl), ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::SameLine(0.0f, 6.0f);
            if (draw_sec_button("Colar##pop_paste", ImVec2(pasteW, 0.0f), false, accent)) {
                std::string clip = read_utf8_from_clipboard();
                if (!clip.empty()) {
                    strncpy_s(g_popConnUrl, sizeof(g_popConnUrl), clip.c_str(), _TRUNCATE);
                    g_popErrMsg.clear();
                }
            }
            ImGui::Spacing();
            ImGui::TextDisabled("Senha da sala (opcional para convite de 6 digitos)");
            ImGui::SetNextItemWidth(-1);
            bool ent2 = ImGui::InputText("##pop_cpw", g_popConnPw, sizeof(g_popConnPw), ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::PopStyleVar();
            ImGui::Spacing();

            if (!g_popErrMsg.empty()) {
                ImGui::TextColored(ImVec4(0.95f, 0.48f, 0.48f, 1.0f), "%s", g_popErrMsg.c_str());
                ImGui::Spacing();
            }

            if (draw_cta_button("Conectar##go", accent, ImVec2(-1, 34.0f)) || ent1 || ent2) {
                if (!g_popName[0]) g_popErrMsg = "Digite seu nome.";
                else if (!g_popConnUrl[0]) g_popErrMsg = "Cole o link da sala ou codigo de convite.";
                else {
                    persistPopIdentity();
                    if (ctx->on_do_connect) ctx->on_do_connect(g_popConnUrl, g_popConnPw, g_popName);
                    SecureZeroMemory(g_popConnPw, sizeof(g_popConnPw));
                    g_popShowColorWheel = false;
                    close_popup();
                }
            }

            // SESSOES RECENTES (full-width clickable cards like Mockup 3)
            if (ctx->recentSessions && ctx->recentSessions[0]) {
                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();
                draw_section_label("SESSOES RECENTES");
                ImGui::Spacing();
                const char *rp = ctx->recentSessions;
                int idx = 0;
                while (*rp && idx < 4) {
                    const char *nl = strchr(rp, '\n');
                    std::string line = nl ? std::string(rp, (size_t)(nl - rp)) : std::string(rp);
                    rp = nl ? (nl + 1) : (rp + strlen(rp));
                    if (line.empty()) continue;
                    size_t bar = line.find('|');
                    std::string rurl = (bar != std::string::npos) ? line.substr(0, bar) : line;
                    std::string rlbl = (bar != std::string::npos) ? line.substr(bar + 1) : rurl;
                    ImGui::PushID(idx + 9800);
                    if (draw_sec_button(rlbl.c_str(), ImVec2(-1, 30.0f), false, accent)) {
                        strncpy_s(g_popConnUrl, sizeof(g_popConnUrl), rurl.c_str(), _TRUNCATE);
                        if (ctx->on_do_connect && g_popName[0]) {
                            persistPopIdentity();
                            ctx->on_do_connect(rurl.c_str(), g_popConnPw, g_popName);
                            g_popShowColorWheel = false;
                            close_popup();
                        }
                    }
                    ImGui::PopID();
                    idx++;
                }
            }
        } else {
            // Local Host toggle switch row (Mockup 3)
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("Local Host automatico (servidor + tunel)");
            {
                float avail = ImGui::GetContentRegionAvail().x;
                if (avail > 40.0f) ImGui::SameLine(ImGui::GetCursorPosX() + avail - 36.0f);
                else ImGui::SameLine();
                draw_toggle_switch("##pop_lh_sw", &g_popLocalHost, accent);
            }
            if (!g_popLocalHost) {
                ImGui::Spacing();
                ImGui::TextDisabled("Endereco do servidor (ws:// ou wss://)");
                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
                ImGui::SetNextItemWidth(-1);
                ImGui::InputTextWithHint("##pop_hurl", "wss://seu-servidor:8787", g_popHostUrl, sizeof(g_popHostUrl));
                ImGui::PopStyleVar();
            }
            ImGui::Spacing();
            ImGui::TextDisabled("Senha da sala");
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
            ImGui::SetNextItemWidth(-1);
            if (g_popFocusInput) { ImGui::SetKeyboardFocusHere(); g_popFocusInput = false; }
            bool entH = ImGui::InputText("##pop_hpw", g_popHostPw, sizeof(g_popHostPw), ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
            if (g_popShowOwner) {
                ImGui::Spacing();
                ImGui::TextDisabled("Senha do servidor (FLIM_PASSWORD)");
                ImGui::SetNextItemWidth(-1);
                ImGui::InputText("##pop_hown", g_popHostOwner, sizeof(g_popHostOwner), ImGuiInputTextFlags_Password);
            }
            ImGui::PopStyleVar();
            ImGui::Spacing();

            if (!g_popErrMsg.empty()) {
                ImGui::TextColored(ImVec4(0.95f, 0.48f, 0.48f, 1.0f), "%s", g_popErrMsg.c_str());
                ImGui::Spacing();
            }

            if (draw_cta_button("Criar Sala##go", accent, ImVec2(-1, 34.0f)) || entH) {
                if (!g_popName[0]) g_popErrMsg = "Digite seu nome.";
                else if (!g_popHostPw[0]) g_popErrMsg = "Defina uma senha para a sala.";
                else if (!g_popLocalHost && !g_popHostUrl[0]) g_popErrMsg = "Informe o endereco do servidor.";
                else {
                    persistPopIdentity();
                    if (ctx->on_do_host) ctx->on_do_host(g_popLocalHost ? 1 : 0, g_popHostUrl, g_popHostPw, g_popShowOwner ? g_popHostOwner : "", g_popName);
                    SecureZeroMemory(g_popHostPw, sizeof(g_popHostPw));
                    SecureZeroMemory(g_popHostOwner, sizeof(g_popHostOwner));
                    g_popShowColorWheel = false;
                    close_popup();
                }
            }
        }
    } else if (kind == FLIM_POP_HOSTED) {
        std::string txt = !body.empty() ? body : (ctx->hostedLink ? ctx->hostedLink : "");
        std::string sessVal, linkVal, passVal;
        {
            size_t pos = 0;
            while (pos < txt.size()) {
                size_t nl = txt.find('\n', pos);
                std::string line = (nl == std::string::npos) ? txt.substr(pos) : txt.substr(pos, nl - pos);
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
                if (line.rfind("Session:", 0) == 0) {
                    sessVal = line.substr(8);
                    while (!sessVal.empty() && sessVal.front() == ' ') sessVal.erase(sessVal.begin());
                } else if (line.rfind("Link:", 0) == 0) {
                    linkVal = line.substr(5);
                    while (!linkVal.empty() && linkVal.front() == ' ') linkVal.erase(linkVal.begin());
                } else if (line.rfind("Password:", 0) == 0) {
                    passVal = line.substr(9);
                    while (!passVal.empty() && passVal.front() == ' ') passVal.erase(passVal.begin());
                }
                if (nl == std::string::npos) break;
                pos = nl + 1;
            }
        }
        if (linkVal.empty() && passVal.empty()) {
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
            ImGui::BeginChild("##hosted_box", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
            ImGui::TextWrapped("%s", txt.c_str());
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::Spacing();
            float halfW = (ImGui::GetContentRegionAvail().x - 8.0f) * 0.5f;
            if (draw_cta_button("Copiar link", accent, ImVec2(halfW, 32.0f))) {
                copy_utf8_to_clipboard(txt);
                g_popCopiedMsg = "Copiado para a area de transferencia!";
                g_popCopiedUntil = now64 + 2500;
            }
            ImGui::SameLine(0, 8.0f);
            if (draw_sec_button("Fechar", ImVec2(halfW, 32.0f), false, accent)) close_popup();
        } else {
            auto drawCopyRow = [&](const char *label, const char *idSuffix, const std::string &val, const char *btnText, const char *copiedFeedback, bool primaryBtn) {
                ImGui::TextDisabled("%s", label);
                float btnW = 112.0f;
                float fieldW = ImGui::GetContentRegionAvail().x - btnW - 8.0f;
                if (fieldW < 100.0f) fieldW = 100.0f;
                char buf[512];
                strncpy_s(buf, sizeof(buf), val.c_str(), _TRUNCATE);
                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
                ImGui::SetNextItemWidth(fieldW);
                ImGui::InputText(idSuffix, buf, sizeof(buf), ImGuiInputTextFlags_ReadOnly);
                ImGui::PopStyleVar();
                ImGui::SameLine(0, 8.0f);
                bool clicked = primaryBtn
                    ? draw_cta_button(btnText, accent, ImVec2(btnW, 28.0f))
                    : draw_sec_button(btnText, ImVec2(btnW, 28.0f), false, accent);
                if (clicked) {
                    copy_utf8_to_clipboard(val);
                    g_popCopiedMsg = copiedFeedback;
                    g_popCopiedUntil = now64 + 2500;
                }
            };
            if (!sessVal.empty()) {
                ImGui::TextDisabled("Sala #%s", sessVal.c_str());
                ImGui::Spacing();
            }
            if (!linkVal.empty()) {
                drawCopyRow("Link da sala", "##hosted_link_ro", linkVal, "Copiar link", "Link copiado!", true);
                ImGui::Spacing();
            }
            if (!passVal.empty()) {
                drawCopyRow("Senha da sala", "##hosted_pw_ro", passVal, "Copiar senha", "Senha copiada!", false);
                ImGui::Spacing();
            }
            // Show active short invite code if one exists
            for (const auto &iv : st.invites) {
                int rem = iv.leftSec - (int)((now64 >= iv.receivedAt) ? ((now64 - iv.receivedAt) / 1000) : 0);
                if (rem <= 0) continue;
                std::string disp = iv.code.size() == 6 ? (iv.code.substr(0, 3) + "-" + iv.code.substr(3)) : iv.code;
                drawCopyRow("Convite curto", "##hosted_inv_ro", disp, "Copiar codigo", "Codigo copiado!", false);
                ImGui::Spacing();
                break;
            }
            float halfW = (ImGui::GetContentRegionAvail().x - 8.0f) * 0.5f;
            if (draw_sec_button("Copiar tudo", ImVec2(halfW, 30.0f), false, accent)) {
                copy_utf8_to_clipboard(txt);
                g_popCopiedMsg = "Tudo copiado!";
                g_popCopiedUntil = now64 + 2500;
            }
            ImGui::SameLine(0, 8.0f);
            if (draw_sec_button("Fechar", ImVec2(halfW, 30.0f), false, accent)) close_popup();
        }
        if (!g_popCopiedMsg.empty() && now64 < g_popCopiedUntil) {
            ImGui::Spacing();
            ImGui::TextColored(ImVec4(0.45f, 0.88f, 0.58f, 1.0f), "%s", g_popCopiedMsg.c_str());
        }
    } else if (kind == FLIM_POP_DISCONNECT) {
        ImGui::TextWrapped("Desconectar da sessao atual? Seu projeto no FL Studio permanece intacto.");
        ImGui::Spacing();
        float halfW = (ImGui::GetContentRegionAvail().x - 8.0f) * 0.5f;
        if (draw_danger_button("Desconectar", ImVec2(halfW, 32.0f))) {
            if (ctx->on_do_disconnect) ctx->on_do_disconnect();
            close_popup();
        }
        ImGui::SameLine(0, 8.0f);
        if (draw_sec_button("Cancelar", ImVec2(halfW, 32.0f), false, accent)) close_popup();
    } else if (kind == FLIM_POP_ALERT) {
        ImGui::TextWrapped("%s", body.c_str());
        ImGui::Spacing();
        if (draw_cta_button("OK", accent, ImVec2(-1, 32.0f))) close_popup();
    } else if (kind == FLIM_POP_ACCESS_REQ) {
        ImVec4 reqCol = accent;
        for (const auto &pr : peers) if (pr.id == extra1) { reqCol = parse_hex_color(pr.color, accent); break; }
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 10.0f));
        ImGui::BeginChild("##req_card", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
        ImVec2 cMin = ImGui::GetWindowPos();
        ImVec2 cSz  = ImGui::GetWindowSize();
        ImGui::GetWindowDrawList()->AddRectFilled(
            ImVec2(cMin.x + 1.0f, cMin.y + 3.0f), ImVec2(cMin.x + 4.5f, cMin.y + cSz.y - 3.0f),
            ImGui::ColorConvertFloat4ToU32(reqCol), 2.0f);
        ImGui::TextWrapped("%s", !body.empty() ? body.c_str() : "Um participante pediu acesso a sua zona travada.");
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::Spacing();
        float halfW = (ImGui::GetContentRegionAvail().x - 8.0f) * 0.5f;
        if (draw_cta_button("Liberar", accent, ImVec2(halfW, 32.0f))) {
            send_coop(ctx, "{\"t\":\"coop\",\"action\":\"zone.release\",\"data\":{\"id\":" + std::to_string(id1) + "}}");
            close_popup();
        }
        ImGui::SameLine(0, 8.0f);
        if (draw_sec_button("Recusar", ImVec2(halfW, 32.0f), false, accent)) {
            send_coop(ctx, "{\"t\":\"coop\",\"action\":\"zone.deny_access\",\"data\":{\"id\":" + std::to_string(id1) +
                      ",\"targetId\":\"" + json_escape(extra1.c_str()) + "\"}}");
            close_popup();
        }
    } else if (kind == FLIM_POP_VST_CHECK) {
        bool anyMissing = (ctx->localMissingVsts && ctx->localMissingVsts[0]) || !st.missingVsts.empty();
        std::string firstPlugin, firstUser;
        if (!anyMissing) {
            draw_status_pill("Todos os plugins disponiveis na sala", ImVec4(0.32f, 0.84f, 0.50f, 1.0f), 26.0f);
        } else {
            if (ctx->localMissingVsts && ctx->localMissingVsts[0]) {
                firstPlugin = ctx->localMissingVsts;
                firstUser = ctx->myName ? ctx->myName : "Voce";
                draw_dot(ImVec4(0.95f, 0.72f, 0.28f, 1.0f), 4.0f, 18.0f);
                ImGui::SameLine(0, 6.0f);
                ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.35f, 1.0f), "Faltando no seu PC");
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 8.0f));
                ImGui::BeginChild("##vst_me", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
                ImGui::TextWrapped("%s", ctx->localMissingVsts);
                ImGui::EndChild();
                ImGui::PopStyleVar();
                ImGui::Spacing();
            }
            for (size_t mi = 0; mi < st.missingVsts.size(); mi++) {
                const auto &mv = st.missingVsts[mi];
                if (ctx->myId && mv.userId == ctx->myId) continue;
                ImGui::PushID((int)mi + 9400);
                draw_dot(ImVec4(0.95f, 0.65f, 0.32f, 1.0f), 4.0f, 18.0f);
                ImGui::SameLine(0, 6.0f);
                ImGui::TextColored(ImVec4(0.95f, 0.72f, 0.38f, 1.0f), "%d plugin(s) faltando para %s", (int)mv.plugins.size(), mv.by.c_str());
                for (size_t pi = 0; pi < mv.plugins.size(); pi++) {
                    if (firstPlugin.empty()) { firstPlugin = mv.plugins[pi]; firstUser = mv.by; }
                    ImGui::PushID((int)pi);
                    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 7.0f));
                    ImGui::BeginChild("##vst_item", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border | ImGuiChildFlags_AlwaysUseWindowPadding);
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted(mv.plugins[pi].c_str());
                    if (ctx->netState == 2) {
                        float avail = ImGui::GetContentRegionAvail().x;
                        if (avail > 118.0f) ImGui::SameLine(ImGui::GetCursorPosX() + avail - 114.0f);
                        else ImGui::SameLine();
                        if (draw_amber_button("Sugerir Bounce", ImVec2(114.0f, 24.0f))) {
                            send_coop(ctx, "{\"t\":\"coop\",\"action\":\"vst.suggest_bounce\",\"data\":{\"plugin\":\"" +
                                      json_escape(mv.plugins[pi].c_str()) + "\",\"forUser\":\"" + json_escape(mv.by.c_str()) + "\"}}");
                            close_popup();
                        }
                    }
                    ImGui::EndChild();
                    ImGui::PopStyleVar();
                    ImGui::PopID();
                }
                ImGui::PopID();
                ImGui::Spacing();
            }
        }
        ImGui::Spacing();
        if (anyMissing && ctx->netState == 2 && !firstPlugin.empty()) {
            float halfW = (ImGui::GetContentRegionAvail().x - 8.0f) * 0.5f;
            if (draw_amber_button("Sugerir Bounce", ImVec2(halfW, 32.0f))) {
                send_coop(ctx, "{\"t\":\"coop\",\"action\":\"vst.suggest_bounce\",\"data\":{\"plugin\":\"" +
                          json_escape(firstPlugin.c_str()) + "\",\"forUser\":\"" + json_escape(firstUser.c_str()) + "\"}}");
                close_popup();
            }
            ImGui::SameLine(0, 8.0f);
            if (draw_sec_button("Fechar", ImVec2(halfW, 32.0f), false, accent)) close_popup();
        } else {
            if (draw_sec_button("Fechar", ImVec2(-1, 32.0f), false, accent)) close_popup();
        }
    } else if (kind == FLIM_POP_RESTORE_CP) {
        ImGui::TextWrapped("Restaurar o checkpoint para toda a sala?\n%s", body.c_str());
        if (!extra1.empty()) {
            ImGui::Spacing();
            ImGui::TextDisabled("Resumo: %s", extra1.c_str());
        }
        ImGui::Spacing();
        float halfW = (ImGui::GetContentRegionAvail().x - 8.0f) * 0.5f;
        if (draw_cta_button("Confirmar restauracao", accent, ImVec2(halfW, 32.0f))) {
            if (ctx->on_restore_checkpoint) ctx->on_restore_checkpoint(id1);
            close_popup();
        }
        ImGui::SameLine(0, 8.0f);
        if (draw_sec_button("Cancelar", ImVec2(halfW, 32.0f), false, accent)) close_popup();
    } else if (kind == FLIM_POP_CTX_MENU) {
        if (ctx->netState == 2 && !peers.empty()) {
            draw_section_label("PARTICIPANTES");
            ImGui::Spacing();
            for (const auto &pr : peers) {
                ImVec4 col = parse_hex_color(pr.color, accent);
                draw_dot(col, 3.5f, 18.0f);
                ImGui::SameLine(0, 6.0f);
                ImGui::TextColored(col, "%s%s", pr.name.c_str(), pr.role == "leader" ? " (host)" : "");
            }
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();
        }
        if (ctx->netState == 0) {
            if (draw_sec_button("Conectar a uma sala...", ImVec2(-1, 30.0f), false, accent)) {
                flim_imgui_open_popup(FLIM_POP_CONNECT, "flcoop · Conectar", "", "", 0);
            }
            if (draw_sec_button("Criar / Hostear sala...", ImVec2(-1, 30.0f), false, accent)) {
                flim_imgui_open_popup(FLIM_POP_HOST, "flcoop · Criar Sala", "", "", 0);
            }
        } else {
            if (ctx->hostedLink && ctx->hostedLink[0]) {
                if (draw_sec_button("Ver / copiar link da sala", ImVec2(-1, 30.0f), false, accent)) {
                    flim_imgui_open_popup(FLIM_POP_HOSTED, "Link da Sala", ctx->hostedLink, "", 0);
                }
            }
            if (draw_sec_button("Acoes Rapidas (Ctrl+K)", ImVec2(-1, 30.0f), false, accent)) {
                flim_imgui_open_popup(FLIM_POP_CMD_PALETTE, "Acoes Rapidas (Ctrl+K)", "", "", 0);
            }
            if (draw_sec_button("Raio-X de Plugins (VST Check)", ImVec2(-1, 30.0f), false, accent)) {
                flim_imgui_open_popup(FLIM_POP_VST_CHECK, "Plugins Faltando", "", "", 0);
            }
            if (draw_danger_button("Desconectar", ImVec2(-1, 30.0f))) {
                flim_imgui_open_popup(FLIM_POP_DISCONNECT, "Desconectar", "", "", 0);
            }
        }
        if (draw_sec_button("Abrir logs do engine", ImVec2(-1, 30.0f), false, accent)) {
            if (ctx->on_open_logs) ctx->on_open_logs();
            close_popup();
        }
    } else if (kind == FLIM_POP_CMD_PALETTE) {
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 6.0f));
        ImGui::SetNextItemWidth(-1);
        if (g_popFocusInput) { ImGui::SetKeyboardFocusHere(); g_popFocusInput = false; }
        ImGui::InputTextWithHint("##cmd_q", "Filtrar acao (checkpoint, zip, sync, foco, vst, pin)...", g_popCmdSearch, sizeof(g_popCmdSearch));
        ImGui::PopStyleVar();
        ImGui::Spacing();
        auto matchCmd = [&](const char *lbl) -> bool {
            if (!g_popCmdSearch[0]) return true;
            return contains_icase(lbl, g_popCmdSearch);
        };
        if (ctx->netState == 2) {
            if (matchCmd("Salvar Checkpoint agora") && draw_sec_button("Salvar Checkpoint agora", ImVec2(-1, 30.0f), false, accent)) {
                if (ctx->on_save_checkpoint) ctx->on_save_checkpoint("Checkpoint rapido");
                close_popup();
            }
            if (matchCmd("Exportar Projeto Completo (.zip)") && draw_sec_button("Exportar Projeto Completo (.zip)", ImVec2(-1, 30.0f), false, accent)) {
                if (ctx->on_export_zip) ctx->on_export_zip();
                close_popup();
            }
            if (matchCmd("Ressincronizar sessao agora") && draw_sec_button("Ressincronizar sessao agora", ImVec2(-1, 30.0f), false, accent)) {
                deferredAct = FLIM_ACT_RESYNC_NOW;
                close_popup();
            }
            if (matchCmd("Alternar Sync Play") && draw_sec_button("Alternar Sync Play", ImVec2(-1, 30.0f), false, accent)) {
                int nextSp = (st.syncPlay || (ctx->syncPlayEnabled && *ctx->syncPlayEnabled)) ? 0 : 1;
                if (ctx->syncPlayEnabled) *ctx->syncPlayEnabled = nextSp;
                if (ctx->on_toggle_sync_play) ctx->on_toggle_sync_play(nextSp);
                close_popup();
            }
            if (matchCmd("Alternar Modo Foco") && draw_sec_button("Alternar Modo Foco", ImVec2(-1, 30.0f), false, accent)) {
                int nextVm = (ctx->visualMode && *ctx->visualMode == 2) ? 0 : 2;
                if (ctx->visualMode) *ctx->visualMode = nextVm;
                if (ctx->on_set_visual_mode) ctx->on_set_visual_mode(nextVm);
                close_popup();
            }
            if (matchCmd("Travar Pattern atual (Zona)") && draw_sec_button("Travar Pattern atual (Zona)", ImVec2(-1, 30.0f), false, accent)) {
                deferredAct = FLIM_ACT_CLAIM_CUR;
                close_popup();
            }
            if (matchCmd("Nova Sticky Note / Pin (Ctrl+Alt+N)") && draw_sec_button("Nova Sticky Note / Pin (Ctrl+Alt+N)", ImVec2(-1, 30.0f), false, accent)) {
                deferredAct = FLIM_ACT_STICKY_NOTE;
                close_popup();
            }
            if (matchCmd("Cursor Chat rapido") && draw_sec_button("Cursor Chat rapido", ImVec2(-1, 30.0f), false, accent)) {
                deferredAct = FLIM_ACT_CURSOR_CHAT;
                close_popup();
            }
            if (matchCmd("Raio-X de Plugins (VST Check)") && draw_sec_button("Raio-X de Plugins (VST Check)", ImVec2(-1, 30.0f), false, accent)) {
                flim_imgui_open_popup(FLIM_POP_VST_CHECK, "Plugins Faltando", "", "", 0);
            }
            if (matchCmd("Ver / copiar link da sala") && ctx->hostedLink && ctx->hostedLink[0] &&
                draw_sec_button("Ver / copiar link da sala", ImVec2(-1, 30.0f), false, accent)) {
                flim_imgui_open_popup(FLIM_POP_HOSTED, "Link da Sala", ctx->hostedLink, "", 0);
            }
        } else {
            if (matchCmd("Conectar / Criar Sala") && draw_cta_button("Conectar / Criar Sala", accent, ImVec2(-1, 32.0f))) {
                flim_imgui_open_popup(FLIM_POP_CONNECT, "flcoop · Conectar", "", "", 0);
            }
        }
    }

    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    ImGui::End();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
}

// ---------------- Render HUD + 5 Tabs ----------------
extern "C" int flim_imgui_render(const FlimImGuiCtx *ctx) {
    if (!g_initOk || !ctx || g_inRender || g_curW <= 0 || g_curH <= 0) return FLIM_ACT_NONE;
    if (g_deviceLost || !g_rtv || !g_swap || !g_d3dCtx) {
        if (!recreate_dx11_device() || !g_rtv) return FLIM_ACT_NONE;
    }

    g_inRender = 1;
    int deferredAct = FLIM_ACT_NONE;
    g_hdrBtnCount = 0;

    if (g_resetUiPending.exchange(0, std::memory_order_acq_rel)) {
        g_lastChatCount = 0;
        g_hkCapturing = -1;
        g_confirmAction.clear();
        g_confirmTargetId.clear();
        g_confirmUntil = 0;
    }

    if (!g_profLoaded) {
        strncpy_s(g_profName, sizeof(g_profName), ctx->myName ? ctx->myName : "", _TRUNCATE);
        trim_utf8_max_cp(g_profName, FLIM_NAME_MAX);
        if (ctx->myColorRgb) {
            g_profCol[0] = GetRValue(*ctx->myColorRgb) / 255.0f;
            g_profCol[1] = GetGValue(*ctx->myColorRgb) / 255.0f;
            g_profCol[2] = GetBValue(*ctx->myColorRgb) / 255.0f;
        }
        g_profLoaded = true;
    }

    refresh_cached_state(ctx);
    ULONGLONG now64 = GetTickCount64();

    if ((int)g_ovCache.chat.size() > g_lastChatCount) {
        g_lastChatCount = (int)g_ovCache.chat.size();
        g_chatScrollBottom = true;
    }

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2((float)g_curW, (float)g_curH));
    ImGuiWindowFlags wflags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                              ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                              ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar;
    if (flim_imgui_has_popup()) {
        wflags |= ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoBringToFrontOnFocus;
    }

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ctx->expanded ? ImVec2(14.0f, 10.0f) : ImVec2(10.0f, 6.0f));
    ImGui::Begin("##flim_hud", nullptr, wflags);

    render_header(ctx, g_peersCache, deferredAct);

    if (ctx->expanded) {
        ImVec4 accent = get_accent_color(ctx, g_peersCache);
        ImGui::GetStyle().Colors[ImGuiCol_CheckMark]     = accent;
        ImGui::GetStyle().Colors[ImGuiCol_PlotHistogram] = accent;

        // Ctrl+K opens Quick Actions palette inside HUD
        if (ImGui::GetIO().KeyCtrl && !ImGui::GetIO().KeyAlt && ImGui::IsKeyPressed(ImGuiKey_K) && !flim_imgui_has_popup()) {
            flim_imgui_open_popup(FLIM_POP_CMD_PALETTE, "Acoes Rapidas (Ctrl+K)", "", "", 0);
        }
        ImGui::Spacing();

        // 5 Underline Tabs (Option 1 Mockup): STATUS | CHAT | VOTACAO | HISTORICO | CONFIG
        static const char *tabNames[5] = { "STATUS", "CHAT", "VOTACAO", "HISTORICO", "CONFIG" };
        if (draw_underline_tabs(tabNames, 5, g_activeTab, accent, true)) {
            if (g_activeTab != 4) g_hkCapturing = -1;
            if (g_activeTab != 0) { g_confirmAction.clear(); g_confirmTargetId.clear(); }
        }
        if (g_activeTab != 4) g_hkCapturing = -1;
        ImGui::Spacing();

        render_banners(ctx, g_ovCache);

        if      (g_activeTab == 0) render_tab_status(ctx, g_ovCache, g_peersCache, now64, deferredAct);
        else if (g_activeTab == 1) render_tab_chat(ctx, g_ovCache, g_peersCache);
        else if (g_activeTab == 2) render_tab_votacao(ctx, g_ovCache, g_peersCache, now64);
        else if (g_activeTab == 3) render_tab_historico(ctx, g_ovCache, g_peersCache, now64);
        else if (g_activeTab == 4) render_tab_config(ctx, now64);
    }

    ImGui::End();
    ImGui::PopStyleVar();

    render_unified_popups(ctx, g_ovCache, g_peersCache, now64, deferredAct);

    ImGui::Render();
    const float clearClr[4] = { 0.110f, 0.129f, 0.153f, 1.0f }; // #1C2127 (Option 1)
    g_d3dCtx->OMSetRenderTargets(1, &g_rtv, nullptr);
    g_d3dCtx->ClearRenderTargetView(g_rtv, clearClr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    HRESULT hr = g_swap->Present(0, 0);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        g_deviceLost = true;
    }

    g_inRender = 0;
    return deferredAct;
}
