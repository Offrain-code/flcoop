// C++ + Dear ImGui (DirectX 11) HUD & 6-tab overlay for flim:
//   STATUS | CHAT (WhatsApp style) | VOTACAO | HISTORICO (read-only auto log) | PERSONALIZAR | ATALHOS
// All modal/window actions are returned as deferred action codes so nothing ever re-enters NewFrame().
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
static int                     g_inRender = 0;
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

struct OvStamp {
    int id = 0;
    std::string fromId;
    std::string by;
    std::string color;
    std::string w;
    int p = 0;
    int x = 0;
    int y = 0;
    std::string code;
    int leftSec = 0;
    ULONGLONG receivedAt = 0;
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
    std::vector<OvStamp>       stamps;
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

// UI-local widget buffers (UI thread only)
static char g_chatInput[240]    = "";
static int  g_lastChatCount     = 0;
static bool g_chatScrollBottom  = false;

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

// Hotkey remapping capture in ATALHOS tab (-1 = none, 0=HUD, 1=Chat, 2=Stamp, 3=Claim, 4=Note, 5=Follow)
static int         g_hkCapturing    = -1;
static std::string g_hkSavedMsg;
static ULONGLONG   g_hkSavedUntil   = 0;
static std::string g_invCopiedMsg;
static ULONGLONG   g_invCopiedUntil = 0;

// ---------------- Color helpers ----------------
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
    c[ImGuiCol_WindowBg]             = ImVec4(0.067f, 0.071f, 0.078f, 1.00f);
    c[ImGuiCol_ChildBg]              = ImVec4(0.085f, 0.090f, 0.100f, 1.00f);
    c[ImGuiCol_PopupBg]              = ImVec4(0.085f, 0.090f, 0.100f, 0.98f);
    c[ImGuiCol_Border]               = ImVec4(0.220f, 0.235f, 0.267f, 1.00f);
    c[ImGuiCol_FrameBg]              = ImVec4(0.106f, 0.114f, 0.129f, 1.00f);
    c[ImGuiCol_FrameBgHovered]       = ImVec4(0.157f, 0.169f, 0.192f, 1.00f);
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
    c[ImGuiCol_Separator]            = ImVec4(0.220f, 0.235f, 0.267f, 1.00f);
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

extern "C" void flim_imgui_reset_state(void) {
    std::lock_guard<std::mutex> lk(g_ovMtx);
    g_ov = OvState();
    g_lastChatCount = 0;
    g_hkCapturing = -1;
}

extern "C" int flim_imgui_get_stamps(FlimStampDraw *out, int maxOut) {
    if (!out || maxOut <= 0) return 0;
    std::lock_guard<std::mutex> lk(g_ovMtx);
    ULONGLONG now = GetTickCount64();
    int n = 0;
    for (const auto &st : g_ov.stamps) {
        if (n >= maxOut) break;
        ULONGLONG elapsedSec = (now >= st.receivedAt) ? ((now - st.receivedAt) / 1000) : 0;
        int rem = st.leftSec - (int)elapsedSec;
        if (rem <= 0) continue;
        FlimStampDraw &d = out[n++];
        d.pl = (st.w == "pl") ? 1 : 0;
        d.p = st.p;
        d.x = st.x;
        d.y = st.y;
        d.leftSec = rem;
        d.color = parse_hex_colorref(st.color, RGB(0x3D, 0xC8, 0xFF));
        strncpy_s(d.code, sizeof(d.code), st.code.c_str(), _TRUNCATE);
        strncpy_s(d.by, sizeof(d.by), st.by.c_str(), _TRUNCATE);
    }
    return n;
}

extern "C" int flim_imgui_get_notes(FlimNoteDraw *out, int maxOut) {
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
        } else if (key == "stamps" && *p == '[') {
            ULONGLONG now64 = GetTickCount64();
            p++;
            while (*p) {
                skip_ws(p); if (*p == ']') { p++; break; }
                if (*p == '{') {
                    p++;
                    OvStamp st;
                    st.receivedAt = now64;
                    while (*p) {
                        skip_ws(p); if (*p == '}') { p++; break; }
                        std::string k; if (!parse_jstr(p, k)) break;
                        skip_ws(p); if (*p == ':') p++;
                        skip_ws(p);
                        if (k == "id") parse_jint(p, st.id);
                        else if (k == "fromId") parse_jstr(p, st.fromId);
                        else if (k == "by") parse_jstr(p, st.by);
                        else if (k == "color") parse_jstr(p, st.color);
                        else if (k == "w") parse_jstr(p, st.w);
                        else if (k == "p") parse_jint(p, st.p);
                        else if (k == "x") parse_jint(p, st.x);
                        else if (k == "y") parse_jint(p, st.y);
                        else if (k == "code") parse_jstr(p, st.code);
                        else if (k == "leftSec") parse_jint(p, st.leftSec);
                        else skip_jval(p);
                        skip_ws(p); if (*p == ',') p++;
                    }
                    if (!st.code.empty()) next.stamps.push_back(std::move(st));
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
            ULONGLONG now64 = GetTickCount64();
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

    ImGui::Begin("##flim_hud", nullptr, wflags);

    // ---- Top 28px header bar (drag on "::" is handled natively via HTCAPTION in bar_proc!) ----
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(5, 2));
    ImGui::Button("::", ImVec2(20, 18));
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Arraste aqui para mover | Clique direito: menu");
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) deferredAct = FLIM_ACT_OPEN_MENU;

    if (ctx->collapsed) {
        ImGui::SameLine(0, 4);
        ImGui::TextUnformatted("flim");
        ImGui::SameLine((float)g_curW - 26.0f);
        if (ImGui::Button("+", ImVec2(20, 18))) deferredAct = FLIM_ACT_TOGGLE_COLLAPSE;
    } else {
        ImGui::SameLine(0, 4);
        const char *btnLbl = (ctx->netState == 2 || ctx->netState == 1) ? "Sair" : "Conectar";
        if (ImGui::Button(btnLbl, ImVec2(64, 18))) deferredAct = FLIM_ACT_CONNECT;

        if (ctx->netState == 0) {
            ImGui::SameLine(0, 4);
            if (ImGui::Button("Host", ImVec2(44, 18))) {
                deferredAct = (GetKeyState(VK_CONTROL) < 0) ? FLIM_ACT_HOST_CTRL : FLIM_ACT_HOST;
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
        if (ImGui::Button(ctx->expanded ? "v" : "=", ImVec2(20, 18))) deferredAct = FLIM_ACT_TOGGLE_EXPAND;
        ImGui::SameLine(0, 3);
        if (ImGui::Button("-", ImVec2(20, 18))) deferredAct = FLIM_ACT_TOGGLE_COLLAPSE;
    }
    ImGui::PopStyleVar();

    // ---- Expanded 6-tab panel ----
    if (ctx->expanded && !ctx->collapsed) {
        ImGui::Separator();

        // U6 Follow banner
        if (ctx->followBanner && ctx->followBanner[0]) {
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.10f, 0.16f, 0.22f, 1.0f));
            ImGui::BeginChild("##u6_follow", ImVec2(0, 26), true, ImGuiWindowFlags_NoScrollbar);
            ImGui::TextColored(ImVec4(0.55f, 0.88f, 1.0f, 1.0f), "[SIGA] %s", ctx->followBanner);
            ImGui::EndChild();
            ImGui::PopStyleColor();
        }

        // U9 Lag-aware nudge banner
        if (ctx->lagNudgeActive && *ctx->lagNudgeActive) {
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.18f, 0.14f, 0.08f, 1.0f));
            ImGui::BeginChild("##u9_nudge", ImVec2(0, 26), true, ImGuiWindowFlags_NoScrollbar);
            ImGui::TextUnformatted("[!] Ping >150ms ha 10s: considere alternar turnos");
            ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - 22);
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
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.20f, 0.10f, 0.10f, 1.0f));
            ImGui::BeginChild("##e6_vst", ImVec2(0, 26), true, ImGuiWindowFlags_NoScrollbar);
            ImGui::Text("[VST] Ausentes no seu PC: %s", ctx->localMissingVsts);
            ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - 22);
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
                    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.14f, 0.15f, 0.20f, 1.0f));
                    ImGui::BeginChild("##u7_claim", ImVec2(0, 26), true, ImGuiWindowFlags_NoScrollbar);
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

        if (ImGui::BeginTabBar("##flim_tabs")) {

            // ---------------- TAB 0: STATUS ----------------
            if (ImGui::BeginTabItem("STATUS")) {
                ImGui::BeginChild("##tab_status", ImVec2(0, -18), false);
                if (!st.catchup.empty()) {
                    ImGui::TextColored(ImVec4(0.95f, 0.85f, 0.40f, 1.0f), "[RESUMO] %s", st.catchup.c_str());
                    ImGui::Separator();
                }

                if (ctx->netState == 2 && ctx->pingMs >= 0)
                    ImGui::Text(":: ONLINE (ping %ldms | %d edicoes)", ctx->pingMs, st.totalOps);
                else if (ctx->netState == 2)
                    ImGui::Text(":: ONLINE (%d edicoes)", st.totalOps);
                else
                    ImGui::TextDisabled(":: OFFLINE (clique em Conectar ou Host)");

                ImGui::Spacing();
                auto peers = parse_peers_json(ctx->peersJson);
                if (ctx->netState == 2 && !peers.empty()) {
                    for (size_t pi = 0; pi < peers.size(); pi++) {
                        const auto &pr = peers[pi];
                        ImVec4 col = parse_hex_color(pr.color, ImVec4(0.90f, 0.92f, 0.95f, 1.0f));
                        bool isMe = (ctx->myId && pr.id == ctx->myId);
                        ImGui::PushID((int)pi + 200);
                        ImGui::TextColored(col, "  %s %s", pr.role == "leader" ? "[*]" : "[.]", pr.name.c_str());
                        ImGui::SameLine();
                        ImGui::TextDisabled(pr.role == "leader" ? (isMe ? "(host / voce)" : "(host)") : (isMe ? "(voce)" : "(membro)"));
                        if (ctx->isLeader && !isMe) {
                            ImGui::SameLine();
                            if (ImGui::SmallButton("Passar host")) {
                                send_coop(ctx, "{\"t\":\"coop\",\"action\":\"host.transfer\",\"data\":{\"targetId\":\"" +
                                          json_escape(pr.id.c_str()) + "\"}}");
                            }
                            ImGui::SameLine(0, 4);
                            if (ImGui::SmallButton("Remover")) {
                                send_coop(ctx, "{\"t\":\"coop\",\"action\":\"peer.kick\",\"data\":{\"targetId\":\"" +
                                          json_escape(pr.id.c_str()) + "\"}}");
                            }
                        }
                        ImGui::PopID();
                    }
                } else {
                    ImGui::TextDisabled("  (nenhum participante na sala)");
                }

                // S11 Short one-time invites (host only) + U6 quick trigger
                if (ctx->netState == 2) {
                    ImGui::Spacing();
                    ImGui::Separator();
                    if (ImGui::SmallButton("Trazer todos para mim")) deferredAct = FLIM_ACT_FOLLOW_ME;
                    if (ctx->isLeader) {
                        ImGui::SameLine();
                        if (ImGui::SmallButton("Gerar convite curto (uso unico)")) {
                            send_coop(ctx, "{\"t\":\"coop\",\"action\":\"invite.create\",\"data\":{\"oneTime\":true,\"ttlSec\":300}}");
                        }
                        if (!g_invCopiedMsg.empty() && GetTickCount64() < g_invCopiedUntil) {
                            ImGui::SameLine();
                            ImGui::TextColored(ImVec4(0.45f, 0.90f, 0.55f, 1.0f), "%s", g_invCopiedMsg.c_str());
                        }
                        ULONGLONG now64 = GetTickCount64();
                        for (size_t ii = 0; ii < st.invites.size(); ii++) {
                            const auto &iv = st.invites[ii];
                            int rem = iv.leftSec - (int)((now64 >= iv.receivedAt) ? ((now64 - iv.receivedAt) / 1000) : 0);
                            if (rem <= 0) continue;
                            std::string disp = iv.code.size() == 6 ? (iv.code.substr(0, 3) + "-" + iv.code.substr(3)) : iv.code;
                            ImGui::PushID((int)ii + 600);
                            ImGui::Text("  [CONVITE] %s", disp.c_str());
                            ImGui::SameLine();
                            ImGui::TextDisabled("(%ds)", rem);
                            ImGui::SameLine();
                            if (ImGui::SmallButton("Copiar link")) {
                                std::string full = (ctx->baseLinkUrl && ctx->baseLinkUrl[0])
                                    ? (std::string(ctx->baseLinkUrl) + "/i/" + iv.code)
                                    : disp;
                                copy_utf8_to_clipboard(full);
                                g_invCopiedMsg = "Link copiado!";
                                g_invCopiedUntil = GetTickCount64() + 3000;
                            }
                            ImGui::SameLine(0, 4);
                            if (ImGui::SmallButton("Copiar cod")) {
                                copy_utf8_to_clipboard(disp);
                                g_invCopiedMsg = "Codigo copiado!";
                                g_invCopiedUntil = GetTickCount64() + 3000;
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

                // Sticky Notes on grid (Ctrl+Alt+N)
                if (ctx->netState == 2 && !st.notes.empty()) {
                    ImGui::Spacing();
                    ImGui::Separator();
                    char hkN = (ctx->hkNote && *ctx->hkNote) ? *ctx->hkNote : 'N';
                    ImGui::TextDisabled("NOTAS NA GRADE (Ctrl+Alt+%c):", hkN);
                    for (int ni = (int)st.notes.size() - 1; ni >= 0; ni--) {
                        const auto &nt = st.notes[ni];
                        ImGui::PushID(nt.id + 1200);
                        char loc[32];
                        if (nt.w == "pl") snprintf(loc, sizeof(loc), "PL c.%d", nt.x >= 0 ? (nt.x / 384 + 1) : 1);
                        else snprintf(loc, sizeof(loc), "Pat %d", nt.p);
                        ImVec4 ncol = parse_hex_color(nt.color, ImVec4(0.95f, 0.85f, 0.45f, 1.0f));
                        ImGui::TextDisabled("  [%s]", loc);
                        ImGui::SameLine();
                        ImGui::TextColored(ncol, "%s:", nt.by.c_str());
                        ImGui::SameLine();
                        ImGui::TextUnformatted(nt.text.c_str());
                        bool canDel = ctx->isLeader || (ctx->myId && nt.fromId == ctx->myId);
                        if (canDel) {
                            ImGui::SameLine();
                            if (ImGui::SmallButton("x")) {
                                send_coop(ctx, "{\"t\":\"coop\",\"action\":\"note.del\",\"data\":{\"id\":" +
                                          std::to_string(nt.id) + "}}");
                            }
                        }
                        ImGui::PopID();
                    }
                }

                // U7 Active claims + contention queue
                if (ctx->netState == 2) {
                    ImGui::Spacing();
                    ImGui::Separator();
                    char hkC = (ctx->hkClaim && *ctx->hkClaim) ? *ctx->hkClaim : 'K';
                    ImGui::TextDisabled("CLAIMS ATIVOS (Ctrl+Alt+%c para reivindicar):", hkC);
                    if (st.claims.empty()) {
                        ImGui::TextDisabled("  Nenhum pattern/compasso reivindicado.");
                    } else {
                        for (size_t ci = 0; ci < st.claims.size(); ci++) {
                            const auto &cl = st.claims[ci];
                            bool isMine = (ctx->myId && cl.ownerId == ctx->myId);
                            bool inQ = false;
                            for (const auto &q : cl.queue) if (ctx->myId && q.id == ctx->myId) inQ = true;
                            ImGui::PushID((int)ci + 400);
                            ImVec4 ocol = parse_hex_color(cl.ownerColor, ImVec4(0.90f, 0.92f, 0.95f, 1.0f));
                            ImGui::Text("  %s -> ", cl.label.c_str());
                            ImGui::SameLine(0, 0);
                            ImGui::TextColored(ocol, "%s", cl.ownerName.c_str());
                            if (!cl.queue.empty()) {
                                std::string qstr = " | fila: ";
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
                    }
                }

                // E6 Missing VSTs reported in room (or locally)
                if (!st.missingVsts.empty() || (ctx->localMissingVsts && ctx->localMissingVsts[0])) {
                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::TextColored(ImVec4(0.95f, 0.55f, 0.45f, 1.0f), "VSTS AUSENTES:");
                    if (ctx->localMissingVsts && ctx->localMissingVsts[0]) {
                        ImGui::TextWrapped("  [Voce] %s", ctx->localMissingVsts);
                    }
                    for (const auto &mv : st.missingVsts) {
                        if (ctx->myId && mv.userId == ctx->myId) continue;
                        std::string joined;
                        for (size_t i = 0; i < mv.plugins.size(); i++) {
                            if (i > 0) joined += ", ";
                            joined += mv.plugins[i];
                        }
                        ImGui::TextWrapped("  [%s] %s", mv.by.c_str(), joined.c_str());
                    }
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }

            // ---------------- TAB 1: CHAT (WhatsApp style global chat) ----------------
            if (ImGui::BeginTabItem("CHAT")) {
                ImGui::BeginChild("##chat_feed", ImVec2(0, -48), true);
                if (st.chat.empty()) {
                    ImGui::TextDisabled("Nenhuma mensagem ainda. Mande um oi para a sala!");
                } else {
                    for (const auto &cm : st.chat) {
                        bool isMe = (ctx->myId && cm.fromId == ctx->myId);
                        ImVec4 authorCol = parse_hex_color(cm.color, ImVec4(0.90f, 0.92f, 0.95f, 1.0f));

                        ImGui::PushStyleColor(ImGuiCol_ChildBg, isMe ? ImVec4(0.13f, 0.15f, 0.18f, 1.0f) : ImVec4(0.10f, 0.11f, 0.13f, 1.0f));
                        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 4.0f);
                        ImGui::PushID(cm.id);
                        ImGui::BeginChild("##msg", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Border);
                        ImGui::TextColored(authorCol, "%s", cm.by.c_str());
                        ImGui::SameLine();
                        ImGui::TextDisabled("%s", cm.time.c_str());
                        ImGui::TextWrapped("%s", cm.text.c_str());
                        ImGui::EndChild();
                        ImGui::PopID();
                        ImGui::PopStyleVar();
                        ImGui::PopStyleColor();
                    }
                }
                if (g_chatScrollBottom) {
                    ImGui::SetScrollHereY(1.0f);
                    g_chatScrollBottom = false;
                }
                ImGui::EndChild();

                // Bottom WhatsApp-style input bar
                float availW = ImGui::GetContentRegionAvail().x;
                ImGui::SetNextItemWidth(availW - 68.0f);
                bool enter = ImGui::InputTextWithHint("##chat_in", "Digite uma mensagem...", g_chatInput, sizeof(g_chatInput),
                                                      ImGuiInputTextFlags_EnterReturnsTrue);
                ImGui::SameLine();
                bool sendClick = ImGui::Button("Enviar", ImVec2(60, 0));
                if ((enter || sendClick) && g_chatInput[0]) {
                    if (ctx->netState == 2) {
                        send_coop(ctx, "{\"t\":\"coop\",\"action\":\"chat.send\",\"data\":{\"text\":\"" +
                                  json_escape(g_chatInput) + "\"}}");
                        g_chatInput[0] = 0;
                        g_chatScrollBottom = true;
                        if (enter) ImGui::SetKeyboardFocusHere(-1);
                    }
                }
                ImGui::EndTabItem();
            }

            // ---------------- TAB 2: VOTACAO ----------------
            if (ImGui::BeginTabItem("VOTACAO")) {
                ImGui::BeginChild("##tab_poll", ImVec2(0, -18), false);

                ImGui::SetNextItemWidth(235);
                ImGui::InputTextWithHint("##pq", "Pergunta da enquete...", g_pollQuestion, sizeof(g_pollQuestion));
                ImGui::SameLine();
                ImGui::Checkbox("Cega", &g_pollBlind);
                ImGui::SameLine();
                static const char *durLbls[4] = { "30s", "45s", "60s", "Manual" };
                ImGui::SetNextItemWidth(72);
                if (ImGui::BeginCombo("##pdur", durLbls[g_pollDurIdx])) {
                    for (int i = 0; i < 4; i++) {
                        if (ImGui::Selectable(durLbls[i], g_pollDurIdx == i)) g_pollDurIdx = i;
                    }
                    ImGui::EndCombo();
                }

                ImGui::SetNextItemWidth(145);
                ImGui::InputTextWithHint("##poa", "Opcao A", g_pollOptA, sizeof(g_pollOptA));
                ImGui::SameLine();
                ImGui::SetNextItemWidth(145);
                ImGui::InputTextWithHint("##pob", "Opcao B", g_pollOptB, sizeof(g_pollOptB));
                ImGui::SameLine();
                if (ImGui::Button("Criar") && g_pollQuestion[0] && ctx->netState == 2) {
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

            // ---------------- TAB 3: HISTORICO (read-only automatic session recorder) ----------------
            if (ImGui::BeginTabItem("HISTORICO")) {
                ImGui::TextDisabled("Registro automatico da sessao (%d edicoes)", st.totalOps);
                ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - 145);
                if (ImGui::SmallButton("Atualizar")) send_coop(ctx, "{\"t\":\"coop\",\"action\":\"sync\"}");
                ImGui::SameLine();
                if (ImGui::SmallButton("Exportar .md")) send_coop(ctx, "{\"t\":\"coop\",\"action\":\"export\",\"data\":{\"format\":\"md\"}}");
                if (!st.notice.empty() && GetTickCount64() < st.noticeUntil) {
                    ImGui::TextColored(ImVec4(0.45f, 0.90f, 0.55f, 1.0f), "%s", st.notice.c_str());
                }
                ImGui::Separator();

                ImGui::BeginChild("##hist_feed", ImVec2(0, -18), false);
                if (st.history.empty()) {
                    ImGui::TextDisabled("Nenhum evento registrado ainda.");
                } else {
                    for (int hi = (int)st.history.size() - 1; hi >= 0; hi--) {
                        const OvHistoryItem &ev = st.history[hi];
                        ImVec4 col = parse_hex_color(ev.color, ImVec4(0.88f, 0.90f, 0.94f, 1.0f));
                        ImGui::TextDisabled("[%s]", ev.time.c_str());
                        ImGui::SameLine();
                        ImGui::TextColored(col, "%s", ev.by.c_str());
                        ImGui::SameLine();
                        ImGui::TextWrapped("%s", ev.text.c_str());
                    }
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }

            // ---------------- TAB 4: PERSONALIZAR (Name + FL Studio Color Wheel synced to everyone) ----------------
            if (ImGui::BeginTabItem("PERSONALIZAR")) {
                ImGui::BeginChild("##tab_pers", ImVec2(0, -18), false);

                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("Seu nome:");
                ImGui::SameLine();
                ImGui::SetNextItemWidth(190);
                ImGui::InputText("##pname", g_profName, sizeof(g_profName));
                ImGui::SameLine();
                if (ImGui::Button("Aplicar para todos")) {
                    COLORREF newRgb = RGB((int)(g_profCol[0] * 255.0f + 0.5f),
                                          (int)(g_profCol[1] * 255.0f + 0.5f),
                                          (int)(g_profCol[2] * 255.0f + 0.5f));
                    if (ctx->on_apply_profile) ctx->on_apply_profile(g_profName, newRgb);
                    g_profSavedMsg = ctx->netState == 2 ? "Nome e cor atualizados para todos!" : "Salvo! Sera aplicado ao conectar.";
                    g_profSavedUntil = GetTickCount64() + 3500;
                }
                if (!g_profSavedMsg.empty() && GetTickCount64() < g_profSavedUntil) {
                    ImGui::TextColored(ImVec4(0.45f, 0.90f, 0.55f, 1.0f), "%s", g_profSavedMsg.c_str());
                }

                ImGui::Spacing();
                ImGui::TextDisabled("Sua cor (aparece no seu cursor e chat para os outros):");
                ImGui::SetNextItemWidth(170.0f);
                ImGuiColorEditFlags cf = ImGuiColorEditFlags_PickerHueWheel | ImGuiColorEditFlags_NoAlpha |
                                         ImGuiColorEditFlags_NoSidePreview | ImGuiColorEditFlags_DisplayHex;
                ImGui::ColorPicker3("##fl_wheel", g_profCol, cf);

                ImGui::SameLine();
                ImGui::BeginGroup();
                ImGui::TextDisabled("Como os outros te veem:");
                ImVec4 previewCol(g_profCol[0], g_profCol[1], g_profCol[2], 1.0f);
                ImGui::TextColored(previewCol, "  [>] %s", g_profName[0] ? g_profName : "Voce");
                ImGui::Spacing();
                ImGui::TextDisabled("No chat:");
                ImGui::TextColored(previewCol, "  %s:", g_profName[0] ? g_profName : "Voce");
                ImGui::SameLine();
                ImGui::TextUnformatted("olha esse 808");
                ImGui::Spacing();
                ImGui::TextDisabled("Clique em 'Aplicar para todos'\npara atualizar na sala.");
                ImGui::EndGroup();

                ImGui::EndChild();
                ImGui::EndTabItem();
            }

            // ---------------- TAB 5: ATALHOS (Shortcuts reference, remapper & quick triggers) ----------------
            if (ImGui::BeginTabItem("ATALHOS")) {
                ImGui::BeginChild("##tab_hk", ImVec2(0, -18), false);

                char hHud    = (ctx->hkHud    && *ctx->hkHud)    ? *ctx->hkHud    : 'O';
                char hChat   = (ctx->hkChat   && *ctx->hkChat)   ? *ctx->hkChat   : 'T';
                char hStamp  = (ctx->hkStamp  && *ctx->hkStamp)  ? *ctx->hkStamp  : 'R';
                char hClaim  = (ctx->hkClaim  && *ctx->hkClaim)  ? *ctx->hkClaim  : 'K';
                char hNote   = (ctx->hkNote   && *ctx->hkNote)   ? *ctx->hkNote   : 'N';
                char hFollow = (ctx->hkFollow && *ctx->hkFollow) ? *ctx->hkFollow : 'F';

                // Capture A-Z when user clicked "Alterar" on a shortcut row
                if (g_hkCapturing >= 0 && g_hkCapturing < 6) {
                    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                        g_hkCapturing = -1;
                    } else {
                        for (int k = 0; k < 26; k++) {
                            if (ImGui::IsKeyPressed((ImGuiKey)(ImGuiKey_A + k))) {
                                char picked = (char)('A' + k);
                                char *slots[6] = { &hHud, &hChat, &hStamp, &hClaim, &hNote, &hFollow };
                                char oldVal = *slots[g_hkCapturing];
                                // Swap if another flim shortcut already uses this key
                                for (int s = 0; s < 6; s++) {
                                    if (s != g_hkCapturing && *slots[s] == picked) *slots[s] = oldVal;
                                }
                                *slots[g_hkCapturing] = picked;
                                if (ctx->hkHud)    *ctx->hkHud    = hHud;
                                if (ctx->hkChat)   *ctx->hkChat   = hChat;
                                if (ctx->hkStamp)  *ctx->hkStamp  = hStamp;
                                if (ctx->hkClaim)  *ctx->hkClaim  = hClaim;
                                if (ctx->hkNote)   *ctx->hkNote   = hNote;
                                if (ctx->hkFollow) *ctx->hkFollow = hFollow;
                                if (ctx->on_save_hotkeys) ctx->on_save_hotkeys(hHud, hChat, hStamp, hClaim, hNote, hFollow);
                                g_hkCapturing = -1;
                                g_hkSavedMsg = "Atalho salvo em flim.ini!";
                                g_hkSavedUntil = GetTickCount64() + 3000;
                                break;
                            }
                        }
                    }
                }

                ImGui::TextDisabled("Atalhos globais com o FL Studio em foco (sem conflito com o FL):");
                ImGui::Spacing();

                if (ImGui::BeginTable("##hk_tbl", 4, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                    ImGui::TableSetupColumn("Acao", ImGuiTableColumnFlags_WidthStretch, 2.2f);
                    ImGui::TableSetupColumn("Atalho", ImGuiTableColumnFlags_WidthFixed, 128.0f);
                    ImGui::TableSetupColumn("Tecla", ImGuiTableColumnFlags_WidthFixed, 76.0f);
                    ImGui::TableSetupColumn("Usar", ImGuiTableColumnFlags_WidthFixed, 66.0f);
                    ImGui::TableHeadersRow();

                    auto drawRow = [&](int slotIdx, const char *label, const char *comboTxt, bool editable, const char *useLbl, int useAct) {
                        ImGui::TableNextRow();
                        ImGui::PushID(slotIdx + 900);
                        ImGui::TableSetColumnIndex(0);
                        ImGui::AlignTextToFramePadding();
                        ImGui::TextUnformatted(label);

                        ImGui::TableSetColumnIndex(1);
                        if (editable && g_hkCapturing == slotIdx) {
                            ImGui::TextColored(ImVec4(0.95f, 0.85f, 0.40f, 1.0f), "Aperte A-Z...");
                        } else {
                            ImGui::TextColored(ImVec4(0.85f, 0.92f, 1.0f, 1.0f), "%s", comboTxt);
                        }

                        ImGui::TableSetColumnIndex(2);
                        if (editable) {
                            if (ImGui::SmallButton(g_hkCapturing == slotIdx ? "Cancelar" : "Alterar")) {
                                g_hkCapturing = (g_hkCapturing == slotIdx) ? -1 : slotIdx;
                            }
                        } else {
                            ImGui::TextDisabled("Fixo");
                        }

                        ImGui::TableSetColumnIndex(3);
                        if (useLbl && useAct != FLIM_ACT_NONE) {
                            bool onlineOk = (ctx->netState == 2 || useAct == FLIM_ACT_TOGGLE_EXPAND);
                            if (!onlineOk) ImGui::BeginDisabled();
                            if (ImGui::SmallButton(useLbl)) deferredAct = useAct;
                            if (!onlineOk) ImGui::EndDisabled();
                        } else {
                            ImGui::TextDisabled("-");
                        }
                        ImGui::PopID();
                    };

                    char bHud[24], bChat[24], bStamp[24], bClaim[24], bNote[24], bFollow[24];
                    snprintf(bHud,    sizeof(bHud),    "Ctrl+Alt+%c", hHud);
                    snprintf(bChat,   sizeof(bChat),   "Ctrl+Alt+%c", hChat);
                    snprintf(bStamp,  sizeof(bStamp),  "Ctrl+Alt+%c", hStamp);
                    snprintf(bClaim,  sizeof(bClaim),  "Ctrl+Alt+%c", hClaim);
                    snprintf(bNote,   sizeof(bNote),   "Ctrl+Alt+%c", hNote);
                    snprintf(bFollow, sizeof(bFollow), "Ctrl+Alt+%c", hFollow);

                    drawRow(0,  "Expandir / recolher HUD",   bHud,              true,  "Alternar", FLIM_ACT_TOGGLE_EXPAND);
                    drawRow(-1, "Ping visual na grade",      "Ctrl+Alt+Clique", false, nullptr,    FLIM_ACT_NONE);
                    drawRow(1,  "Cursor Chat (flutua 5s)",   bChat,             true,  "Abrir",    FLIM_ACT_CURSOR_CHAT);
                    drawRow(2,  "Reaction Stamp (30s)",      bStamp,            true,  "Reagir",   FLIM_ACT_STAMP_MENU);
                    drawRow(3,  "Claim (pattern/compasso)",  bClaim,            true,  "Marcar",   FLIM_ACT_CLAIM_CUR);
                    drawRow(4,  "Sticky Note na grade",      bNote,             true,  "Fixar",    FLIM_ACT_STICKY_NOTE);
                    drawRow(5,  "Trazer todos para mim",     bFollow,           true,  "Chamar",   FLIM_ACT_FOLLOW_ME);

                    ImGui::EndTable();
                }

                ImGui::Spacing();
                if (ImGui::SmallButton("Restaurar padrao (O, T, R, K, N, F)")) {
                    g_hkCapturing = -1;
                    if (ctx->hkHud)    *ctx->hkHud    = 'O';
                    if (ctx->hkChat)   *ctx->hkChat   = 'T';
                    if (ctx->hkStamp)  *ctx->hkStamp  = 'R';
                    if (ctx->hkClaim)  *ctx->hkClaim  = 'K';
                    if (ctx->hkNote)   *ctx->hkNote   = 'N';
                    if (ctx->hkFollow) *ctx->hkFollow = 'F';
                    if (ctx->on_save_hotkeys) ctx->on_save_hotkeys('O', 'T', 'R', 'K', 'N', 'F');
                    g_hkSavedMsg = "Atalhos restaurados para o padrao!";
                    g_hkSavedUntil = GetTickCount64() + 3000;
                }
                if (!g_hkSavedMsg.empty() && GetTickCount64() < g_hkSavedUntil) {
                    ImGui::SameLine();
                    ImGui::TextColored(ImVec4(0.45f, 0.90f, 0.55f, 1.0f), "%s", g_hkSavedMsg.c_str());
                }

                ImGui::Spacing();
                ImGui::Separator();
                ImGui::TextWrapped("Dica: Ping visual e Reaction Stamp usam a coordenada musical exata sob o mouse na Playlist ou Piano Roll (acompanham zoom e scroll de todos).");
                ImGui::TextWrapped("Claim marca o Pattern atual (ou bloco de 4 compassos se o mouse estiver na Playlist) e cria fila automatica se outro participante tentar editar o mesmo trecho.");

                ImGui::EndChild();
                ImGui::EndTabItem();
            } else {
                g_hkCapturing = -1;
            }

            ImGui::EndTabBar();
        }

        char fHud = (ctx->hkHud && *ctx->hkHud) ? *ctx->hkHud : 'O';
        char fChat = (ctx->hkChat && *ctx->hkChat) ? *ctx->hkChat : 'T';
        char fStamp = (ctx->hkStamp && *ctx->hkStamp) ? *ctx->hkStamp : 'R';
        char fClaim = (ctx->hkClaim && *ctx->hkClaim) ? *ctx->hkClaim : 'K';
        char fNote = (ctx->hkNote && *ctx->hkNote) ? *ctx->hkNote : 'N';
        char fFollow = (ctx->hkFollow && *ctx->hkFollow) ? *ctx->hkFollow : 'F';
        ImGui::TextDisabled("Ctrl+Alt+%c:HUD | Clique:Ping | %c:Chat | %c:Stamp | %c:Claim | %c:Nota | %c:Seguir",
                            fHud, fChat, fStamp, fClaim, fNote, fFollow);
    }

    ImGui::End();

    ImGui::Render();
    const float clearClr[4] = { 0.067f, 0.071f, 0.078f, 1.0f };
    g_d3dCtx->OMSetRenderTargets(1, &g_rtv, nullptr);
    g_d3dCtx->ClearRenderTargetView(g_rtv, clearClr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    g_swap->Present(0, 0);

    g_inRender = 0;
    return deferredAct;
}
