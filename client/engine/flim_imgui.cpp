// C++ + Dear ImGui (DirectX 11) HUD & 5-tab collaborative overlay for flim (ImKit monochrome style):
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

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// ---------------- DirectX 11 & Font state ----------------
static ID3D11Device           *g_d3dDev   = nullptr;
static ID3D11DeviceContext    *g_d3dCtx   = nullptr;
static IDXGISwapChain         *g_swap     = nullptr;
static ID3D11RenderTargetView *g_rtv      = nullptr;
static ImFont                 *g_fontReg  = nullptr;
static ImFont                 *g_fontBold = nullptr;
static ImFont                 *g_fontLg   = nullptr;
static int                     g_initOk   = 0;
static int                     g_inRender = 0;
static int                     g_curW     = 0;
static int                     g_curH     = 0;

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

struct OvClaimQueueEntry {
    std::string id;
    std::string name;
    std::string color;
};

struct OvClaim {
    std::string key;
    std::string label;
    std::string ownerId;
    std::string ownerName;
    std::string ownerColor;
    std::vector<OvClaimQueueEntry> queue;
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

struct OvState {
    std::vector<OvPoll>        polls;
    std::vector<OvChatMsg>     chat;
    std::vector<OvHistoryItem> history;
    std::vector<OvClaim>       claims;
    std::vector<OvMissingVst>  missingVsts;
    std::vector<OvStickyNote>  notes;
    std::vector<OvInvite>      invites;
    std::string catchup;
    int totalOps = 0;
    std::string notice;
    ULONGLONG noticeUntil = 0;
};

static std::mutex g_ovMtx;
static OvState    g_ov;

// UI-local widget state (UI thread only)
static int  g_activeTab         = 0; // 0=STATUS, 1=CHAT, 2=VOTACAO, 3=HISTORICO, 4=CONFIG

static char g_chatInput[240]    = "";
static int  g_lastChatCount     = 0;
static bool g_chatScrollBottom  = false;
static bool g_chatRefocus       = false;

static bool g_showNewPollForm   = false;
static char g_pollQuestion[128] = "";
static char g_pollOptA[48]      = "Sim";
static char g_pollOptB[48]      = "Nao";
static bool g_pollBlind         = true;
static int  g_pollDurIdx        = 1; // 0=30s, 1=45s, 2=60s, 3=Manual
static const int g_pollDurs[4]  = { 30, 45, 60, 0 };

static char  g_profName[64]     = "";
static bool  g_profLoaded       = false;
static float g_profCol[3]       = { 0.24f, 0.78f, 1.0f };
static std::string g_profSavedMsg;
static ULONGLONG   g_profSavedUntil = 0;

// Hotkey remapping capture in CONFIG tab (-1 = none, 0=HUD, 1=Chat, 2=Claim, 3=Note)
static int         g_hkCapturing    = -1;
static std::string g_hkSavedMsg;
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

static bool draw_pill_button(const char *label, bool active, ImVec2 size = ImVec2(0, 0)) {
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 12.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f, 5.0f));
    if (active) {
        ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.86f, 0.86f, 0.88f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.93f, 0.93f, 0.95f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(0.78f, 0.78f, 0.80f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text,          ImVec4(0.08f, 0.08f, 0.09f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border,        ImVec4(0.86f, 0.86f, 0.88f, 1.0f));
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.165f, 0.165f, 0.184f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.220f, 0.220f, 0.247f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(0.125f, 0.125f, 0.141f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text,          ImVec4(0.90f, 0.90f, 0.92f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border,        ImVec4(0.24f, 0.24f, 0.27f, 1.0f));
    }
    bool clicked = ImGui::Button(label, size);
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar(2);
    return clicked;
}

static void draw_section_header(const char *title) {
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 4.0f));
    ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.84f, 0.84f, 0.86f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.84f, 0.84f, 0.86f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(0.84f, 0.84f, 0.86f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text,          ImVec4(0.08f, 0.08f, 0.09f, 1.0f));
    if (g_fontBold) ImGui::PushFont(g_fontBold);
    ImGui::Button(title);
    if (g_fontBold) ImGui::PopFont();
    ImGui::PopStyleColor(4);
    ImGui::PopStyleVar(2);
}

// ---------------- Minimal safe JSON scanner ----------------
static void skip_ws(const char *&p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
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
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u':
                    if (p[1] && p[2] && p[3] && p[4]) {
                        char hx[5] = { p[1], p[2], p[3], p[4], 0 };
                        unsigned cp = (unsigned)strtoul(hx, nullptr, 16);
                        if (cp < 0x80) out.push_back((char)cp);
                        else if (cp < 0x800) {
                            out.push_back((char)(0xC0 | (cp >> 6)));
                            out.push_back((char)(0x80 | (cp & 0x3F)));
                        } else {
                            out.push_back((char)(0xE0 | (cp >> 12)));
                            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                            out.push_back((char)(0x80 | (cp & 0x3F)));
                        }
                        p += 4;
                    }
                    break;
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

static std::string save_export_file(const std::string &filename, const std::string &content) {
    wchar_t appData[MAX_PATH] = {0};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appData))) return "";
    std::wstring dir = std::wstring(appData) + L"\\flim";
    CreateDirectoryW(dir.c_str(), nullptr);
    dir += L"\\exports";
    CreateDirectoryW(dir.c_str(), nullptr);

    std::string safeName;
    for (char c : filename) {
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
            safeName.push_back('_');
        else safeName.push_back(c);
    }
    if (safeName.empty()) safeName = "flim-historico.md";

    int wlen = MultiByteToWideChar(CP_UTF8, 0, safeName.c_str(), -1, nullptr, 0);
    std::wstring wname((size_t)wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, safeName.c_str(), -1, &wname[0], wlen);
    if (!wname.empty() && wname.back() == 0) wname.pop_back();

    std::wstring full = dir + L"\\" + wname;
    HANDLE hf = CreateFileW(full.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(hf, content.data(), (DWORD)content.size(), &wr, nullptr);
        CloseHandle(hf);
    }
    copy_utf8_to_clipboard(content);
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

