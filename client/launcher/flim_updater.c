// Self-updater for flim.exe + flim_engine.dll via GitHub Releases (WinHTTP, HTTPS-only, SHA-256 verified).
// Runs in flim.exe before FL Studio starts so flim_engine.dll is unlocked and replaceable.
#include "flim_updater.h"
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../common/flim_version.h"
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")

#ifndef FLIM_UPDATE_REPO
#define FLIM_UPDATE_REPO L"Offrain-code/flcoop"
#endif

static void flim_upd_cleanup_old(const wchar_t *exeDir) {
    wchar_t p[MAX_PATH * 2];
    swprintf_s(p, MAX_PATH * 2, L"%s\\flcoop.exe.old", exeDir);        DeleteFileW(p);
    swprintf_s(p, MAX_PATH * 2, L"%s\\flcoop_engine.dll.old", exeDir); DeleteFileW(p);
    swprintf_s(p, MAX_PATH * 2, L"%s\\flcoop-server.exe.old", exeDir); DeleteFileW(p);
    swprintf_s(p, MAX_PATH * 2, L"%s\\flcoop.exe.new", exeDir);        DeleteFileW(p);
    swprintf_s(p, MAX_PATH * 2, L"%s\\flcoop_engine.dll.new", exeDir); DeleteFileW(p);
}

// Compute lowercase hex SHA-256 of a file using Windows CNG (BCrypt). Returns 1 on success.
static int flim_sha256_file(const wchar_t *path, char hexOut[65]) {
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    HANDLE hf = INVALID_HANDLE_VALUE;
    BYTE digest[32], buf[16384];
    DWORD rd = 0;
    int ok = 0;

    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0) goto done;
    if (BCryptCreateHash(alg, &hash, NULL, 0, NULL, 0, 0) != 0) goto done;
    hf = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (hf == INVALID_HANDLE_VALUE) goto done;
    while (ReadFile(hf, buf, sizeof(buf), &rd, NULL) && rd > 0) {
        if (BCryptHashData(hash, buf, rd, 0) != 0) goto done;
    }
    if (BCryptFinishHash(hash, digest, 32, 0) != 0) goto done;
    for (int i = 0; i < 32; i++) sprintf_s(hexOut + i * 2, 3, "%02x", digest[i]);
    hexOut[64] = 0;
    ok = 1;
done:
    if (hf != INVALID_HANDLE_VALUE) CloseHandle(hf);
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

// Extract expected 64-char SHA-256 hex for `fileName` from SHA256SUMS.txt ("<hash>  <name>").
static int flim_find_sha256(const char *sums, const char *fileName, char hexOut[65]) {
    const char *p = sums;
    while (p && *p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        if (len >= 66) {
            const char *nameStart = p + 64;
            while (nameStart < p + len && (*nameStart == ' ' || *nameStart == '\t' || *nameStart == '*')) nameStart++;
            size_t nlen = (size_t)((p + len) - nameStart);
            while (nlen > 0 && (nameStart[nlen - 1] == '\r' || nameStart[nlen - 1] == ' ')) nlen--;
            if (nlen == strlen(fileName) && _strnicmp(nameStart, fileName, nlen) == 0) {
                memcpy(hexOut, p, 64);
                hexOut[64] = 0;
                return 1;
            }
        }
        p = eol ? eol + 1 : NULL;
    }
    return 0;
}

