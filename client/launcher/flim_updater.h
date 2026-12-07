// Self-updater for flim.exe + flim_engine.dll via GitHub Releases (WinHTTP, zero external deps).
// Runs in flim.exe before FL Studio starts so flim_engine.dll is unlocked and replaceable.
#pragma once
#include <windows.h>
#include <winhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../common/flim_version.h"
#pragma comment(lib, "winhttp.lib")

#ifndef FLIM_UPDATE_REPO
#define FLIM_UPDATE_REPO L"Offrain-code/flim"
#endif

static void flim_upd_cleanup_old(const wchar_t *exeDir) {
    wchar_t p[MAX_PATH * 2];
    swprintf_s(p, MAX_PATH * 2, L"%s\\flim.exe.old", exeDir);        DeleteFileW(p);
    swprintf_s(p, MAX_PATH * 2, L"%s\\flim_engine.dll.old", exeDir); DeleteFileW(p);
    swprintf_s(p, MAX_PATH * 2, L"%s\\flim.exe.new", exeDir);        DeleteFileW(p);
    swprintf_s(p, MAX_PATH * 2, L"%s\\flim_engine.dll.new", exeDir); DeleteFileW(p);
}

// Fetch a URL (HTTP or HTTPS, following redirects) into a heap buffer or a file.
// Returns 1 on HTTP 200, 0 otherwise.
static int flim_http_fetch(const wchar_t *url, char **outBuf, DWORD *outLen, const wchar_t *outFile,
                           int connectMs, int recvMs) {
    URL_COMPONENTSW uc;
    wchar_t host[256] = L"", path[2048] = L"";
    HINTERNET ses = NULL, con = NULL, req = NULL;
    DWORD status = 0, stSz = sizeof(status), flags = 0, avail = 0, rd = 0;
    HANDLE hf = INVALID_HANDLE_VALUE;
    char *buf = NULL;
    DWORD cap = 0, len = 0;
    int ok = 0;

    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;  uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(url, 0, 0, &uc)) return 0;

    ses = WinHttpOpen(L"flim-updater/" FLIM_VERSION_W, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return 0;
    WinHttpSetTimeouts(ses, connectMs, connectMs, connectMs, recvMs);
    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(ses, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));

    con = WinHttpConnect(ses, host, uc.nPort, 0);
    if (!con) goto done;
    if (uc.nScheme == INTERNET_SCHEME_HTTPS) flags |= WINHTTP_FLAG_SECURE;
    req = WinHttpOpenRequest(con, L"GET", path[0] ? path : L"/", NULL, WINHTTP_NO_REFERER,
                             WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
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
            if (len + avail + 1 > 512 * 1024) goto done; // cap API JSON at 512 KB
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

// Extract a JSON string field value after `start` (simple, handles no-escape URLs & tags).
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

// Find browser_download_url for a named asset in GitHub's release JSON.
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

// Verify downloaded file is a valid Windows PE binary (starts with 'MZ' and >= 16 KB).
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

// Returns 1 if an update was applied and the new flim.exe was relaunched (caller should exit 0).
static int flim_check_and_update(void) {
    wchar_t exePath[MAX_PATH * 2], exeDir[MAX_PATH * 2];
    wchar_t apiUrl[512], exeUrl[1024], dllUrl[1024];
    char *json = NULL;
    char tag[64] = "";

    if (!GetModuleFileNameW(NULL, exePath, MAX_PATH * 2)) return 0;
    wcscpy_s(exeDir, MAX_PATH * 2, exePath);
    wchar_t *slash = wcsrchr(exeDir, L'\\');
    if (!slash) return 0;
    *slash = 0;

    flim_upd_cleanup_old(exeDir);

    // Allow overriding release API URL for local testing via FLIM_UPDATE_URL env var.
    if (!GetEnvironmentVariableW(L"FLIM_UPDATE_URL", apiUrl, 512)) {
        swprintf_s(apiUrl, 512, L"https://api.github.com/repos/%s/releases/latest", FLIM_UPDATE_REPO);
    }

    if (!flim_http_fetch(apiUrl, &json, NULL, NULL, 2500, 3500) || !json) return 0;
    if (!flim_json_str(json, "tag_name", tag, sizeof(tag))) { free(json); return 0; }

    const char *remoteVer = flim_strip_v(tag);
    if (_stricmp(remoteVer, FLIM_VERSION) == 0) { free(json); return 0; }

    if (!flim_find_asset_url(json, "flim.exe", exeUrl, 1024) ||
        !flim_find_asset_url(json, "flim_engine.dll", dllUrl, 1024)) {
        free(json);
        return 0;
    }
    free(json);

    wchar_t remoteW[64], prompt[512];
    MultiByteToWideChar(CP_UTF8, 0, remoteVer, -1, remoteW, 64);
    swprintf_s(prompt, 512,
               L"Nova vers\x00E3o do flim dispon\x00EDvel!\n\nAtual: v%s\nNova:  v%s\n\nDeseja atualizar automaticamente agora?",
               FLIM_VERSION_W, remoteW);
    if (MessageBoxW(NULL, prompt, L"flim - Atualiza\x00E7\x00E3o", MB_YESNO | MB_ICONINFORMATION) != IDYES)
        return 0;

    wchar_t exeNew[MAX_PATH * 2], dllNew[MAX_PATH * 2], exeOld[MAX_PATH * 2], dllOld[MAX_PATH * 2], dllPath[MAX_PATH * 2];
    swprintf_s(exeNew, MAX_PATH * 2, L"%s\\flim.exe.new", exeDir);
    swprintf_s(dllNew, MAX_PATH * 2, L"%s\\flim_engine.dll.new", exeDir);
    swprintf_s(exeOld, MAX_PATH * 2, L"%s\\flim.exe.old", exeDir);
    swprintf_s(dllOld, MAX_PATH * 2, L"%s\\flim_engine.dll.old", exeDir);
    swprintf_s(dllPath, MAX_PATH * 2, L"%s\\flim_engine.dll", exeDir);

    if (!flim_http_fetch(exeUrl, NULL, NULL, exeNew, 5000, 30000) ||
        !flim_http_fetch(dllUrl, NULL, NULL, dllNew, 5000, 30000) ||
        !flim_is_valid_pe(exeNew) || !flim_is_valid_pe(dllNew)) {
        DeleteFileW(exeNew); DeleteFileW(dllNew);
        MessageBoxW(NULL, L"Falha ao baixar a atualiza\x00E7\x00E3o. O flim continuar\x00E1 na vers\x00E3o atual.",
                    L"flim", MB_OK | MB_ICONWARNING);
        return 0;
    }

    // Atomic-style swap with rollback.
    int swappedExe = MoveFileExW(exePath, exeOld, MOVEFILE_REPLACE_EXISTING) &&
                     MoveFileExW(exeNew, exePath, MOVEFILE_REPLACE_EXISTING);
    int swappedDll = swappedExe &&
                     (GetFileAttributesW(dllPath) == INVALID_FILE_ATTRIBUTES ||
                      MoveFileExW(dllPath, dllOld, MOVEFILE_REPLACE_EXISTING)) &&
                     MoveFileExW(dllNew, dllPath, MOVEFILE_REPLACE_EXISTING);
    if (!swappedDll) {
        // Rollback
        if (GetFileAttributesW(exeOld) != INVALID_FILE_ATTRIBUTES) MoveFileExW(exeOld, exePath, MOVEFILE_REPLACE_EXISTING);
        if (GetFileAttributesW(dllOld) != INVALID_FILE_ATTRIBUTES) MoveFileExW(dllOld, dllPath, MOVEFILE_REPLACE_EXISTING);
        DeleteFileW(exeNew); DeleteFileW(dllNew);
        MessageBoxW(NULL, L"N\x00E3o foi poss\x00EDvel substituir os arquivos (feche o FL Studio se estiver aberto).",
                    L"flim", MB_OK | MB_ICONWARNING);
        return 0;
    }

    // Relaunch the updated flim.exe with --no-update so it doesn't loop.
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