static void apply_flim_imkit_theme() {
    ImGuiStyle &s = ImGui::GetStyle();
    s.WindowPadding     = ImVec2(12, 8);
    s.FramePadding      = ImVec2(10, 5);
    s.ItemSpacing       = ImVec2(8, 7);
    s.ItemInnerSpacing  = ImVec2(6, 5);
    s.ScrollbarSize     = 8.0f;
    s.WindowRounding    = 0.0f;
    s.ChildRounding     = 8.0f;
    s.FrameRounding     = 6.0f;
    s.PopupRounding     = 8.0f;
    s.ScrollbarRounding = 6.0f;
    s.GrabRounding      = 6.0f;
    s.TabRounding       = 10.0f;
    s.WindowBorderSize  = 1.0f;
    s.ChildBorderSize   = 1.0f;
    s.FrameBorderSize   = 1.0f;

    ImVec4 *c = s.Colors;
    c[ImGuiCol_Text]                 = ImVec4(0.941f, 0.941f, 0.953f, 1.00f);
    c[ImGuiCol_TextDisabled]         = ImVec4(0.557f, 0.557f, 0.596f, 1.00f);
    c[ImGuiCol_WindowBg]             = ImVec4(0.086f, 0.086f, 0.094f, 1.00f);
    c[ImGuiCol_ChildBg]              = ImVec4(0.125f, 0.125f, 0.141f, 1.00f);
    c[ImGuiCol_PopupBg]              = ImVec4(0.118f, 0.118f, 0.133f, 0.98f);
    c[ImGuiCol_Border]               = ImVec4(0.200f, 0.200f, 0.227f, 1.00f);
    c[ImGuiCol_BorderShadow]         = ImVec4(0.000f, 0.000f, 0.000f, 0.00f);
    c[ImGuiCol_FrameBg]              = ImVec4(0.110f, 0.110f, 0.125f, 1.00f);
    c[ImGuiCol_FrameBgHovered]       = ImVec4(0.157f, 0.157f, 0.176f, 1.00f);
    c[ImGuiCol_FrameBgActive]        = ImVec4(0.196f, 0.196f, 0.220f, 1.00f);
    c[ImGuiCol_Button]               = ImVec4(0.157f, 0.157f, 0.176f, 1.00f);
    c[ImGuiCol_ButtonHovered]        = ImVec4(0.227f, 0.227f, 0.255f, 1.00f);
    c[ImGuiCol_ButtonActive]         = ImVec4(0.110f, 0.110f, 0.125f, 1.00f);
    c[ImGuiCol_Header]               = ImVec4(0.176f, 0.176f, 0.196f, 1.00f);
    c[ImGuiCol_HeaderHovered]        = ImVec4(0.235f, 0.235f, 0.263f, 1.00f);
    c[ImGuiCol_HeaderActive]         = ImVec4(0.275f, 0.275f, 0.306f, 1.00f);
    c[ImGuiCol_CheckMark]            = ImVec4(0.941f, 0.941f, 0.953f, 1.00f);
    c[ImGuiCol_SliderGrab]           = ImVec4(0.750f, 0.750f, 0.780f, 1.00f);
    c[ImGuiCol_SliderGrabActive]     = ImVec4(0.920f, 0.920f, 0.940f, 1.00f);
    c[ImGuiCol_Separator]            = ImVec4(0.196f, 0.196f, 0.220f, 1.00f);
    c[ImGuiCol_ScrollbarBg]          = ImVec4(0.086f, 0.086f, 0.094f, 0.60f);
    c[ImGuiCol_ScrollbarGrab]        = ImVec4(0.240f, 0.240f, 0.268f, 1.00f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.320f, 0.320f, 0.355f, 1.00f);
    c[ImGuiCol_ScrollbarGrabActive]  = ImVec4(0.420f, 0.420f, 0.460f, 1.00f);
    c[ImGuiCol_PlotHistogram]        = ImVec4(0.820f, 0.820f, 0.845f, 1.00f);
}

// ---------------- C API implementation ----------------
extern "C" int flim_imgui_init(HWND hwnd, int w, int h) {
    if (g_initOk) return 1;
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
    g_initOk = 1;
    return 1;
}

extern "C" void flim_imgui_shutdown(void) {
    if (!g_initOk) return;
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    cleanup_rtv();
    if (g_swap)   { g_swap->Release();   g_swap   = nullptr; }
    if (g_d3dCtx) { g_d3dCtx->Release(); g_d3dCtx = nullptr; }
    if (g_d3dDev) { g_d3dDev->Release(); g_d3dDev = nullptr; }
    g_fontReg = g_fontBold = g_fontLg = nullptr;
    g_initOk = 0;
}

extern "C" void flim_imgui_resize(int w, int h) {
    if (!g_initOk || !g_swap || w <= 0 || h <= 0 || g_inRender) return;
    if (w == g_curW && h == g_curH) return;
    cleanup_rtv();
    g_swap->ResizeBuffers(0, (UINT)w, (UINT)h, DXGI_FORMAT_UNKNOWN, 0);
    create_rtv();
    g_curW = w;
    g_curH = h;
}

extern "C" int flim_imgui_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!g_initOk || g_inRender) return 0;
    return ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp) ? 1 : 0;
}

extern "C" int flim_imgui_can_drag_header(int x, int y) {
    if (!g_initOk || y < 0 || y >= g_hdrHeight) return 0;
    for (int i = 0; i < g_hdrBtnCount; i++) {
        if (x >= g_hdrBtnRects[i].left && x <= g_hdrBtnRects[i].right &&
            y >= g_hdrBtnRects[i].top  && y <= g_hdrBtnRects[i].bottom) {
            return 0;
        }
    }
    return 1;
}

extern "C" void flim_imgui_reset_state(void) {
    std::lock_guard<std::mutex> lk(g_ovMtx);
    g_ov = OvState();
    g_lastChatCount = 0;
    g_hkCapturing = -1;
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
        } else if (key == "claims" && *p == '[') {
            p++;
            while (*p) {
                skip_ws(p); if (*p == ']') { p++; break; }
                if (*p == '{') {
                    p++;
                    OvClaim cl;
                    while (*p) {
                        skip_ws(p); if (*p == '}') { p++; break; }
                        std::string k; if (!parse_jstr(p, k)) break;
                        skip_ws(p); if (*p == ':') p++;
                        skip_ws(p);
                        if (k == "key") parse_jstr(p, cl.key);
                        else if (k == "label") parse_jstr(p, cl.label);
                        else if (k == "ownerId") parse_jstr(p, cl.ownerId);
                        else if (k == "ownerName") parse_jstr(p, cl.ownerName);
                        else if (k == "ownerColor") parse_jstr(p, cl.ownerColor);
                        else if (k == "queue" && *p == '[') {
                            p++;
                            while (*p) {
                                skip_ws(p); if (*p == ']') { p++; break; }
                                if (*p == '{') {
                                    p++;
                                    OvClaimQueueEntry qe;
                                    while (*p) {
                                        skip_ws(p); if (*p == '}') { p++; break; }
                                        std::string qk; if (!parse_jstr(p, qk)) break;
                                        skip_ws(p); if (*p == ':') p++;
                                        skip_ws(p);
                                        if (qk == "id") parse_jstr(p, qe.id);
                                        else if (qk == "name") parse_jstr(p, qe.name);
                                        else if (qk == "color") parse_jstr(p, qe.color);
                                        else skip_jval(p);
                                        skip_ws(p); if (*p == ',') p++;
                                    }
                                    if (!qe.name.empty()) cl.queue.push_back(std::move(qe));
                                } else skip_jval(p);
                                skip_ws(p); if (*p == ',') p++;
                            }
                        } else skip_jval(p);
                        skip_ws(p); if (*p == ',') p++;
                    }
                    if (!cl.key.empty()) next.claims.push_back(std::move(cl));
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
        } else {
            skip_jval(p);
        }
        skip_ws(p);
        if (*p == ',') p++;
    }

    std::lock_guard<std::mutex> lk(g_ovMtx);
    if (next.catchup.empty() && !g_ov.catchup.empty()) next.catchup = g_ov.catchup;
    next.notice = g_ov.notice;
    next.noticeUntil = g_ov.noticeUntil;
    g_ov = std::move(next);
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
    std::string saved = save_export_file(filename, content);
    std::lock_guard<std::mutex> lk(g_ovMtx);
    g_ov.notice = "Salvo em %APPDATA%\\flim\\exports\\" + saved + " (e copiado!)";
    g_ov.noticeUntil = GetTickCount64() + 6000;
}