// Fetch an HTTPS URL (following HTTPS redirects) into a heap buffer or a file. Returns 1 on HTTP 200.
static int flim_http_fetch(const wchar_t *url, char **outBuf, DWORD *outLen, const wchar_t *outFile,
                           int connectMs, int recvMs) {
    URL_COMPONENTSW uc;
    wchar_t host[256] = L"", path[2048] = L"";
    HINTERNET ses = NULL, con = NULL, req = NULL;
    DWORD status = 0, stSz = sizeof(status), avail = 0, rd = 0;
    HANDLE hf = INVALID_HANDLE_VALUE;
    char *buf = NULL;
    DWORD cap = 0, len = 0;
    int ok = 0;

    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;  uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(url, 0, 0, &uc)) return 0;
    if (uc.nScheme != INTERNET_SCHEME_HTTPS) return 0; // HTTPS strictly required

    ses = WinHttpOpen(L"flcoop-updater/" FLIM_VERSION_W, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return 0;
    WinHttpSetTimeouts(ses, connectMs, connectMs, connectMs, recvMs);
    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(ses, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));

    con = WinHttpConnect(ses, host, uc.nPort, 0);
    if (!con) goto done;
    req = WinHttpOpenRequest(con, L"GET", path[0] ? path : L"/", NULL, WINHTTP_NO_REFERER,
                             WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!req) goto done;
    WinHttpAddRequestHeaders(req, L"Accept: application/vnd.github+json\r\n", (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);
    if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, NULL, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, NULL)) goto done;
    if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &stSz, WINHTTP_NO_HEADER_INDEX) || status != 200)
        goto done;

    if (outFile) {
        hf = CreateFileW(outFile, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hf == INVALID_HANDLE_VALUE) goto done;
    }

    for (;;) {
        avail = 0;
        if (!WinHttpQueryDataAvailable(req, &avail)) goto done;
        if (avail == 0) break;
        if (outFile) {
            char tmp[16384];
            while (avail > 0) {
                DWORD chunk = avail > sizeof(tmp) ? (DWORD)sizeof(tmp) : avail;
                if (!WinHttpReadData(req, tmp, chunk, &rd) || rd == 0) goto done;
                DWORD wr = 0;
                if (!WriteFile(hf, tmp, rd, &wr, NULL) || wr != rd) goto done;
                avail -= rd;
            }
        } else {
            if (len + avail + 1 > 512 * 1024) goto done;
            if (len + avail + 1 > cap) {
                DWORD ncap = cap ? cap * 2 : 16384;
                while (ncap < len + avail + 1) ncap *= 2;
                char *nb = (char *)realloc(buf, ncap);
                if (!nb) goto done;
                buf = nb; cap = ncap;
            }
            if (!WinHttpReadData(req, buf + len, avail, &rd)) goto done;
            len += rd;
        }
    }
    if (outBuf) {
        if (!buf) { buf = (char *)malloc(1); len = 0; }
        if (buf) buf[len] = 0;
        *outBuf = buf; buf = NULL;
        if (outLen) *outLen = len;
    }
    ok = 1;

done:
    if (hf != INVALID_HANDLE_VALUE) CloseHandle(hf);
    if (!ok && outFile) DeleteFileW(outFile);
    free(buf);
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    if (ses) WinHttpCloseHandle(ses);
    return ok;
}

static int flim_json_str(const char *start, const char *key, char *out, int cap) {
    char pat[128];
    sprintf_s(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(start, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == ':' || *p == '\r' || *p == '\n') p++;
    if (*p != '"') return 0;
    p++;
    int n = 0;
    while (*p && *p != '"' && n < cap - 1) {
        if (*p == '\\' && p[1]) p++;
        out[n++] = *p++;
    }
    out[n] = 0;
    return n > 0;
}

static int flim_find_asset_url(const char *json, const char *assetName, wchar_t *outW, int capW) {
    char pat[128], url[1024];
    sprintf_s(pat, sizeof(pat), "\"name\":\"%s\"", assetName);
    const char *p = strstr(json, pat);
    if (!p) {
        sprintf_s(pat, sizeof(pat), "\"name\": \"%s\"", assetName);
        p = strstr(json, pat);
    }
    if (!p) return 0;
    if (!flim_json_str(p, "browser_download_url", url, sizeof(url))) return 0;
    return MultiByteToWideChar(CP_UTF8, 0, url, -1, outW, capW) > 0;
}

static int flim_is_valid_pe(const wchar_t *path) {
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER sz;
    char hdr[2] = { 0, 0 };
    DWORD rd = 0;
    int ok = GetFileSizeEx(h, &sz) && sz.QuadPart >= 16384 &&
             ReadFile(h, hdr, 2, &rd, NULL) && rd == 2 && hdr[0] == 'M' && hdr[1] == 'Z';
    CloseHandle(h);
    return ok;
}

static const char *flim_strip_v(const char *s) {
    if (s[0] == 'v' || s[0] == 'V') s++;
    if (s[0] == '.') s++;
    return s;
}

static void flim_parse_ver4(const char *s, int v[4]) {
    v[0] = v[1] = v[2] = v[3] = 0;
    if (!s) return;
    for (int i = 0; i < 4 && *s; i++) {
        v[i] = atoi(s);
        while (*s && *s != '.') s++;
        if (*s == '.') s++;
    }
}

static int flim_compare_versions(const char *a, const char *b) {
    int va[4], vb[4];
    flim_parse_ver4(a, va);
    flim_parse_ver4(b, vb);
    for (int i = 0; i < 4; i++) {
        if (va[i] != vb[i]) return va[i] > vb[i] ? 1 : -1;
    }
    return 0;
}

static int flim_extract_zip(const wchar_t *zipPath, const wchar_t *destDir) {
    wchar_t sysDir[MAX_PATH], tarExe[MAX_PATH], cmd[MAX_PATH * 5];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si)); si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));
    if (!GetSystemDirectoryW(sysDir, MAX_PATH)) wcscpy_s(sysDir, MAX_PATH, L"C:\\Windows\\System32");
    swprintf_s(tarExe, MAX_PATH, L"%s\\tar.exe", sysDir);
    swprintf_s(cmd, MAX_PATH * 5, L"\"%s\" -xf \"%s\" -C \"%s\"", tarExe, zipPath, destDir);
    if (!CreateProcessW(tarExe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, destDir, &si, &pi))
        return 0;
    DWORD wr = WaitForSingleObject(pi.hProcess, 60000);
    DWORD code = 1;
    if (wr == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return wr == WAIT_OBJECT_0 && code == 0;
}

