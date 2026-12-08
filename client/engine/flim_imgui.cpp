// C++ + Dear ImGui (DirectX 11) HUD & 6-tab collaborative overlay for flim.
// Dedicated swapchain on flim's own WS_POPUP window (zero hooks into FL Studio's renderer).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>
#include <d3d11.h>
#include <dxgi.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include <mutex>
#include <algorithm>

#include "../third_party/imgui/imgui.h"
#include "../third_party/imgui/imgui_impl_win32.h"
#include "../third_party/imgui/imgui_impl_dx11.h"
#include "flim_imgui.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "shell32.lib")

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// ---------------- DirectX 11 state ----------------
static ID3D11Device           *g_d3dDev   = nullptr;
static ID3D11DeviceContext    *g_d3dCtx   = nullptr;
static IDXGISwapChain         *g_swap     = nullptr;
static ID3D11RenderTargetView *g_rtv      = nullptr;
static int                     g_initOk   = 0;
static int                     g_curW     = 0;
static int                     g_curH     = 0;

// ---------------- Coop state (parsed from server coop_state) ----------------
struct OvPoll {
    int id = 0;
    std::string question;
    std::vector<std::string> options;
    bool blind = false;
    std::string by;
    int closesInSec = 0;
    bool closed = false;
    int votedCount = 0;
    std::vector<int> counts;
    int myVote = -1;
};

struct OvComment {
    int id = 0;
    std::string by;
    std::string text;
    std::string kind;   // comment | nomination | sticky
    std::string target; // e.g. "Pat 2 B:4"
    int pat = -1;
    int tick = 0;
    int y = 0;
    bool resolved = false;
};

struct OvDecision {
    int id = 0;
    std::string by;
    std::string text;
};

struct OvCheck {
    int id = 0;
    std::string label;
    bool done = false;
    bool locked = false;
    std::string by;
};

struct OvSplit {
    std::string id;
    std::string name;
    int ops = 0, notes = 0, params = 0, clips = 0, other = 0, pct = 0;
};

struct OvState {
    std::vector<OvPoll>     polls;
    std::vector<OvComment>  comments;
    std::vector<OvDecision> decisions;
    std::vector<OvCheck>    checklist;
    std::vector<OvSplit>    splits;
    std::string catchup;
    int totalOps = 0;
    std::string exportNotice;
    ULONGLONG exportNoticeUntil = 0;
};

static std::mutex g_ovMtx;
static OvState    g_ov;

// UI-local widget buffers (UI thread only)
static int  g_activeTab = 0;
static bool g_forceTabSwitch = false;
static char g_pollQuestion[128] = "";
static char g_pollOptA[48] = "Sim";
static char g_pollOptB[48] = "Nao";
static bool g_pollBlind = true;
static int  g_pollDurIdx = 1; // 0=30s, 1=45s, 2=60s, 3=Manual
static const int g_pollDurs[4] = { 30, 45, 60, 0 };

static char g_commentInput[160] = "";
static int  g_commentFilter = 0; // 0=Todos, 1=Sticky, 2=Review
static char g_stickyTarget[48] = "";
static int  g_stickyPat = -1, g_stickyTick = 0, g_stickyY = 0;
static bool g_focusCommentInput = false;

static char g_decisionInput[160] = "";
static char g_checkInput[80] = "";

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

    // Strip any path separators from filename for safety
    std::string safeName;
    for (char c : filename) {
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
            safeName.push_back('_');
        else safeName.push_back(c);
    }
    if (safeName.empty()) safeName = "flim-export.txt";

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