// ---------------- Peer list parser for STATUS tab ----------------
struct PeerRow { std::string id, name, role, color; };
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

// ---------------- Render HUD + 5 Tabs ----------------
extern "C" int flim_imgui_render(const FlimImGuiCtx *ctx) {
    if (!g_initOk || !g_rtv || !ctx || g_inRender || g_curW <= 0 || g_curH <= 0) return FLIM_ACT_NONE;
    g_inRender = 1;
    int deferredAct = FLIM_ACT_NONE;
    g_hdrBtnCount = 0;

    if (!g_profLoaded) {
        strncpy_s(g_profName, sizeof(g_profName), ctx->myName ? ctx->myName : "", _TRUNCATE);
        if (ctx->myColorRgb) {
            g_profCol[0] = GetRValue(*ctx->myColorRgb) / 255.0f;
            g_profCol[1] = GetGValue(*ctx->myColorRgb) / 255.0f;
            g_profCol[2] = GetBValue(*ctx->myColorRgb) / 255.0f;
        }
        g_profLoaded = true;
    }

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2((float)g_curW, (float)g_curH));
    ImGuiWindowFlags wflags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                              ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                              ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ctx->expanded ? ImVec2(14.0f, 10.0f) : ImVec2(10.0f, 6.0f));
    ImGui::Begin("##flim_hud", nullptr, wflags);

    auto peers = parse_peers_json(ctx->peersJson);
    ULONGLONG now64 = GetTickCount64();

    // ---- Top Header Bar (entire non-button area is draggable via HTCAPTION) ----
    {
        float hdrTopY = ImGui::GetCursorPosY();
        if (g_fontLg) ImGui::PushFont(g_fontLg);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("flim");
        if (g_fontLg) ImGui::PopFont();
        if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) deferredAct = FLIM_ACT_OPEN_MENU;

        // Status indicator dot + compact status summary
        ImGui::SameLine(0, 10);
        ImVec2 dotPos = ImGui::GetCursorScreenPos();
        ImU32 dotCol = (ctx->netState == 2) ? IM_COL32(110, 215, 145, 255)
                     : (ctx->netState == 1) ? IM_COL32(235, 195, 95, 255)
                                            : IM_COL32(130, 130, 142, 255);
        ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(dotPos.x + 4.0f, dotPos.y + 11.0f), 3.5f, dotCol, 16);
        ImGui::Dummy(ImVec2(10.0f, 18.0f));
        ImGui::SameLine(0, 4);

        char stBuf[128];
        if (ctx->netState == 2) {
            int pc = (int)peers.size();
            if (ctx->pingMs >= 0)
                snprintf(stBuf, sizeof(stBuf), "%s · %d part. · %ldms",
                         ctx->isLeader ? "Host" : "Membro", pc > 0 ? pc : 1, ctx->pingMs);
            else
                snprintf(stBuf, sizeof(stBuf), "%s · %d part.",
                         ctx->isLeader ? "Host" : "Membro", pc > 0 ? pc : 1);
        } else {
            snprintf(stBuf, sizeof(stBuf), "%s", ctx->statusUtf8 ? ctx->statusUtf8 : "offline");
        }
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("%s", stBuf);
        if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) deferredAct = FLIM_ACT_OPEN_MENU;

        // Right-aligned action buttons: [Host] [Conectar/Sair] [Recolher/Expandir]
        float btnH = 24.0f;
        float wToggle = ctx->expanded ? 74.0f : 74.0f;
        float wConn   = (ctx->netState == 2 || ctx->netState == 1) ? 52.0f : 74.0f;
        float wHost   = (ctx->netState == 0) ? 50.0f : 0.0f;
        float rightEdge = (float)g_curW - (ctx->expanded ? 14.0f : 10.0f);
        float startX = rightEdge - wToggle - 6.0f - wConn - (wHost > 0 ? (wHost + 6.0f) : 0.0f);
        if (startX > ImGui::GetCursorPosX() + 6.0f) ImGui::SameLine(startX);
        else ImGui::SameLine();

        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f, 3.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f);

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

    // ---- Expanded 5-tab panel ----
    if (ctx->expanded) {
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        // 5 Pill Tabs: STATUS | CHAT | VOTACAO | HISTORICO | CONFIG
        static const char *tabNames[5] = { "STATUS", "CHAT", "VOTACAO", "HISTORICO", "CONFIG" };
        float availTabW = ImGui::GetContentRegionAvail().x;
        float gap = 8.0f;
        float tabW = (availTabW - gap * 4.0f) / 5.0f;
        for (int ti = 0; ti < 5; ti++) {
            if (ti > 0) ImGui::SameLine(0, gap);
            if (draw_pill_button(tabNames[ti], g_activeTab == ti, ImVec2(tabW, 28.0f))) {
                g_activeTab = ti;
                if (ti != 4) g_hkCapturing = -1;
            }
        }
        if (g_activeTab != 4) g_hkCapturing = -1;
        ImGui::Spacing();

        // U9 Lag-aware nudge banner
        if (ctx->lagNudgeActive && *ctx->lagNudgeActive) {
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.18f, 0.15f, 0.10f, 1.0f));
            ImGui::BeginChild("##u9_nudge", ImVec2(0, 30), ImGuiChildFlags_Border, ImGuiWindowFlags_NoScrollbar);
            ImGui::TextUnformatted("[!] Ping >150ms ha 10s: considere alternar turnos");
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

        OvState st;
        {
            std::lock_guard<std::mutex> lk(g_ovMtx);
            st = g_ov;
        }

        // U7 Claim conflict banner if another peer currently owns our active pattern
        if (ctx->netState == 2 && ctx->curPat >= 1) {
            std::string curKey = "pat:" + std::to_string(ctx->curPat);
            for (const auto &cl : st.claims) {
                if (cl.key == curKey && ctx->myId && cl.ownerId != ctx->myId) {
                    bool inQueue = false;
                    for (const auto &q : cl.queue) if (q.id == ctx->myId) inQueue = true;
                    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.15f, 0.16f, 0.19f, 1.0f));
                    ImGui::BeginChild("##u7_claim", ImVec2(0, 30), ImGuiChildFlags_Border, ImGuiWindowFlags_NoScrollbar);
                    ImVec4 ocol = parse_hex_color(cl.ownerColor, ImVec4(0.95f, 0.85f, 0.45f, 1.0f));
                    ImGui::Text("[CLAIM] %s em uso por ", cl.label.c_str());
                    ImGui::SameLine(0, 0);
                    ImGui::TextColored(ocol, "%s", cl.ownerName.c_str());
                    if (!cl.queue.empty()) {
                        ImGui::SameLine();
                        ImGui::TextDisabled("(fila: %d)", (int)cl.queue.size());
                    }
                    ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - 92);
                    if (ImGui::SmallButton(inQueue ? "Sair fila" : "Entrar fila")) {
                        send_coop(ctx, "{\"t\":\"coop\",\"action\":\"claim.toggle\",\"data\":{\"key\":\"" +
                                  json_escape(cl.key.c_str()) + "\",\"label\":\"" + json_escape(cl.label.c_str()) + "\"}}");
                    }
                    ImGui::EndChild();
                    ImGui::PopStyleColor();
                    break;
                }
            }
        }

        if ((int)st.chat.size() > g_lastChatCount) {
            g_lastChatCount = (int)st.chat.size();
            g_chatScrollBottom = true;
        }

        // ---------------- TAB 0: STATUS ----------------
        if (g_activeTab == 0) {
            ImGui::BeginChild("##tab_status", ImVec2(0, -24), false);

            if (!st.catchup.empty()) {
                ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.16f, 0.15f, 0.11f, 1.0f));
                ImGui::BeginChild("##catchup", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border);
                ImGui::TextColored(ImVec4(0.95f, 0.85f, 0.45f, 1.0f), "[RESUMO] %s", st.catchup.c_str());
                ImGui::EndChild();
                ImGui::PopStyleColor();
                ImGui::Spacing();
            }

            // Section: PARTICIPANTES
            draw_section_header("PARTICIPANTES");
            if (ctx->netState == 2 && ctx->isLeader) {
                ImGui::SameLine();
                if (draw_pill_button("Gerar convite curto", false)) {
                    send_coop(ctx, "{\"t\":\"coop\",\"action\":\"invite.create\",\"data\":{\"oneTime\":true,\"ttlSec\":300}}");
                }
                if (!g_invCopiedMsg.empty() && now64 < g_invCopiedUntil) {
                    ImGui::SameLine();
                    ImGui::TextColored(ImVec4(0.55f, 0.90f, 0.65f, 1.0f), "%s", g_invCopiedMsg.c_str());
                }
            }

            ImGui::BeginChild("##card_peers", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border);
            if (ctx->netState == 2 && !peers.empty()) {
                for (size_t pi = 0; pi < peers.size(); pi++) {
                    const auto &pr = peers[pi];
                    ImVec4 col = parse_hex_color(pr.color, ImVec4(0.82f, 0.84f, 0.88f, 1.0f));
                    bool isMe = (ctx->myId && pr.id == ctx->myId);
                    ImGui::PushID((int)pi + 200);
                    draw_avatar_circle(pr.name, col, 14.0f);
                    ImGui::SameLine(0, 10);
                    ImGui::BeginGroup();
                    if (g_fontBold) ImGui::PushFont(g_fontBold);
                    ImGui::TextColored(col, "%s", pr.name.c_str());
                    if (g_fontBold) ImGui::PopFont();
                    ImGui::SameLine();
                    ImGui::TextDisabled("%s", pr.role == "leader" ? (isMe ? "Host · voce" : "Host") : (isMe ? "Membro · voce" : "Membro"));
                    ImGui::EndGroup();

                    if (ctx->isLeader && !isMe) {
                        ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - 154);
                        if (ImGui::SmallButton("Passar host")) {
                            send_coop(ctx, "{\"t\":\"coop\",\"action\":\"host.transfer\",\"data\":{\"targetId\":\"" +
                                      json_escape(pr.id.c_str()) + "\"}}");
                        }
                        ImGui::SameLine(0, 6);
                        if (ImGui::SmallButton("Remover")) {
                            send_coop(ctx, "{\"t\":\"coop\",\"action\":\"peer.kick\",\"data\":{\"targetId\":\"" +
                                      json_escape(pr.id.c_str()) + "\"}}");
                        }
                    }
                    ImGui::PopID();
                }

                // Active short invites (host only)
                if (ctx->isLeader && !st.invites.empty()) {
                    bool anyInv = false;
                    for (const auto &iv : st.invites) {
                        int rem = iv.leftSec - (int)((now64 >= iv.receivedAt) ? ((now64 - iv.receivedAt) / 1000) : 0);
                        if (rem > 0) { anyInv = true; break; }
                    }
                    if (anyInv) {
                        ImGui::Separator();
                        for (size_t ii = 0; ii < st.invites.size(); ii++) {
                            const auto &iv = st.invites[ii];
                            int rem = iv.leftSec - (int)((now64 >= iv.receivedAt) ? ((now64 - iv.receivedAt) / 1000) : 0);
                            if (rem <= 0) continue;
                            std::string disp = iv.code.size() == 6 ? (iv.code.substr(0, 3) + "-" + iv.code.substr(3)) : iv.code;
                            ImGui::PushID((int)ii + 600);
                            ImGui::Text("Convite %s", disp.c_str());
                            ImGui::SameLine();
                            ImGui::TextDisabled("(%ds)", rem);
                            ImGui::SameLine();
                            if (ImGui::SmallButton("Copiar link")) {
                                std::string full = (ctx->baseLinkUrl && ctx->baseLinkUrl[0])
                                    ? (std::string(ctx->baseLinkUrl) + "/i/" + iv.code)
                                    : disp;
                                copy_utf8_to_clipboard(full);
                                g_invCopiedMsg = "Link copiado!";
                                g_invCopiedUntil = now64 + 3000;
                            }
                            ImGui::SameLine(0, 4);
                            if (ImGui::SmallButton("Copiar cod")) {
                                copy_utf8_to_clipboard(disp);
                                g_invCopiedMsg = "Codigo copiado!";
                                g_invCopiedUntil = now64 + 3000;
                            }
                            ImGui::SameLine(0, 4);
                            if (ImGui::SmallButton("x")) {
                                send_coop(ctx, "{\"t\":\"coop\",\"action\":\"invite.revoke\",\"data\":{\"code\":\"" +
                                          json_escape(iv.code.c_str()) + "\"}}");
                            }
                            ImGui::PopID();
                        }
                    }
                }
            } else {
                ImGui::TextDisabled("Offline. Clique em Conectar ou Host na barra superior.");
            }
            ImGui::EndChild();

            // Section: STICKY NOTES
            if (ctx->netState == 2) {
                ImGui::Spacing();
                draw_section_header("STICKY NOTES");
                if (ctx->showGridNotes) {
                    ImGui::SameLine();
                    bool showPins = (*ctx->showGridNotes != 0);
                    if (ImGui::Checkbox("Mostrar pins##grid_notes", &showPins)) {
                        *ctx->showGridNotes = showPins ? 1 : 0;
                        if (ctx->on_toggle_grid_notes) ctx->on_toggle_grid_notes(*ctx->showGridNotes);
                    }
                }

                if (st.notes.empty()) {
                    ImGui::BeginChild("##card_notes_empty", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border);
                    char hkN = (ctx->hkNote && *ctx->hkNote) ? *ctx->hkNote : 'N';
                    ImGui::TextDisabled("Nenhuma nota fixada. Use Ctrl+Alt+%c na Playlist ou Piano Roll.", hkN);
                    ImGui::EndChild();
                } else {
                    for (int ni = (int)st.notes.size() - 1; ni >= 0; ni--) {
                        const auto &nt = st.notes[ni];
                        ImGui::PushID(nt.id + 1200);
                        ImGui::BeginChild("##note_card", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border);
                        char loc[32];
                        if (nt.w == "pl") snprintf(loc, sizeof(loc), "PL c.%d", nt.x >= 0 ? (nt.x / 384 + 1) : 1);
                        else snprintf(loc, sizeof(loc), "Pat %d", nt.p);
                        ImVec4 ncol = parse_hex_color(nt.color, ImVec4(0.95f, 0.85f, 0.45f, 1.0f));
                        bool canDel = ctx->isLeader || (ctx->myId && nt.fromId == ctx->myId);
                        if (canDel) {
                            ImGui::PushTextWrapPos(ImGui::GetContentRegionAvail().x - 28.0f);
                            ImGui::TextUnformatted(nt.text.c_str());
                            ImGui::PopTextWrapPos();
                            ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - 22.0f);
                            if (ImGui::SmallButton("x")) {
                                send_coop(ctx, "{\"t\":\"coop\",\"action\":\"note.del\",\"data\":{\"id\":" +
                                          std::to_string(nt.id) + "}}");
                            }
                        } else {
                            ImGui::TextWrapped("%s", nt.text.c_str());
                        }
                        ImGui::TextColored(ncol, "%s", nt.by.c_str());
                        ImGui::SameLine();
                        ImGui::TextDisabled("· %s · %s", loc, nt.time.c_str());
                        ImGui::EndChild();
                        ImGui::PopID();
                    }
                }
            }

            // Section: CLAIMS ATIVOS
            if (ctx->netState == 2 && !st.claims.empty()) {
                ImGui::Spacing();
                draw_section_header("CLAIMS ATIVOS");
                ImGui::BeginChild("##card_claims", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border);
                for (size_t ci = 0; ci < st.claims.size(); ci++) {
                    const auto &cl = st.claims[ci];
                    bool isMine = (ctx->myId && cl.ownerId == ctx->myId);
                    bool inQ = false;
                    for (const auto &q : cl.queue) if (ctx->myId && q.id == ctx->myId) inQ = true;
                    ImGui::PushID((int)ci + 400);
                    ImVec4 ocol = parse_hex_color(cl.ownerColor, ImVec4(0.90f, 0.92f, 0.95f, 1.0f));
                    ImGui::Text("%s -> ", cl.label.c_str());
                    ImGui::SameLine(0, 0);
                    ImGui::TextColored(ocol, "%s", cl.ownerName.c_str());
                    if (!cl.queue.empty()) {
                        std::string qstr = " · fila: ";
                        for (size_t qi = 0; qi < cl.queue.size(); qi++) {
                            if (qi > 0) qstr += ", ";
                            qstr += cl.queue[qi].name;
                        }
                        ImGui::SameLine();
                        ImGui::TextDisabled("%s", qstr.c_str());
                    }
                    ImGui::SameLine();
                    const char *btn = isMine ? "Liberar" : (inQ ? "Sair fila" : "Fila");
                    if (ImGui::SmallButton(btn)) {
                        send_coop(ctx, "{\"t\":\"coop\",\"action\":\"claim.toggle\",\"data\":{\"key\":\"" +
                                  json_escape(cl.key.c_str()) + "\",\"label\":\"" + json_escape(cl.label.c_str()) + "\"}}");
                    }
                    ImGui::PopID();
                }
                ImGui::EndChild();
            }

            // Section: VSTS AUSENTES
            if (!st.missingVsts.empty() || (ctx->localMissingVsts && ctx->localMissingVsts[0])) {
                ImGui::Spacing();
                draw_section_header("VSTS AUSENTES");
                ImGui::BeginChild("##card_vsts", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border);
                std::string allMissing;
                if (ctx->localMissingVsts && ctx->localMissingVsts[0]) {
                    ImGui::TextWrapped("• [Voce] %s", ctx->localMissingVsts);
                    allMissing += ctx->localMissingVsts;
                }
                for (const auto &mv : st.missingVsts) {
                    if (ctx->myId && mv.userId == ctx->myId) continue;
                    std::string joined;
                    for (size_t i = 0; i < mv.plugins.size(); i++) {
                        if (i > 0) joined += ", ";
                        joined += mv.plugins[i];
                    }
                    ImGui::TextWrapped("• [%s] %s", mv.by.c_str(), joined.c_str());
                    if (!allMissing.empty()) allMissing += " | ";
                    allMissing += mv.by + ": " + joined;
                }
                if (ctx->netState == 2 && !allMissing.empty()) {
                    ImGui::Spacing();
                    if (ImGui::SmallButton("Enviar lista no chat")) {
                        send_coop(ctx, "{\"t\":\"coop\",\"action\":\"chat.send\",\"data\":{\"text\":\"[VSTs ausentes] " +
                                  json_escape(allMissing.c_str()) + "\"}}");
                    }
                }
                ImGui::EndChild();
            }

            ImGui::EndChild();
            ImGui::Separator();
            if (ctx->netState == 2 && ctx->pingMs >= 0)
                ImGui::TextDisabled("Sincronizacao: ativa · Ping %ld ms · %d edicoes", ctx->pingMs, st.totalOps);
            else if (ctx->netState == 2)
                ImGui::TextDisabled("Sincronizacao: ativa · %d edicoes", st.totalOps);
            else
                ImGui::TextDisabled("Sincronizacao: offline");
        }

        // ---------------- TAB 1: CHAT ----------------
        else if (g_activeTab == 1) {
            ImGui::BeginChild("##chat_feed", ImVec2(0, -56), false);
            if (st.chat.empty()) {
                ImGui::Spacing();
                ImGui::TextDisabled("Nenhuma mensagem ainda. Mande um oi para a sala!");
            } else {
                for (const auto &cm : st.chat) {
                    bool isMe = (ctx->myId && cm.fromId == ctx->myId);
                    ImVec4 authorCol = parse_hex_color(cm.color, ImVec4(0.88f, 0.90f, 0.94f, 1.0f));
                    ImGui::PushID(cm.id);

                    draw_avatar_circle(cm.by, authorCol, 13.0f);
                    ImGui::SameLine(0, 10);
                    ImGui::BeginGroup();
                    if (g_fontBold) ImGui::PushFont(g_fontBold);
                    ImGui::TextColored(authorCol, "%s", cm.by.c_str());
                    if (g_fontBold) ImGui::PopFont();
                    ImGui::SameLine(0, 8);
                    ImGui::TextDisabled("%s", cm.time.c_str());

                    ImGui::PushStyleColor(ImGuiCol_ChildBg, isMe ? ImVec4(0.165f, 0.165f, 0.184f, 1.0f) : ImVec4(0.129f, 0.129f, 0.145f, 1.0f));
                    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f);
                    ImGui::BeginChild("##msg_bubble", ImVec2(ImGui::GetContentRegionAvail().x - 6.0f, 0),
                                      ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border);
                    ImGui::TextWrapped("%s", cm.text.c_str());
                    ImGui::EndChild();
                    ImGui::PopStyleVar();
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

            // Bottom rounded input bar + automatic refocus after Enter
            ImGui::Spacing();
            float availW = ImGui::GetContentRegionAvail().x;
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 10.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f, 7.0f));
            if (g_chatRefocus) {
                ImGui::SetKeyboardFocusHere();
                g_chatRefocus = false;
            }
            ImGui::SetNextItemWidth(availW - 86.0f);
            bool enter = ImGui::InputTextWithHint("##chat_in", "Digite a mensagem...", g_chatInput, sizeof(g_chatInput),
                                                  ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::SameLine(0, 8);
            bool sendClick = ImGui::Button("Enviar", ImVec2(78.0f, 0));
            ImGui::PopStyleVar(2);

            if (enter || sendClick) {
                if (g_chatInput[0] && ctx->netState == 2) {
                    send_coop(ctx, "{\"t\":\"coop\",\"action\":\"chat.send\",\"data\":{\"text\":\"" +
                              json_escape(g_chatInput) + "\"}}");
                    g_chatInput[0] = 0;
                    g_chatScrollBottom = true;
                }
                if (enter) g_chatRefocus = true;
            }
            ImGui::TextDisabled("Chat sincronizado");
        }

        // ---------------- TAB 2: VOTACAO ----------------
        else if (g_activeTab == 2) {
            // Find most recent active poll (if any)
            int activePollIdx = -1;
            for (int pi = (int)st.polls.size() - 1; pi >= 0; pi--) {
                if (!st.polls[pi].closed) { activePollIdx = pi; break; }
            }

            ImGui::BeginChild("##tab_poll", ImVec2(0, -24), false);

            // Active poll hero card
            if (activePollIdx >= 0) {
                const OvPoll &pl = st.polls[activePollIdx];
                ImGui::PushID(pl.id);
                ImGui::BeginChild("##active_poll_card", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border);
                ImGui::TextDisabled("Enquete ativa%s", pl.blind ? " · voto anonimo" : "");
                if (g_fontLg) ImGui::PushFont(g_fontLg);
                ImGui::TextWrapped("%s", pl.question.c_str());
                if (g_fontLg) ImGui::PopFont();

                // Live countdown updated every second from receivedAt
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
                    // Header line: option label on left, votes + % on right
                    if (mine && g_fontBold) ImGui::PushFont(g_fontBold);
                    ImGui::Text("%s%s", mine ? "• " : "", pl.options[oi].c_str());
                    if (mine && g_fontBold) ImGui::PopFont();

                    char statTxt[48];
                    if (cnt >= 0) {
                        int pct = totalVotes > 0 ? (int)(frac * 100.0f + 0.5f) : 0;
                        snprintf(statTxt, sizeof(statTxt), "%d votos · %d%%", cnt, pct);
                    } else {
                        snprintf(statTxt, sizeof(statTxt), "%s", mine ? "seu voto" : "clique para votar");
                    }
                    float sw = ImGui::CalcTextSize(statTxt).x;
                    ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - sw);
                    ImGui::TextDisabled("%s", statTxt);

                    // Clickable horizontal progress bar
                    ImVec2 barPos = ImGui::GetCursorScreenPos();
                    float barW = ImGui::GetContentRegionAvail().x;
                    float barH = 12.0f;
                    if (ImGui::InvisibleButton("##vote_bar", ImVec2(barW, barH + 4.0f))) {
                        send_coop(ctx, "{\"t\":\"coop\",\"action\":\"poll.vote\",\"data\":{\"pollId\":" +
                                  std::to_string(pl.id) + ",\"optionIdx\":" + std::to_string(oi) + "}}");
                    }
                    bool hov = ImGui::IsItemHovered();
                    ImDrawList *dl = ImGui::GetWindowDrawList();
                    ImU32 trackCol = hov ? IM_COL32(62, 62, 70, 255) : IM_COL32(48, 48, 55, 255);
                    dl->AddRectFilled(barPos, ImVec2(barPos.x + barW, barPos.y + barH), trackCol, 6.0f);
                    float fillW = (cnt >= 0) ? (barW * frac) : (mine ? barW : 0.0f);
                    if (fillW > 2.0f) {
                        ImU32 fillCol = mine ? IM_COL32(230, 230, 236, 255) : IM_COL32(175, 175, 185, 255);
                        dl->AddRectFilled(barPos, ImVec2(barPos.x + fillW, barPos.y + barH), fillCol, 6.0f);
                    }
                    ImGui::Spacing();
                    ImGui::PopID();
                }

                ImGui::EndChild();
                ImGui::PopID();
                ImGui::Spacing();
            }

            // Action row: Criar enquete + | Encerrar enquete
            float halfW = (ImGui::GetContentRegionAvail().x - 10.0f) * 0.5f;
            if (draw_pill_button(g_showNewPollForm ? "Fechar formulario" : "Criar enquete +", !g_showNewPollForm, ImVec2(halfW, 32.0f))) {
                g_showNewPollForm = !g_showNewPollForm;
            }
            ImGui::SameLine(0, 10);
            if (activePollIdx < 0) ImGui::BeginDisabled();
            if (draw_pill_button("Encerrar enquete", false, ImVec2(halfW, 32.0f)) && activePollIdx >= 0) {
                send_coop(ctx, "{\"t\":\"coop\",\"action\":\"poll.close\",\"data\":{\"pollId\":" +
                          std::to_string(st.polls[activePollIdx].id) + "}}");
            }
            if (activePollIdx < 0) ImGui::EndDisabled();

            // Inline form to create a new poll
            if (g_showNewPollForm || activePollIdx < 0) {
                ImGui::Spacing();
                ImGui::BeginChild("##new_poll_form", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border);
                ImGui::TextDisabled("Nova enquete");
                ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
                ImGui::InputTextWithHint("##pq", "Pergunta da enquete...", g_pollQuestion, sizeof(g_pollQuestion));

                float optW = (ImGui::GetContentRegionAvail().x - 8.0f) * 0.5f;
                ImGui::SetNextItemWidth(optW);
                ImGui::InputTextWithHint("##poa", "Opcao A", g_pollOptA, sizeof(g_pollOptA));
                ImGui::SameLine(0, 8);
                ImGui::SetNextItemWidth(optW);
                ImGui::InputTextWithHint("##pob", "Opcao B", g_pollOptB, sizeof(g_pollOptB));

                ImGui::Checkbox("Voto anonimo", &g_pollBlind);
                ImGui::SameLine(0, 14);
                static const char *durLbls[4] = { "30s", "45s", "60s", "Manual" };
                ImGui::SetNextItemWidth(84);
                if (ImGui::BeginCombo("##pdur", durLbls[g_pollDurIdx])) {
                    for (int i = 0; i < 4; i++) {
                        if (ImGui::Selectable(durLbls[i], g_pollDurIdx == i)) g_pollDurIdx = i;
                    }
                    ImGui::EndCombo();
                }
                ImGui::SameLine();
                if (draw_pill_button("Lancar", true) && g_pollQuestion[0] && ctx->netState == 2) {
                    std::string msg = "{\"t\":\"coop\",\"action\":\"poll.create\",\"data\":{\"question\":\"" +
                        json_escape(g_pollQuestion) + "\",\"options\":[\"" +
                        json_escape(g_pollOptA[0] ? g_pollOptA : "Sim") + "\",\"" +
                        json_escape(g_pollOptB[0] ? g_pollOptB : "Nao") + "\"],\"blind\":" +
                        (g_pollBlind ? "true" : "false") + ",\"durationSec\":" + std::to_string(g_pollDurs[g_pollDurIdx]) + "}}";
                    send_coop(ctx, msg);
                    g_pollQuestion[0] = 0;
                    g_showNewPollForm = false;
                }
                ImGui::EndChild();
            }

            // Previous closed polls
            bool hasClosed = false;
            for (const auto &pl : st.polls) if (pl.closed) { hasClosed = true; break; }
            if (hasClosed) {
                ImGui::Spacing();
                ImGui::TextDisabled("Enquetes anteriores");
                for (int pi = (int)st.polls.size() - 1; pi >= 0; pi--) {
                    const OvPoll &pl = st.polls[pi];
                    if (!pl.closed) continue;
                    ImGui::PushID(pl.id + 5000);
                    ImGui::BeginChild("##closed_poll", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border);
                    ImGui::Text("%s", pl.question.c_str());
                    ImGui::SameLine();
                    ImGui::TextDisabled("(%d votos)", pl.votedCount);
                    for (size_t oi = 0; oi < pl.options.size(); oi++) {
                        if (oi > 0) ImGui::SameLine(0, 12);
                        int cnt = (!pl.counts.empty() && oi < pl.counts.size()) ? pl.counts[oi] : 0;
                        ImGui::TextDisabled("%s: %d", pl.options[oi].c_str(), cnt);
                    }
                    ImGui::EndChild();
                    ImGui::PopID();
                }
            }

            ImGui::EndChild();
            ImGui::Separator();
            if (activePollIdx >= 0)
                ImGui::TextDisabled("Total: %d votos · Visivel apenas para colaboradores", st.polls[activePollIdx].votedCount);
            else
                ImGui::TextDisabled("Nenhuma enquete ativa no momento");
        }

        // ---------------- TAB 3: HISTORICO ----------------
        else if (g_activeTab == 3) {
            if (g_fontBold) ImGui::PushFont(g_fontBold);
            ImGui::TextUnformatted("Historico · Log de eventos");
            if (g_fontBold) ImGui::PopFont();
            ImGui::TextDisabled("Registro de atividades da sessao - somente leitura");
            if (!st.notice.empty() && now64 < st.noticeUntil) {
                ImGui::TextColored(ImVec4(0.55f, 0.90f, 0.65f, 1.0f), "%s", st.notice.c_str());
            }
            ImGui::Spacing();

            ImGui::BeginChild("##hist_feed", ImVec2(0, -40), false);
            if (st.history.empty()) {
                ImGui::TextDisabled("Nenhum evento registrado ainda.");
            } else {
                for (int hi = (int)st.history.size() - 1; hi >= 0; hi--) {
                    const OvHistoryItem &ev = st.history[hi];
                    ImVec4 col = parse_hex_color(ev.color, ImVec4(0.88f, 0.90f, 0.94f, 1.0f));
                    ImGui::PushID(ev.id + 7000);
                    ImGui::BeginChild("##ev_card", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border);
                    if (g_fontBold) ImGui::PushFont(g_fontBold);
                    ImGui::TextColored(col, "%s", ev.by.c_str());
                    if (g_fontBold) ImGui::PopFont();
                    ImGui::SameLine(0, 6);
                    ImGui::TextWrapped("%s", ev.text.c_str());
                    ImGui::TextDisabled("%s", ev.time.c_str());
                    ImGui::EndChild();
                    ImGui::PopID();
                }
            }
            ImGui::EndChild();

            ImGui::Separator();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("Total: %d eventos · %d edicoes", (int)st.history.size(), st.totalOps);
            ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - 228);
            if (draw_pill_button("Atualizar", false)) send_coop(ctx, "{\"t\":\"coop\",\"action\":\"sync\"}");
            ImGui::SameLine(0, 6);
            if (draw_pill_button("Exportar Markdown", false)) send_coop(ctx, "{\"t\":\"coop\",\"action\":\"export\",\"data\":{\"format\":\"md\"}}");
        }

        // ---------------- TAB 4: CONFIG (Personalizar + Atalhos) ----------------
        else if (g_activeTab == 4) {
            ImGui::BeginChild("##tab_config", ImVec2(0, -18), false);

            // Section 1: Personalizar
            if (g_fontLg) ImGui::PushFont(g_fontLg);
            ImGui::TextUnformatted("Personalizar");
            if (g_fontLg) ImGui::PopFont();
            ImGui::TextDisabled("Ajuste seu nome e a cor exibida para todos na sala");
            ImGui::Spacing();

            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
            ImGui::InputTextWithHint("##pname", "Seu nome...", g_profName, sizeof(g_profName));
            ImGui::Spacing();

            // Large HSV Color Wheel with inner triangle (original ImGui PickerHueWheel)
            ImGui::SetNextItemWidth(205.0f);
            ImGuiColorEditFlags cf = ImGuiColorEditFlags_PickerHueWheel |
                                     ImGuiColorEditFlags_NoAlpha |
                                     ImGuiColorEditFlags_NoSidePreview |
                                     ImGuiColorEditFlags_NoInputs |
                                     ImGuiColorEditFlags_NoLabel;
            ImGui::ColorPicker3("##fl_wheel", g_profCol, cf);

            ImGui::SameLine(0, 18);
            ImGui::BeginGroup();
            int r8 = (int)(g_profCol[0] * 255.0f + 0.5f);
            int g8 = (int)(g_profCol[1] * 255.0f + 0.5f);
            int b8 = (int)(g_profCol[2] * 255.0f + 0.5f);
            ImVec4 previewCol(g_profCol[0], g_profCol[1], g_profCol[2], 1.0f);

            ImGui::TextDisabled("Cor selecionada:");
            ImGui::ColorButton("##sw", previewCol, ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoPicker, ImVec2(22, 22));
            ImGui::SameLine(0, 8);
            if (g_fontBold) ImGui::PushFont(g_fontBold);
            ImGui::AlignTextToFramePadding();
            ImGui::Text("#%02X%02X%02X", r8, g8, b8);
            if (g_fontBold) ImGui::PopFont();

            ImGui::Spacing();
            ImGui::TextDisabled("Preview:");
            ImGui::TextColored(previewCol, "[>] %s", g_profName[0] ? g_profName : "Voce");
            ImGui::TextColored(previewCol, "%s:", g_profName[0] ? g_profName : "Voce");
            ImGui::SameLine(0, 5);
            ImGui::TextUnformatted("olha esse 808");

            ImGui::Spacing();
            ImGui::Spacing();
            if (draw_pill_button("Aplicar", true, ImVec2(128.0f, 30.0f))) {
                COLORREF newRgb = RGB(r8, g8, b8);
                if (ctx->on_apply_profile) ctx->on_apply_profile(g_profName, newRgb);
                g_profSavedMsg = (ctx->netState == 2) ? "Aplicado!" : "Salvo!";
                g_profSavedUntil = now64 + 3000;
            }
            if (!g_profSavedMsg.empty() && now64 < g_profSavedUntil) {
                ImGui::TextColored(ImVec4(0.55f, 0.90f, 0.65f, 1.0f), "%s", g_profSavedMsg.c_str());
            }
            ImGui::EndGroup();

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();

            // Section 2: Atalhos
            char hHud   = (ctx->hkHud   && *ctx->hkHud)   ? *ctx->hkHud   : 'O';
            char hChat  = (ctx->hkChat  && *ctx->hkChat)  ? *ctx->hkChat  : 'T';
            char hClaim = (ctx->hkClaim && *ctx->hkClaim) ? *ctx->hkClaim : 'K';
            char hNote  = (ctx->hkNote  && *ctx->hkNote)  ? *ctx->hkNote  : 'N';

            if (g_hkCapturing >= 0 && g_hkCapturing < 4) {
                if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                    g_hkCapturing = -1;
                } else {
                    for (int k = 0; k < 26; k++) {
                        if (ImGui::IsKeyPressed((ImGuiKey)(ImGuiKey_A + k))) {
                            char picked = (char)('A' + k);
                            char *slots[4] = { &hHud, &hChat, &hClaim, &hNote };
                            char oldVal = *slots[g_hkCapturing];
                            for (int s = 0; s < 4; s++) {
                                if (s != g_hkCapturing && *slots[s] == picked) *slots[s] = oldVal;
                            }
                            *slots[g_hkCapturing] = picked;
                            if (ctx->hkHud)   *ctx->hkHud   = hHud;
                            if (ctx->hkChat)  *ctx->hkChat  = hChat;
                            if (ctx->hkClaim) *ctx->hkClaim = hClaim;
                            if (ctx->hkNote)  *ctx->hkNote  = hNote;
                            if (ctx->on_save_hotkeys) ctx->on_save_hotkeys(hHud, hChat, hClaim, hNote);
                            g_hkCapturing = -1;
                            g_hkSavedMsg = "Atalho salvo!";
                            g_hkSavedUntil = now64 + 3000;
                            break;
                        }
                    }
                }
            }

            if (g_fontLg) ImGui::PushFont(g_fontLg);
            ImGui::TextUnformatted("Atalhos");
            if (g_fontLg) ImGui::PopFont();
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            if (!g_hkSavedMsg.empty() && now64 < g_hkSavedUntil) {
                ImGui::TextColored(ImVec4(0.55f, 0.90f, 0.65f, 1.0f), "%s", g_hkSavedMsg.c_str());
            } else {
                ImGui::TextDisabled("Gerencie os atalhos de teclado da HUD");
            }
            ImGui::Spacing();

            auto drawShortcutRow = [&](int slotIdx, const char *comboTxt, const char *desc, bool editable) {
                ImGui::PushID(slotIdx + 900);
                ImGui::BeginChild("##hk_row", ImVec2(0, 38.0f), ImGuiChildFlags_Border, ImGuiWindowFlags_NoScrollbar);
                ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 8.0f);
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.09f, 0.09f, 0.10f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.09f, 0.09f, 0.10f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.09f, 0.09f, 0.10f, 1.0f));
                if (editable && g_hkCapturing == slotIdx) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.85f, 0.40f, 1.0f));
                    ImGui::Button("Aperte A-Z...", ImVec2(116.0f, 24.0f));
                    ImGui::PopStyleColor();
                } else {
                    ImGui::Button(comboTxt, ImVec2(116.0f, 24.0f));
                }
                ImGui::PopStyleColor(3);
                ImGui::PopStyleVar();

                ImGui::SameLine(0, 12);
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(desc);

                ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - 94.0f);
                if (editable) {
                    if (draw_pill_button(g_hkCapturing == slotIdx ? "Cancelar" : "Remapear", false, ImVec2(88.0f, 24.0f))) {
                        g_hkCapturing = (g_hkCapturing == slotIdx) ? -1 : slotIdx;
                    }
                } else {
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextDisabled("Fixo");
                }
                ImGui::EndChild();
                ImGui::PopID();
            };

            char bHud[24], bChat[24], bClaim[24], bNote[24];
            snprintf(bHud,   sizeof(bHud),   "Ctrl+Alt+%c", hHud);
            snprintf(bChat,  sizeof(bChat),  "Ctrl+Alt+%c", hChat);
            snprintf(bClaim, sizeof(bClaim), "Ctrl+Alt+%c", hClaim);
            snprintf(bNote,  sizeof(bNote),  "Ctrl+Alt+%c", hNote);

            drawShortcutRow(0,  bHud,              "Expandir / recolher HUD", true);
            drawShortcutRow(1,  bChat,             "Cursor Chat",             true);
            drawShortcutRow(2,  bClaim,            "Claim (pattern/bloco)",   true);
            drawShortcutRow(3,  bNote,             "Sticky Note na grade",    true);
            drawShortcutRow(-1, "Ctrl+Alt+Clique", "Ping visual na grade",    false);

            ImGui::Spacing();
            if (ImGui::SmallButton("Restaurar padrao (O, T, K, N)")) {
                g_hkCapturing = -1;
                if (ctx->hkHud)   *ctx->hkHud   = 'O';
                if (ctx->hkChat)  *ctx->hkChat  = 'T';
                if (ctx->hkClaim) *ctx->hkClaim = 'K';
                if (ctx->hkNote)  *ctx->hkNote  = 'N';
                if (ctx->on_save_hotkeys) ctx->on_save_hotkeys('O', 'T', 'K', 'N');
                g_hkSavedMsg = "Restaurado!";
                g_hkSavedUntil = now64 + 3000;
            }
            ImGui::EndChild();
        }
    }

    ImGui::End();
    ImGui::PopStyleVar();

    ImGui::Render();
    const float clearClr[4] = { 0.086f, 0.086f, 0.094f, 1.0f };
    g_d3dCtx->OMSetRenderTargets(1, &g_rtv, nullptr);
    g_d3dCtx->ClearRenderTargetView(g_rtv, clearClr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    g_swap->Present(0, 0);

    g_inRender = 0;
    return deferredAct;
}