static void flim_cleanup_upd_dir(const wchar_t *dir) {
    const wchar_t *files[] = {
        L"flcoop-windows-x64.zip", L"flcoop.exe", L"flcoop_engine.dll",
        L"flcoop-server.exe", L"SHA256SUMS.txt"
    };
    wchar_t p[MAX_PATH * 2];
    for (int i = 0; i < 5; i++) {
        swprintf_s(p, MAX_PATH * 2, L"%s\\%s", dir, files[i]);
        DeleteFileW(p);
    }
    RemoveDirectoryW(dir);
}

// Phase 5: Option 1 dark update prompt (#1C2127 bg, #262D35 buttons, #3B4450 1px border, Segoe UI)
typedef struct {
    const wchar_t *msg;
    int result;
    int done;
    int hoverBtn; // 1 = yes, 2 = no
    RECT rcYes;
    RECT rcNo;
} FlimUpdDlg;

static LRESULT CALLBACK flim_upd_dlg_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    FlimUpdDlg *st = (FlimUpdDlg *)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (m == WM_CREATE) {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lp;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return 0;
    }
    if (!st) return DefWindowProcW(h, m, wp, lp);
    if (m == WM_KEYDOWN) {
        if (wp == VK_RETURN) { st->result = 1; st->done = 1; DestroyWindow(h); return 0; }
        if (wp == VK_ESCAPE) { st->result = 0; st->done = 1; DestroyWindow(h); return 0; }
    }
    if (m == WM_MOUSEMOVE) {
        POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
        int hv = PtInRect(&st->rcYes, pt) ? 1 : (PtInRect(&st->rcNo, pt) ? 2 : 0);
        if (hv != st->hoverBtn) { st->hoverBtn = hv; InvalidateRect(h, NULL, FALSE); }
        return 0;
    }
    if (m == WM_LBUTTONDOWN) {
        POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
        if (PtInRect(&st->rcYes, pt)) { st->result = 1; st->done = 1; DestroyWindow(h); return 0; }
        if (PtInRect(&st->rcNo, pt))  { st->result = 0; st->done = 1; DestroyWindow(h); return 0; }
        ReleaseCapture();
        SendMessageW(h, WM_NCLBUTTONDOWN, HTCAPTION, 0);
        return 0;
    }
    if (m == WM_CLOSE) { st->result = 0; st->done = 1; DestroyWindow(h); return 0; }
    if (m == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        HBRUSH bg = CreateSolidBrush(RGB(0x1C, 0x21, 0x27));
        HPEN bd = CreatePen(PS_SOLID, 1, RGB(0x3B, 0x44, 0x50));
        HGDIOBJ ob = SelectObject(dc, bg), op = SelectObject(dc, bd);
        Rectangle(dc, 0, 0, rc.right, rc.bottom);
        SelectObject(dc, ob); SelectObject(dc, op);
        DeleteObject(bg); DeleteObject(bd);

        HFONT fTitle = CreateFontW(-17, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        HFONT fBody  = CreateFontW(-14, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        SetBkMode(dc, TRANSPARENT);
        HGDIOBJ of = SelectObject(dc, fTitle);
        SetTextColor(dc, RGB(0xF0, 0xF2, 0xF5));
        RECT tr = { 20, 16, rc.right - 20, 42 };
        DrawTextW(dc, L"flcoop \x00B7 Atualiza\x00E7\x00E3o Dispon\x00EDvel", -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        HPEN sep = CreatePen(PS_SOLID, 1, RGB(0x3B, 0x44, 0x50));
        op = SelectObject(dc, sep);
        MoveToEx(dc, 20, 48, NULL); LineTo(dc, rc.right - 20, 48);
        SelectObject(dc, op); DeleteObject(sep);

        SelectObject(dc, fBody);
        SetTextColor(dc, RGB(0xC8, 0xD0, 0xDA));
        RECT mr = { 20, 58, rc.right - 20, rc.bottom - 58 };
        DrawTextW(dc, st->msg, -1, &mr, DT_LEFT | DT_WORDBREAK);

        // Buttons: Atualizar agora (primary) + Depois
        SetRect(&st->rcYes, 20, rc.bottom - 46, 170, rc.bottom - 16);
        SetRect(&st->rcNo,  180, rc.bottom - 46, 276, rc.bottom - 16);
        for (int bi = 1; bi <= 2; bi++) {
            RECT br = (bi == 1) ? st->rcYes : st->rcNo;
            COLORREF fill = (bi == 1)
                ? (st->hoverBtn == 1 ? RGB(0x2F, 0x43, 0x54) : RGB(0x26, 0x36, 0x44))
                : (st->hoverBtn == 2 ? RGB(0x2F, 0x38, 0x42) : RGB(0x26, 0x2D, 0x35));
            COLORREF bclr = (bi == 1) ? RGB(0x3D, 0xC8, 0xFF) : RGB(0x3B, 0x44, 0x50);
            HBRUSH bb = CreateSolidBrush(fill);
            HPEN bp = CreatePen(PS_SOLID, 1, bclr);
            ob = SelectObject(dc, bb); op = SelectObject(dc, bp);
            RoundRect(dc, br.left, br.top, br.right, br.bottom, 6, 6);
            SelectObject(dc, ob); SelectObject(dc, op);
            DeleteObject(bb); DeleteObject(bp);
            SetTextColor(dc, RGB(0xF0, 0xF2, 0xF5));
            DrawTextW(dc, bi == 1 ? L"Atualizar agora" : L"Depois", -1, &br, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }

        SelectObject(dc, of);
        DeleteObject(fTitle); DeleteObject(fBody);
        EndPaint(h, &ps);
        return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

static int flim_upd_prompt_dark(const wchar_t *msg) {
    WNDCLASSW wc; memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = flim_upd_dlg_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"FlimUpdDarkDlg";
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    RegisterClassW(&wc);

    FlimUpdDlg st; memset(&st, 0, sizeof(st));
    st.msg = msg;
    int W = 400, H = 224;
    int x = (GetSystemMetrics(SM_CXSCREEN) - W) / 2;
    int y = (GetSystemMetrics(SM_CYSCREEN) - H) / 2;
    HWND hw = CreateWindowExW(WS_EX_TOPMOST, L"FlimUpdDarkDlg", L"flcoop", WS_POPUP | WS_VISIBLE,
                              x, y, W, H, NULL, NULL, wc.hInstance, &st);
    if (!hw) return 0;
    SetForegroundWindow(hw);
    MSG gm;
    while (!st.done && GetMessageW(&gm, NULL, 0, 0) > 0) {
        TranslateMessage(&gm);
        DispatchMessageW(&gm);
    }
    return st.result;
}

// Returns 1 if an update was applied and the new flcoop.exe was relaunched (caller should exit 0).
int flim_check_and_update(void) {
    wchar_t exePath[MAX_PATH * 2], exeDir[MAX_PATH * 2];
    wchar_t apiUrl[512], zipUrl[1024], sumsUrl[1024];
    char *json = NULL, *sums = NULL;
    char tag[64] = "", expZip[65] = "", gotZip[65] = "";
    char expExe[65] = "", expDll[65] = "", gotExe[65] = "", gotDll[65] = "";

    if (!GetModuleFileNameW(NULL, exePath, MAX_PATH * 2)) return 0;
    wcscpy_s(exeDir, MAX_PATH * 2, exePath);
    wchar_t *slash = wcsrchr(exeDir, L'\\');
    if (!slash) return 0;
    *slash = 0;

    flim_upd_cleanup_old(exeDir);

    swprintf_s(apiUrl, 512, L"https://api.github.com/repos/%s/releases/latest", FLIM_UPDATE_REPO);
    if (!flim_http_fetch(apiUrl, &json, NULL, NULL, 2500, 3500) || !json) return 0;
    if (!flim_json_str(json, "tag_name", tag, sizeof(tag))) { free(json); return 0; }

    const char *remoteVer = flim_strip_v(tag);
    if (flim_compare_versions(remoteVer, FLIM_VERSION) <= 0) { free(json); return 0; }

    if (!flim_find_asset_url(json, "flcoop-windows-x64.zip", zipUrl, 1024) ||
        !flim_find_asset_url(json, "SHA256SUMS.txt", sumsUrl, 1024)) {
        free(json);
        return 0;
    }
    free(json);

    wchar_t remoteW[64], prompt[512];
    MultiByteToWideChar(CP_UTF8, 0, remoteVer, -1, remoteW, 64);
    swprintf_s(prompt, 512,
               L"Nova vers\x00E3o do flcoop dispon\x00EDvel!\n\nAtual: v%s\nNova:  v%s\n\nDeseja atualizar automaticamente agora?",
               FLIM_VERSION_W, remoteW);
    if (!flim_upd_prompt_dark(prompt))
        return 0;

    if (!flim_http_fetch(sumsUrl, &sums, NULL, NULL, 5000, 15000) || !sums) {
        free(sums);
        MessageBoxW(NULL, L"Falha ao baixar SHA256SUMS.txt da release. Mantendo vers\x00E3o atual.",
                    L"flcoop", MB_OK | MB_ICONWARNING);
        return 0;
    }

    wchar_t tmpRoot[MAX_PATH], updDir[MAX_PATH * 2], zipPath[MAX_PATH * 2];
    if (!GetTempPathW(MAX_PATH, tmpRoot)) { free(sums); return 0; }
    swprintf_s(updDir, MAX_PATH * 2, L"%sflcoop_upd_%lu", tmpRoot, GetCurrentProcessId());
    CreateDirectoryW(updDir, NULL);
    swprintf_s(zipPath, MAX_PATH * 2, L"%s\\flcoop-windows-x64.zip", updDir);

    if (!flim_http_fetch(zipUrl, NULL, NULL, zipPath, 5000, 120000)) {
        free(sums);
        flim_cleanup_upd_dir(updDir);
        MessageBoxW(NULL, L"Falha ao baixar flcoop-windows-x64.zip. Mantendo vers\x00E3o atual.",
                    L"flcoop", MB_OK | MB_ICONWARNING);
        return 0;
    }

    if (flim_find_sha256(sums, "flcoop-windows-x64.zip", expZip) &&
        (!flim_sha256_file(zipPath, gotZip) || _stricmp(gotZip, expZip) != 0)) {
        free(sums);
        flim_cleanup_upd_dir(updDir);
        MessageBoxW(NULL, L"Falha na verifica\x00E7\x00E3o SHA-256 de flcoop-windows-x64.zip. Mantendo vers\x00E3o atual.",
                    L"flcoop", MB_OK | MB_ICONWARNING);
        return 0;
    }

    if (!flim_extract_zip(zipPath, updDir)) {
        free(sums);
        flim_cleanup_upd_dir(updDir);
        MessageBoxW(NULL, L"Falha ao extrair flcoop-windows-x64.zip. Mantendo vers\x00E3o atual.",
                    L"flcoop", MB_OK | MB_ICONWARNING);
        return 0;
    }

    wchar_t extExe[MAX_PATH * 2], extDll[MAX_PATH * 2], extSrv[MAX_PATH * 2];
    swprintf_s(extExe, MAX_PATH * 2, L"%s\\flcoop.exe", updDir);
    swprintf_s(extDll, MAX_PATH * 2, L"%s\\flcoop_engine.dll", updDir);
    swprintf_s(extSrv, MAX_PATH * 2, L"%s\\flcoop-server.exe", updDir);

    if (!flim_find_sha256(sums, "flcoop.exe", expExe) ||
        !flim_find_sha256(sums, "flcoop_engine.dll", expDll) ||
        !flim_is_valid_pe(extExe) || !flim_is_valid_pe(extDll) ||
        !flim_sha256_file(extExe, gotExe) || !flim_sha256_file(extDll, gotDll) ||
        _stricmp(gotExe, expExe) != 0 || _stricmp(gotDll, expDll) != 0) {
        free(sums);
        flim_cleanup_upd_dir(updDir);
        MessageBoxW(NULL, L"Falha na verifica\x00E7\x00E3o SHA-256 do pacote de atualiza\x00E7\x00E3o. Mantendo vers\x00E3o atual.",
                    L"flcoop", MB_OK | MB_ICONWARNING);
        return 0;
    }

    wchar_t exeNew[MAX_PATH * 2], dllNew[MAX_PATH * 2], exeOld[MAX_PATH * 2], dllOld[MAX_PATH * 2], dllPath[MAX_PATH * 2];
    swprintf_s(exeNew, MAX_PATH * 2, L"%s\\flcoop.exe.new", exeDir);
    swprintf_s(dllNew, MAX_PATH * 2, L"%s\\flcoop_engine.dll.new", exeDir);
    swprintf_s(exeOld, MAX_PATH * 2, L"%s\\flcoop.exe.old", exeDir);
    swprintf_s(dllOld, MAX_PATH * 2, L"%s\\flcoop_engine.dll.old", exeDir);
    swprintf_s(dllPath, MAX_PATH * 2, L"%s\\flcoop_engine.dll", exeDir);

    if (!CopyFileW(extExe, exeNew, FALSE) || !CopyFileW(extDll, dllNew, FALSE)) {
        free(sums);
        DeleteFileW(exeNew); DeleteFileW(dllNew);
        flim_cleanup_upd_dir(updDir);
        MessageBoxW(NULL, L"N\x00E3o foi poss\x00EDvel preparar os arquivos da atualiza\x00E7\x00E3o.",
                    L"flcoop", MB_OK | MB_ICONWARNING);
        return 0;
    }

    int swappedExe = MoveFileExW(exePath, exeOld, MOVEFILE_REPLACE_EXISTING) &&
                     MoveFileExW(exeNew, exePath, MOVEFILE_REPLACE_EXISTING);
    int swappedDll = swappedExe &&
                     (GetFileAttributesW(dllPath) == INVALID_FILE_ATTRIBUTES ||
                      MoveFileExW(dllPath, dllOld, MOVEFILE_REPLACE_EXISTING)) &&
                     MoveFileExW(dllNew, dllPath, MOVEFILE_REPLACE_EXISTING);
    if (!swappedDll) {
        free(sums);
        if (GetFileAttributesW(exeOld) != INVALID_FILE_ATTRIBUTES) MoveFileExW(exeOld, exePath, MOVEFILE_REPLACE_EXISTING);
        if (GetFileAttributesW(dllOld) != INVALID_FILE_ATTRIBUTES) MoveFileExW(dllOld, dllPath, MOVEFILE_REPLACE_EXISTING);
        DeleteFileW(exeNew); DeleteFileW(dllNew);
        flim_cleanup_upd_dir(updDir);
        MessageBoxW(NULL, L"N\x00E3o foi poss\x00EDvel substituir os arquivos (feche o FL Studio se estiver aberto).",
                    L"flcoop", MB_OK | MB_ICONWARNING);
        return 0;
    }

    // Best-effort update of flcoop-server.exe if present in exeDir and verified by SHA256SUMS.txt
    wchar_t srvPath[MAX_PATH * 2], srvOld[MAX_PATH * 2];
    char expSrv[65] = "", gotSrv[65] = "";
    swprintf_s(srvPath, MAX_PATH * 2, L"%s\\flcoop-server.exe", exeDir);
    swprintf_s(srvOld, MAX_PATH * 2, L"%s\\flcoop-server.exe.old", exeDir);
    if (GetFileAttributesW(srvPath) != INVALID_FILE_ATTRIBUTES &&
        flim_find_sha256(sums, "flcoop-server.exe", expSrv) &&
        flim_is_valid_pe(extSrv) && flim_sha256_file(extSrv, gotSrv) &&
        _stricmp(gotSrv, expSrv) == 0) {
        MoveFileExW(srvPath, srvOld, MOVEFILE_REPLACE_EXISTING);
        CopyFileW(extSrv, srvPath, FALSE);
    }
    free(sums);
    flim_cleanup_upd_dir(updDir);

    wchar_t cmdLine[MAX_PATH * 2 + 32];
    swprintf_s(cmdLine, MAX_PATH * 2 + 32, L"\"%s\" --no-update", exePath);
    STARTUPINFOW si; PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si)); si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));
    if (CreateProcessW(exePath, cmdLine, NULL, NULL, FALSE, 0, NULL, exeDir, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return 1;
    }
    return 0;
}