static void apply_flim_monochrome_theme() {
    ImGuiStyle &s = ImGui::GetStyle();
    s.WindowPadding     = ImVec2(6, 5);
    s.FramePadding      = ImVec2(6, 3);
    s.ItemSpacing       = ImVec2(6, 5);
    s.ItemInnerSpacing  = ImVec2(4, 4);
    s.ScrollbarSize     = 10.0f;
    s.WindowRounding    = 0.0f;
    s.FrameRounding     = 2.0f;
    s.TabRounding       = 2.0f;
    s.GrabRounding      = 2.0f;
    s.WindowBorderSize  = 1.0f;
    s.FrameBorderSize   = 1.0f;

    ImVec4 *c = s.Colors;
    c[ImGuiCol_Text]                 = ImVec4(0.94f, 0.95f, 0.96f, 1.00f);
    c[ImGuiCol_TextDisabled]         = ImVec4(0.55f, 0.57f, 0.61f, 1.00f);
    c[ImGuiCol_WindowBg]             = ImVec4(0.067f, 0.071f, 0.078f, 1.00f); // #111214
    c[ImGuiCol_ChildBg]              = ImVec4(0.085f, 0.090f, 0.100f, 1.00f);
    c[ImGuiCol_PopupBg]              = ImVec4(0.085f, 0.090f, 0.100f, 0.98f);
    c[ImGuiCol_Border]               = ImVec4(0.220f, 0.235f, 0.267f, 1.00f); // #383C44
    c[ImGuiCol_FrameBg]              = ImVec4(0.106f, 0.114f, 0.129f, 1.00f); // #1B1D21
    c[ImGuiCol_FrameBgHovered]       = ImVec4(0.157f, 0.169f, 0.192f, 1.00f); // #282B31
    c[ImGuiCol_FrameBgActive]        = ImVec4(0.200f, 0.215f, 0.245f, 1.00f);
    c[ImGuiCol_Button]               = ImVec4(0.106f, 0.114f, 0.129f, 1.00f);
    c[ImGuiCol_ButtonHovered]        = ImVec4(0.180f, 0.195f, 0.225f, 1.00f);
    c[ImGuiCol_ButtonActive]         = ImVec4(0.043f, 0.047f, 0.055f, 1.00f);
    c[ImGuiCol_Header]               = ImVec4(0.157f, 0.169f, 0.192f, 1.00f);
    c[ImGuiCol_HeaderHovered]        = ImVec4(0.220f, 0.235f, 0.267f, 1.00f);
    c[ImGuiCol_HeaderActive]         = ImVec4(0.260f, 0.280f, 0.315f, 1.00f);
    c[ImGuiCol_Tab]                  = ImVec4(0.106f, 0.114f, 0.129f, 1.00f);
    c[ImGuiCol_TabHovered]           = ImVec4(0.200f, 0.215f, 0.245f, 1.00f);
    c[ImGuiCol_TabSelected]          = ImVec4(0.240f, 0.260f, 0.295f, 1.00f);
    c[ImGuiCol_CheckMark]            = ImVec4(0.94f, 0.95f, 0.96f, 1.00f);
    c[ImGuiCol_SliderGrab]           = ImVec4(0.70f, 0.72f, 0.76f, 1.00f);
    c[ImGuiCol_SliderGrabActive]     = ImVec4(0.94f, 0.95f, 0.96f, 1.00f);
    c[ImGuiCol_Separator]            = ImVec4(0.220f, 0.235f, 0.267f, 1.00f);
    c[ImGuiCol_TableHeaderBg]        = ImVec4(0.120f, 0.128f, 0.145f, 1.00f);
    c[ImGuiCol_TableBorderStrong]    = ImVec4(0.220f, 0.235f, 0.267f, 1.00f);
    c[ImGuiCol_TableBorderLight]     = ImVec4(0.160f, 0.170f, 0.195f, 1.00f);
}

// ---------------- C API implementation ----------------
extern "C" int flim_imgui_init(HWND hwnd, int w, int h) {
    if (g_initOk) return 1;
    if (w < 16) w = 104;
    if (h < 16) h = 28;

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
        // Fallback to WARP software rasterizer if GPU device fails inside DAW
        hr = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2,
            D3D11_SDK_VERSION, &sd, &g_swap, &g_d3dDev, &fl, &g_d3dCtx);
        if (FAILED(hr)) return 0;
    }

    create_rtv();
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr; // flim.ini handles all persistence
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    apply_flim_monochrome_theme();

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
    g_initOk = 0;
}

extern "C" void flim_imgui_resize(int w, int h) {
    if (!g_initOk || !g_swap || w <= 0 || h <= 0) return;
    if (w == g_curW && h == g_curH) return;
    cleanup_rtv();
    g_swap->ResizeBuffers(0, (UINT)w, (UINT)h, DXGI_FORMAT_UNKNOWN, 0);
    create_rtv();
    g_curW = w;
    g_curH = h;
}

extern "C" int flim_imgui_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!g_initOk) return 0;
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return 1;
    return 0;
}

extern "C" int flim_imgui_wants_keyboard(void) {
    if (!g_initOk) return 0;
    return ImGui::GetIO().WantTextInput ? 1 : 0;
}

extern "C" void flim_imgui_reset_state(void) {
    std::lock_guard<std::mutex> lk(g_ovMtx);
    g_ov = OvState();
}

extern "C" void flim_imgui_open_sticky_tab(const char *target, int pat, int tick, int y) {
    g_activeTab = 2; // COMENTARIOS
    g_forceTabSwitch = true;
    strncpy_s(g_stickyTarget, sizeof(g_stickyTarget), target ? target : "", _TRUNCATE);
    g_stickyPat = pat;
    g_stickyTick = tick;
    g_stickyY = y;
    g_focusCommentInput = true;
}

// ---------------- Parse server coop_state JSON ----------------
extern "C" void flim_imgui_on_coop_state(const char *json) {
    if (!json) return;
    OvState next;
    const char *p = json;
    skip_ws(p);
    if (*p != '{') return;
    p++;
    while (*p) {
        skip_ws(p);
        if (*p == '}') break;
        std::string key;
        if (!parse_jstr(p, key)) break;
        skip_ws(p);
        if (*p == ':') p++;
        skip_ws(p);

        if (key == "catchup") {
            parse_jstr(p, next.catchup);
        } else if (key == "totalOps") {
            parse_jint(p, next.totalOps);
        } else if (key == "polls" && *p == '[') {
            p++;
            while (*p) {
                skip_ws(p);
                if (*p == ']') { p++; break; }
                if (*p == '{') {
                    p++;
                    OvPoll pl;
                    while (*p) {
                        skip_ws(p);
                        if (*p == '}') { p++; break; }
                        std::string k;
                        if (!parse_jstr(p, k)) break;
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
        } else if (key == "comments" && *p == '[') {
            p++;
            while (*p) {
                skip_ws(p);
                if (*p == ']') { p++; break; }
                if (*p == '{') {
                    p++;
                    OvComment cm;
                    while (*p) {
                        skip_ws(p); if (*p == '}') { p++; break; }
                        std::string k; if (!parse_jstr(p, k)) break;
                        skip_ws(p); if (*p == ':') p++;
                        skip_ws(p);
                        if (k == "id") parse_jint(p, cm.id);
                        else if (k == "by") parse_jstr(p, cm.by);
                        else if (k == "text") parse_jstr(p, cm.text);
                        else if (k == "kind") parse_jstr(p, cm.kind);
                        else if (k == "target") parse_jstr(p, cm.target);
                        else if (k == "pat") parse_jint(p, cm.pat);
                        else if (k == "tick") parse_jint(p, cm.tick);
                        else if (k == "y") parse_jint(p, cm.y);
                        else if (k == "resolved") parse_jbool(p, cm.resolved);
                        else skip_jval(p);
                        skip_ws(p); if (*p == ',') p++;
                    }
                    next.comments.push_back(std::move(cm));
                } else skip_jval(p);
                skip_ws(p); if (*p == ',') p++;
            }
        } else if (key == "decisions" && *p == '[') {
            p++;
            while (*p) {
                skip_ws(p);
                if (*p == ']') { p++; break; }
                if (*p == '{') {
                    p++;
                    OvDecision d;
                    while (*p) {
                        skip_ws(p); if (*p == '}') { p++; break; }
                        std::string k; if (!parse_jstr(p, k)) break;
                        skip_ws(p); if (*p == ':') p++;
                        skip_ws(p);
                        if (k == "id") parse_jint(p, d.id);
                        else if (k == "by") parse_jstr(p, d.by);
                        else if (k == "text") parse_jstr(p, d.text);
                        else skip_jval(p);
                        skip_ws(p); if (*p == ',') p++;
                    }
                    next.decisions.push_back(std::move(d));
                } else skip_jval(p);
                skip_ws(p); if (*p == ',') p++;
            }
        } else if (key == "checklist" && *p == '[') {
            p++;
            while (*p) {
                skip_ws(p);
                if (*p == ']') { p++; break; }
                if (*p == '{') {
                    p++;
                    OvCheck ch;
                    while (*p) {
                        skip_ws(p); if (*p == '}') { p++; break; }
                        std::string k; if (!parse_jstr(p, k)) break;
                        skip_ws(p); if (*p == ':') p++;
                        skip_ws(p);
                        if (k == "id") parse_jint(p, ch.id);
                        else if (k == "label") parse_jstr(p, ch.label);
                        else if (k == "done") parse_jbool(p, ch.done);
                        else if (k == "locked") parse_jbool(p, ch.locked);
                        else if (k == "by") parse_jstr(p, ch.by);
                        else skip_jval(p);
                        skip_ws(p); if (*p == ',') p++;
                    }
                    next.checklist.push_back(std::move(ch));
                } else skip_jval(p);
                skip_ws(p); if (*p == ',') p++;
            }
        } else if (key == "splits" && *p == '[') {
            p++;
            while (*p) {
                skip_ws(p);
                if (*p == ']') { p++; break; }
                if (*p == '{') {
                    p++;
                    OvSplit sp;
                    while (*p) {
                        skip_ws(p); if (*p == '}') { p++; break; }
                        std::string k; if (!parse_jstr(p, k)) break;
                        skip_ws(p); if (*p == ':') p++;
                        skip_ws(p);
                        if (k == "id") parse_jstr(p, sp.id);
                        else if (k == "name") parse_jstr(p, sp.name);
                        else if (k == "ops") parse_jint(p, sp.ops);
                        else if (k == "notes") parse_jint(p, sp.notes);
                        else if (k == "params") parse_jint(p, sp.params);
                        else if (k == "clips") parse_jint(p, sp.clips);
                        else if (k == "other") parse_jint(p, sp.other);
                        else if (k == "pct") parse_jint(p, sp.pct);
                        else skip_jval(p);
                        skip_ws(p); if (*p == ',') p++;
                    }
                    next.splits.push_back(std::move(sp));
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
    // Preserve non-empty catchup if server sent empty on subsequent broadcasts
    if (next.catchup.empty() && !g_ov.catchup.empty()) next.catchup = g_ov.catchup;
    next.exportNotice = g_ov.exportNotice;
    next.exportNoticeUntil = g_ov.exportNoticeUntil;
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
        skip_ws(p);
        if (*p == '}') break;
        std::string k;
        if (!parse_jstr(p, k)) break;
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
    g_ov.exportNotice = "Salvo em %APPDATA%\\flim\\exports\\" + saved + " (e copiado!)";
    g_ov.exportNoticeUntil = GetTickCount64() + 6000;
}

// ---------------- Render HUD + 6 Tabs ----------------
static void send_coop(const FlimImGuiCtx *ctx, const std::string &payload) {
    if (ctx && ctx->on_ws_send && ctx->netState == 2) ctx->on_ws_send(payload.c_str());
}

extern "C" void flim_imgui_render(const FlimImGuiCtx *ctx) {
    if (!g_initOk || !g_rtv || !ctx) return;

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2((float)g_curW, (float)g_curH));
    ImGuiWindowFlags wflags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                              ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                              ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar;

    ImGui::Begin("##flim_hud", nullptr, wflags);

    // ---- Top 28px header bar ----
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(5, 2));
    ImGui::Button("::", ImVec2(20, 18));
    if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 2.0f) && ctx->on_drag_start) {
        ctx->on_drag_start();
    }
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right) && ctx->on_open_menu) {
        ctx->on_open_menu();
    }

    if (ctx->collapsed) {
        ImGui::SameLine(0, 4);
        ImGui::TextUnformatted("flim");
        ImGui::SameLine((float)g_curW - 26.0f);
        if (ImGui::Button("+", ImVec2(20, 18)) && ctx->on_toggle_collapse) ctx->on_toggle_collapse();
    } else {
        ImGui::SameLine(0, 4);
        const char *btnLbl = (ctx->netState == 2 || ctx->netState == 1) ? "Sair" : "Conectar";
        if (ImGui::Button(btnLbl, ImVec2(64, 18)) && ctx->on_connect_click) ctx->on_connect_click();

        if (ctx->netState == 0) {
            ImGui::SameLine(0, 4);
            if (ImGui::Button("Host", ImVec2(44, 18)) && ctx->on_host_click) {
                ctx->on_host_click(GetKeyState(VK_CONTROL) < 0 ? 1 : 0);
            }
        }

        ImGui::SameLine(0, 6);
        char stBuf[128];
        if (ctx->netState == 2 && ctx->pingMs >= 0)
            snprintf(stBuf, sizeof(stBuf), "%s (%ldms)", ctx->statusUtf8 ? ctx->statusUtf8 : "online", ctx->pingMs);
        else
            snprintf(stBuf, sizeof(stBuf), "%s", ctx->statusUtf8 ? ctx->statusUtf8 : "offline");
        ImGui::TextDisabled("%s", stBuf);

        ImGui::SameLine((float)g_curW - 50.0f);
        if (ImGui::Button(ctx->expanded ? "v" : "=", ImVec2(20, 18)) && ctx->on_toggle_expand) ctx->on_toggle_expand();
        ImGui::SameLine(0, 3);
        if (ImGui::Button("-", ImVec2(20, 18)) && ctx->on_toggle_collapse) ctx->on_toggle_collapse();
    }
    ImGui::PopStyleVar();

    // ---- Expanded 6-tab panel ----
    if (ctx->expanded && !ctx->collapsed) {
        ImGui::Separator();

        // U9 Lag-aware nudge banner
        if (ctx->lagNudgeActive && *ctx->lagNudgeActive) {
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.18f, 0.14f, 0.08f, 1.0f));
            ImGui::BeginChild("##u9_nudge", ImVec2(0, 26), true, ImGuiWindowFlags_NoScrollbar);
            ImGui::TextUnformatted("[!] Ping >150ms ha 10s: considere alternar turnos");
            ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - 22);
            if (ImGui::SmallButton("x")) {
                if (ctx->lagNudgeDismissed) *ctx->lagNudgeDismissed = 1;
                *ctx->lagNudgeActive = 0;
            }
            ImGui::EndChild();
            ImGui::PopStyleColor();
        }

        // Snapshot coop state under lock
        OvState st;
        {
            std::lock_guard<std::mutex> lk(g_ovMtx);
            st = g_ov;
        }

        // Synced user color (cursor + chat)
        COLORREF curRgb = ctx->curCustomRgb ? *ctx->curCustomRgb : RGB(0x3D, 0xC8, 0xFF);
        ImVec4 userColor((GetRValue(curRgb)) / 255.0f, (GetGValue(curRgb)) / 255.0f, (GetBValue(curRgb)) / 255.0f, 1.0f);
        bool isAuto = ctx->curColorAuto ? (*ctx->curColorAuto != 0) : true;
        ImVec4 chatAccent = isAuto ? ImVec4(0.94f, 0.95f, 0.96f, 1.0f) : userColor;

        if (ImGui::BeginTabBar("##flim_tabs")) {
            auto tabFlags = [&](int idx) -> ImGuiTabItemFlags {
                if (g_forceTabSwitch && g_activeTab == idx) { g_forceTabSwitch = false; return ImGuiTabItemFlags_SetSelected; }
                return 0;
            };

            // ---------------- TAB 0: PRESENCA + U13 (FL-style Color Wheel synced w/ Chat) ----------------
            if (ImGui::BeginTabItem("PRESENCA", nullptr, tabFlags(0))) {
                g_activeTab = 0;
                ImGui::BeginChild("##tab_pres", ImVec2(0, -18), false);

                ImGui::Text(":: PARTICIPANTES (%s)", ctx->netState == 2 ? "ONLINE" : "OFFLINE");
                if (ctx->netState == 2 && ctx->peersJson && ctx->peersJson[0]) {
                    const char *p = strstr(ctx->peersJson, "\"name\":\"");
                    int shown = 0;
                    while (p && shown < 8) {
                        const char *q = strchr(p + 8, '"');
                        if (!q) break;
                        std::string nm(p + 8, (size_t)(q - (p + 8)));
                        const char *rl = strstr(q, "\"role\":\"");
                        const char *nxt = strstr(q, "\"name\":\"");
                        bool isL = rl && strncmp(rl + 8, "leader", 6) == 0 && (!nxt || rl < nxt);
                        if (ctx->myName && nm == ctx->myName)
                            ImGui::TextColored(chatAccent, "  %s %s %s", isL ? "[*]" : "[.]", nm.c_str(), isL ? "(host / voce)" : "(voce)");
                        else
                            ImGui::Text("  %s %s %s", isL ? "[*]" : "[.]", nm.c_str(), isL ? "(host)" : "(membro)");
                        shown++;
                        p = nxt;
                    }
                } else {
                    ImGui::TextDisabled("  (conecte ou hosteie uma sala)");
                }

                ImGui::Spacing();
                ImGui::Separator();
                ImGui::TextUnformatted(":: CURSOR & CHAT (U13 - cor livre estilo FL Studio)");

                if (ctx->curShape) {
                    static const char *shapes[4] = { "Seta", "Mao", "Mira", "Circulo" };
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextDisabled("Forma:");
                    for (int i = 0; i < 4; i++) {
                        ImGui::SameLine();
                        bool sel = (*ctx->curShape == i);
                        if (sel) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.28f, 0.30f, 0.35f, 1.0f));
                        if (ImGui::SmallButton(shapes[i])) {
                            *ctx->curShape = i;
                            if (ctx->on_save_u13) ctx->on_save_u13();
                        }
                        if (sel) ImGui::PopStyleColor();
                    }
                }

                if (ctx->curColorAuto && ctx->curCustomRgb) {
                    bool autoClr = (*ctx->curColorAuto != 0);
                    if (ImGui::Checkbox("Cor automatica por autor (AUTO)", &autoClr)) {
                        *ctx->curColorAuto = autoClr ? 1 : 0;
                        if (ctx->on_save_u13) ctx->on_save_u13();
                    }
                    if (!autoClr) {
                        float col[3] = {
                            GetRValue(*ctx->curCustomRgb) / 255.0f,
                            GetGValue(*ctx->curCustomRgb) / 255.0f,
                            GetBValue(*ctx->curCustomRgb) / 255.0f
                        };
                        ImGui::SetNextItemWidth(175.0f);
                        ImGuiColorEditFlags cf = ImGuiColorEditFlags_PickerHueWheel | ImGuiColorEditFlags_NoAlpha |
                                                 ImGuiColorEditFlags_NoSidePreview | ImGuiColorEditFlags_DisplayHex;
                        if (ImGui::ColorPicker3("##fl_wheel", col, cf)) {
                            *ctx->curCustomRgb = RGB((int)(col[0] * 255.0f + 0.5f),
                                                     (int)(col[1] * 255.0f + 0.5f),
                                                     (int)(col[2] * 255.0f + 0.5f));
                            if (ctx->on_save_u13) ctx->on_save_u13();
                        }
                        ImGui::SameLine();
                        ImGui::BeginGroup();
                        ImGui::TextDisabled("Preview (cursor + chat):");
                        ImGui::TextColored(ImVec4(col[0], col[1], col[2], 1.0f), "[>] %s: \"sobe 1 oitava\"",
                                           (ctx->myName && ctx->myName[0]) ? ctx->myName : "Voce");
                        ImGui::TextDisabled("A cor do chat acompanha\na cor do seu cursor.");
                        ImGui::EndGroup();
                    }
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }

            // ---------------- TAB 1: VOTACAO (S2 Blind + S15 Quick Poll) ----------------
            if (ImGui::BeginTabItem("VOTACAO", nullptr, tabFlags(1))) {
                g_activeTab = 1;
                ImGui::BeginChild("##tab_poll", ImVec2(0, -18), false);

                ImGui::SetNextItemWidth(240);
                ImGui::InputTextWithHint("##pq", "Pergunta da enquete...", g_pollQuestion, sizeof(g_pollQuestion));
                ImGui::SameLine();
                ImGui::Checkbox("Cega(S2)", &g_pollBlind);
                ImGui::SameLine();
                static const char *durLbls[4] = { "30s", "45s", "60s", "Manual" };
                ImGui::SetNextItemWidth(72);
                if (ImGui::BeginCombo("##pdur", durLbls[g_pollDurIdx])) {
                    for (int i = 0; i < 4; i++) {
                        if (ImGui::Selectable(durLbls[i], g_pollDurIdx == i)) g_pollDurIdx = i;
                    }
                    ImGui::EndCombo();
                }

                ImGui::SetNextItemWidth(140);
                ImGui::InputTextWithHint("##poa", "Opcao A", g_pollOptA, sizeof(g_pollOptA));
                ImGui::SameLine();
                ImGui::SetNextItemWidth(140);
                ImGui::InputTextWithHint("##pob", "Opcao B", g_pollOptB, sizeof(g_pollOptB));
                ImGui::SameLine();
                if (ImGui::Button("Criar Enquete") && g_pollQuestion[0] && ctx->netState == 2) {
                    std::string msg = "{\"t\":\"coop\",\"action\":\"poll.create\",\"data\":{\"question\":\"" +
                        json_escape(g_pollQuestion) + "\",\"options\":[\"" +
                        json_escape(g_pollOptA[0] ? g_pollOptA : "Sim") + "\",\"" +
                        json_escape(g_pollOptB[0] ? g_pollOptB : "Nao") + "\"],\"blind\":" +
                        (g_pollBlind ? "true" : "false") + ",\"durationSec\":" + std::to_string(g_pollDurs[g_pollDurIdx]) + "}}";
                    send_coop(ctx, msg);
                    g_pollQuestion[0] = 0;
                }

                ImGui::Separator();
                if (st.polls.empty()) {
                    ImGui::TextDisabled("Nenhuma enquete nesta sessao.");
                } else {
                    for (int pi = (int)st.polls.size() - 1; pi >= 0; pi--) {
                        const OvPoll &pl = st.polls[pi];
                        ImGui::PushID(pl.id);
                        ImGui::Text("%s %s", pl.closed ? "[ENCERRADA]" : (pl.blind ? "[CEGA]" : "[ABERTA]"), pl.question.c_str());
                        ImGui::SameLine();
                        if (!pl.closed && pl.closesInSec > 0) ImGui::TextDisabled("(%ds | %d votos)", pl.closesInSec, pl.votedCount);
                        else ImGui::TextDisabled("(%d votos)", pl.votedCount);

                        for (size_t oi = 0; oi < pl.options.size(); oi++) {
                            if (oi > 0) ImGui::SameLine();
                            char b[96];
                            if (!pl.counts.empty() && oi < pl.counts.size())
                                snprintf(b, sizeof(b), "%s%s (%d)", pl.myVote == (int)oi ? "* " : "", pl.options[oi].c_str(), pl.counts[oi]);
                            else
                                snprintf(b, sizeof(b), "%s%s", pl.myVote == (int)oi ? "* " : "", pl.options[oi].c_str());
                            if (!pl.closed) {
                                if (ImGui::SmallButton(b)) {
                                    send_coop(ctx, "{\"t\":\"coop\",\"action\":\"poll.vote\",\"data\":{\"pollId\":" +
                                              std::to_string(pl.id) + ",\"optionIdx\":" + std::to_string(oi) + "}}");
                                }
                            } else {
                                ImGui::TextDisabled("[%s]", b);
                            }
                        }
                        if (!pl.closed) {
                            ImGui::SameLine();
                            if (ImGui::SmallButton("Encerrar")) {
                                send_coop(ctx, "{\"t\":\"coop\",\"action\":\"poll.close\",\"data\":{\"pollId\":" +
                                          std::to_string(pl.id) + "}}");
                            }
                        }
                        ImGui::Separator();
                        ImGui::PopID();
                    }
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }

            // ---------------- TAB 2: COMENTARIOS (S6 + S16 + Sticky Notes) ----------------
            if (ImGui::BeginTabItem("COMENTARIOS", nullptr, tabFlags(2))) {
                g_activeTab = 2;
                ImGui::BeginChild("##tab_com", ImVec2(0, -18), false);

                if (g_focusCommentInput) { ImGui::SetKeyboardFocusHere(); g_focusCommentInput = false; }
                ImGui::SetNextItemWidth(250);
                bool enter = ImGui::InputTextWithHint("##cin", "Escreva nota, @mencao ou sticky...", g_commentInput, sizeof(g_commentInput),
                                                      ImGuiInputTextFlags_EnterReturnsTrue);
                ImGui::SameLine();
                if ((ImGui::SmallButton("+Nota") || enter) && g_commentInput[0] && ctx->netState == 2) {
                    const char *kind = g_stickyTarget[0] ? "sticky" : "comment";
                    std::string msg = "{\"t\":\"coop\",\"action\":\"comment.add\",\"data\":{\"text\":\"" +
                        json_escape(g_commentInput) + "\",\"kind\":\"" + kind + "\",\"target\":\"" +
                        json_escape(g_stickyTarget) + "\",\"pat\":" + std::to_string(g_stickyPat) +
                        ",\"tick\":" + std::to_string(g_stickyTick) + ",\"y\":" + std::to_string(g_stickyY) + "}}";
                    send_coop(ctx, msg);
                    g_commentInput[0] = 0;
                    g_stickyTarget[0] = 0;
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("+Review") && g_commentInput[0] && ctx->netState == 2) {
                    std::string msg = "{\"t\":\"coop\",\"action\":\"comment.add\",\"data\":{\"text\":\"" +
                        json_escape(g_commentInput) + "\",\"kind\":\"nomination\",\"target\":\"" +
                        json_escape(g_stickyTarget) + "\"}}";
                    send_coop(ctx, msg);
                    g_commentInput[0] = 0;
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("+Sticky") && ctx->netState == 2) {
                    if (ctx->on_capture_grid_target) {
                        ctx->on_capture_grid_target(g_stickyTarget, sizeof(g_stickyTarget), &g_stickyPat, &g_stickyTick, &g_stickyY);
                    }
                    if (g_commentInput[0]) {
                        std::string msg = "{\"t\":\"coop\",\"action\":\"comment.add\",\"data\":{\"text\":\"" +
                            json_escape(g_commentInput) + "\",\"kind\":\"sticky\",\"target\":\"" +
                            json_escape(g_stickyTarget[0] ? g_stickyTarget : "Grade") + "\",\"pat\":" +
                            std::to_string(g_stickyPat) + ",\"tick\":" + std::to_string(g_stickyTick) +
                            ",\"y\":" + std::to_string(g_stickyY) + "}}";
                        send_coop(ctx, msg);
                        g_commentInput[0] = 0;
                        g_stickyTarget[0] = 0;
                    }
                }

                if (g_stickyTarget[0]) {
                    ImGui::TextColored(chatAccent, "Ancora Sticky: %s (Ctrl+Alt+N captura sob o mouse)", g_stickyTarget);
                }

                static const char *flts[3] = { "Todos", "Sticky", "Review" };
                for (int i = 0; i < 3; i++) {
                    if (i > 0) ImGui::SameLine();
                    if (ImGui::RadioButton(flts[i], g_commentFilter == i)) g_commentFilter = i;
                }
                ImGui::Separator();

                for (int ci = (int)st.comments.size() - 1; ci >= 0; ci--) {
                    const OvComment &cm = st.comments[ci];
                    if (g_commentFilter == 1 && cm.kind != "sticky") continue;
                    if (g_commentFilter == 2 && cm.kind != "nomination") continue;
                    ImGui::PushID(cm.id);
                    bool res = cm.resolved;
                    if (ImGui::Checkbox("##res", &res)) {
                        send_coop(ctx, "{\"t\":\"coop\",\"action\":\"comment.resolve\",\"data\":{\"id\":" +
                                  std::to_string(cm.id) + ",\"resolved\":" + (res ? "true" : "false") + "}}");
                    }
                    ImGui::SameLine();
                    const char *tag = cm.kind == "sticky" ? "[STICKY]" : cm.kind == "nomination" ? "[REVIEW]" : "[NOTA]";
                    bool isMine = (ctx->myName && cm.by == ctx->myName);
                    if (cm.resolved) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.47f, 0.50f, 1.0f));
                    else if (isMine) ImGui::PushStyleColor(ImGuiCol_Text, chatAccent);
                    ImGui::TextWrapped("%s%s%s %s: %s", tag, cm.target.empty() ? "" : " @", cm.target.c_str(), cm.by.c_str(), cm.text.c_str());
                    if (cm.resolved || isMine) ImGui::PopStyleColor();
                    ImGui::SameLine();
                    if (ImGui::SmallButton("x")) {
                        send_coop(ctx, "{\"t\":\"coop\",\"action\":\"comment.del\",\"data\":{\"id\":" + std::to_string(cm.id) + "}}");
                    }
                    ImGui::PopID();
                }
                if (st.comments.empty()) ImGui::TextDisabled("Sem comentarios ainda. Dica: Ctrl+Alt+N cria Sticky Note.");
                ImGui::EndChild();
                ImGui::EndTabItem();
            }

            // ---------------- TAB 3: DECISOES (S5 + U11 Checklist / Lock) ----------------
            if (ImGui::BeginTabItem("DECISOES", nullptr, tabFlags(3))) {
                g_activeTab = 3;
                ImGui::BeginChild("##tab_dec", ImVec2(0, -18), false);

                ImGui::TextUnformatted(":: LOG DE DECISOES (S5)");
                ImGui::SetNextItemWidth(340);
                bool dEnt = ImGui::InputTextWithHint("##din", "Registrar decisao (ex: BPM 140)...", g_decisionInput, sizeof(g_decisionInput),
                                                     ImGuiInputTextFlags_EnterReturnsTrue);
                ImGui::SameLine();
                if ((ImGui::SmallButton("+Decisao") || dEnt) && g_decisionInput[0] && ctx->netState == 2) {
                    send_coop(ctx, "{\"t\":\"coop\",\"action\":\"decision.add\",\"data\":{\"text\":\"" +
                              json_escape(g_decisionInput) + "\"}}");
                    g_decisionInput[0] = 0;
                }
                for (int di = (int)st.decisions.size() - 1; di >= 0; di--) {
                    ImGui::BulletText("%s: %s", st.decisions[di].by.c_str(), st.decisions[di].text.c_str());
                }
                if (st.decisions.empty()) ImGui::TextDisabled("  (nenhuma decisao registrada)");

                ImGui::Spacing();
                ImGui::Separator();
                ImGui::TextUnformatted(":: RELEASE CHECKLIST / TRACK LOCK (U11)");
                ImGui::SetNextItemWidth(340);
                bool cEnt = ImGui::InputTextWithHint("##chin", "Track/etapa (ex: Drums mix)...", g_checkInput, sizeof(g_checkInput),
                                                     ImGuiInputTextFlags_EnterReturnsTrue);
                ImGui::SameLine();
                if ((ImGui::SmallButton("+Track") || cEnt) && g_checkInput[0] && ctx->netState == 2) {
                    send_coop(ctx, "{\"t\":\"coop\",\"action\":\"check.add\",\"data\":{\"label\":\"" +
                              json_escape(g_checkInput) + "\"}}");
                    g_checkInput[0] = 0;
                }
                for (const OvCheck &ch : st.checklist) {
                    ImGui::PushID(ch.id);
                    bool done = ch.done;
                    if (ch.locked && !ctx->isLeader) ImGui::BeginDisabled();
                    if (ImGui::Checkbox(ch.label.c_str(), &done)) {
                        send_coop(ctx, "{\"t\":\"coop\",\"action\":\"check.toggle\",\"data\":{\"id\":" +
                                  std::to_string(ch.id) + ",\"done\":" + (done ? "true" : "false") + "}}");
                    }
                    if (ch.locked && !ctx->isLeader) ImGui::EndDisabled();
                    ImGui::SameLine();
                    if (ctx->isLeader) {
                        if (ImGui::SmallButton(ch.locked ? "[TRAVADO]" : "[travar]")) {
                            send_coop(ctx, "{\"t\":\"coop\",\"action\":\"check.toggle\",\"data\":{\"id\":" +
                                      std::to_string(ch.id) + ",\"locked\":" + (!ch.locked ? "true" : "false") + "}}");
                        }
                    } else if (ch.locked) {
                        ImGui::TextDisabled("[TRAVADO pelo host]");
                    }
                    ImGui::PopID();
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }

            // ---------------- TAB 4: SPLIT (S7 Contribution Ledger + CSV) ----------------
            if (ImGui::BeginTabItem("SPLIT", nullptr, tabFlags(4))) {
                g_activeTab = 4;
                ImGui::BeginChild("##tab_split", ImVec2(0, -18), false);

                if (ImGui::SmallButton("Atualizar")) send_coop(ctx, "{\"t\":\"coop\",\"action\":\"sync\"}");
                ImGui::SameLine();
                if (ImGui::SmallButton("Exportar CSV (S7)")) send_coop(ctx, "{\"t\":\"coop\",\"action\":\"export\",\"data\":{\"format\":\"csv\"}}");
                ImGui::SameLine();
                ImGui::TextDisabled("Total: %d ops", st.totalOps);

                if (ImGui::BeginTable("##split_tbl", 6, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg)) {
                    ImGui::TableSetupColumn("Autor");
                    ImGui::TableSetupColumn("Ops");
                    ImGui::TableSetupColumn("Notas");
                    ImGui::TableSetupColumn("Params");
                    ImGui::TableSetupColumn("Clips");
                    ImGui::TableSetupColumn("%");
                    ImGui::TableHeadersRow();
                    for (const OvSplit &sp : st.splits) {
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn(); ImGui::TextUnformatted(sp.name.c_str());
                        ImGui::TableNextColumn(); ImGui::Text("%d", sp.ops);
                        ImGui::TableNextColumn(); ImGui::Text("%d", sp.notes);
                        ImGui::TableNextColumn(); ImGui::Text("%d", sp.params);
                        ImGui::TableNextColumn(); ImGui::Text("%d", sp.clips);
                        ImGui::TableNextColumn(); ImGui::Text("%d%%", sp.pct);
                    }
                    ImGui::EndTable();
                }
                if (!st.exportNotice.empty() && GetTickCount64() < st.exportNoticeUntil) {
                    ImGui::Spacing();
                    ImGui::TextColored(ImVec4(0.45f, 0.90f, 0.55f, 1.0f), "%s", st.exportNotice.c_str());
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }

            // ---------------- TAB 5: RESUMO (S8 Markdown + S9 Catch-up) ----------------
            if (ImGui::BeginTabItem("RESUMO", nullptr, tabFlags(5))) {
                g_activeTab = 5;
                ImGui::BeginChild("##tab_res", ImVec2(0, -18), false);

                if (!st.catchup.empty()) {
                    ImGui::TextColored(ImVec4(0.95f, 0.85f, 0.40f, 1.0f), "[S9 CATCH-UP] %s", st.catchup.c_str());
                    ImGui::Separator();
                }
                ImGui::Text("Edicoes totais: %d ops", st.totalOps);
                ImGui::Text("Enquetes: %zu | Comentarios/Stickies: %zu", st.polls.size(), st.comments.size());
                ImGui::Text("Decisoes: %zu | Checklist: %zu", st.decisions.size(), st.checklist.size());
                ImGui::Spacing();
                if (ImGui::Button("Exportar Resumo Markdown (S8)")) {
                    send_coop(ctx, "{\"t\":\"coop\",\"action\":\"export\",\"data\":{\"format\":\"md\"}}");
                }
                ImGui::SameLine();
                if (ImGui::Button("Sincronizar")) {
                    send_coop(ctx, "{\"t\":\"coop\",\"action\":\"sync\"}");
                }
                if (!st.exportNotice.empty() && GetTickCount64() < st.exportNoticeUntil) {
                    ImGui::Spacing();
                    ImGui::TextColored(ImVec4(0.45f, 0.90f, 0.55f, 1.0f), "%s", st.exportNotice.c_str());
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }

            ImGui::EndTabBar();
        }

        // Footer hint
        ImGui::TextDisabled("Ctrl+Alt+O: Overlay | Ctrl+Alt+N: Sticky Note | Arraste pelo ::");
    }

    ImGui::End();

    // Render DX11
    ImGui::Render();
    const float clearClr[4] = { 0.067f, 0.071f, 0.078f, 1.0f };
    g_d3dCtx->OMSetRenderTargets(1, &g_rtv, nullptr);
    g_d3dCtx->ClearRenderTargetView(g_rtv, clearClr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    g_swap->Present(0, 0);
}
