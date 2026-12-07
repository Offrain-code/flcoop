// Integrated local host manager: spawns local flim-server (Node.js) + cloudflared Quick Tunnel
// invisibly inside a Windows Job Object (KILL_ON_JOB_CLOSE) so closing FL Studio or disconnecting
// cleanly terminates both processes with zero zombies.
#pragma once
#include <windows.h>
#include <shlobj.h>
#include <stdio.h>
#include <string.h>
#pragma comment(lib, "ws2_32.lib")

static HANDLE g_lhostJob = NULL;
static HANDLE g_lhostDrainTh = NULL;
static HANDLE g_lhostPipeRd = NULL;
static char   g_lhostPublicUrl[300] = "";
static int    g_lhostPort = 0;

static int flim_pick_free_port(void) {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 18420;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int port = 18420;
    if (s != INVALID_SOCKET) {
        struct sockaddr_in addr;
        ZeroMemory(&addr, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0; // let OS pick a guaranteed free port
        if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            int len = sizeof(addr);
            if (getsockname(s, (struct sockaddr *)&addr, &len) == 0)
                port = ntohs(addr.sin_port);
        }
        closesocket(s);
    }
    WSACleanup();
    return port;
}

static DWORD WINAPI lhost_drain_thread(LPVOID p) {
    HANDLE rd = (HANDLE)p;
    char buf[1024];
    DWORD n;
    while (ReadFile(rd, buf, sizeof(buf), &n, NULL) && n > 0) { /* keep pipe drained */ }
    CloseHandle(rd);
    return 0;
}

static void flim_lhost_stop(void) {
    if (g_lhostJob) {
        CloseHandle(g_lhostJob); // KILL_ON_JOB_CLOSE terminates node + cloudflared immediately
        g_lhostJob = NULL;
    }
    if (g_lhostDrainTh) {
        CloseHandle(g_lhostDrainTh);
        g_lhostDrainTh = NULL;
    }
    g_lhostPipeRd = NULL;
    g_lhostPublicUrl[0] = 0;
}

static int flim_file_exists(const wchar_t *p) {
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static void flim_exe_dir(HMODULE mod, wchar_t *out, int cap) {
    out[0] = 0;
    if (!GetModuleFileNameW(mod, out, cap)) return;
    wchar_t *s = wcsrchr(out, L'\\');
    if (s) *s = 0;
}

static int flim_lhost_find_server(HMODULE mod, wchar_t *outDir, int cap) {
    wchar_t exeDir[MAX_PATH * 2], probe[MAX_PATH * 2];
    flim_exe_dir(mod, exeDir, MAX_PATH * 2);

    // 1) <exeDir>\server\dist\server.js
    swprintf_s(probe, MAX_PATH * 2, L"%s\\server\\dist\\server.js", exeDir);
    if (flim_file_exists(probe)) { swprintf_s(outDir, cap, L"%s\\server", exeDir); return 1; }

    // 2) Monorepo dev layout: <exeDir>\..\..\server\dist\server.js
    swprintf_s(probe, MAX_PATH * 2, L"%s\\..\\..\\server\\dist\\server.js", exeDir);
    if (flim_file_exists(probe)) {
        wchar_t rel[MAX_PATH * 2];
        swprintf_s(rel, MAX_PATH * 2, L"%s\\..\\..\\server", exeDir);
        GetFullPathNameW(rel, cap, outDir, NULL);
        return 1;
    }

    // 3) Fallback: %USERPROFILE%\flim-server\server\dist\server.js
    wchar_t prof[MAX_PATH];
    if (GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH)) {
        swprintf_s(probe, MAX_PATH * 2, L"%s\\flim-server\\server\\dist\\server.js", prof);
        if (flim_file_exists(probe)) { swprintf_s(outDir, cap, L"%s\\flim-server\\server", prof); return 1; }
    }
    return 0;
}

static int flim_lhost_find_cloudflared(HMODULE mod, wchar_t *outPath, int cap) {
    wchar_t exeDir[MAX_PATH * 2], appdata[MAX_PATH], probe[MAX_PATH * 2];
    flim_exe_dir(mod, exeDir, MAX_PATH * 2);

    swprintf_s(probe, MAX_PATH * 2, L"%s\\cloudflared.exe", exeDir);
    if (flim_file_exists(probe)) { wcscpy_s(outPath, cap, probe); return 1; }

    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, appdata))) {
        swprintf_s(probe, MAX_PATH * 2, L"%s\\flim\\cloudflared.exe", appdata);
        if (flim_file_exists(probe)) { wcscpy_s(outPath, cap, probe); return 1; }
    }

    if (SearchPathW(NULL, L"cloudflared.exe", NULL, cap, outPath, NULL) > 0) return 1;

    const wchar_t *stdPaths[] = {
        L"C:\\Program Files (x86)\\cloudflared\\cloudflared.exe",
        L"C:\\Program Files\\cloudflared\\cloudflared.exe"
    };
    for (int i = 0; i < 2; i++) {
        if (flim_file_exists(stdPaths[i])) { wcscpy_s(outPath, cap, stdPaths[i]); return 1; }
    }
    return 0;
}

// Start local node server (127.0.0.1:8080) + cloudflared tunnel; blocks up to ~15s until URL is ready.
// Returns 1 on success with outPublicUrl = "https://xxxx.trycloudflare.com".
static int flim_lhost_start(HMODULE mod, char *outPublicUrl, int urlCap, char *outErr, int errCap) {
    wchar_t srvDir[MAX_PATH * 2], cfPath[MAX_PATH * 2], nodePath[MAX_PATH * 2];
    flim_lhost_stop();
    outPublicUrl[0] = 0;
    outErr[0] = 0;

    if (!flim_lhost_find_server(mod, srvDir, MAX_PATH * 2)) {
        strcpy_s(outErr, errCap, "server/dist/server.js nao encontrado.");
        return 0;
    }
    if (SearchPathW(NULL, L"node.exe", NULL, MAX_PATH * 2, nodePath, NULL) == 0) {
        strcpy_s(outErr, errCap, "node.exe nao encontrado no PATH.");
        return 0;
    }
    if (!flim_lhost_find_cloudflared(mod, cfPath, MAX_PATH * 2)) {
        strcpy_s(outErr, errCap, "cloudflared.exe nao encontrado.");
        return 0;
    }

    // Create Job Object so children die automatically when FL closes or we disconnect.
    g_lhostJob = CreateJobObjectW(NULL, NULL);
    if (g_lhostJob) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
        ZeroMemory(&jeli, sizeof(jeli));
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(g_lhostJob, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    }

    // 1) Launch node dist/server.js on a free ephemeral port (hidden)
    g_lhostPort = flim_pick_free_port();
    {
        wchar_t cmd[MAX_PATH * 3], portW[16];
        STARTUPINFOW si; PROCESS_INFORMATION pi;
        ZeroMemory(&si, sizeof(si)); si.cb = sizeof(si);
        ZeroMemory(&pi, sizeof(pi));
        swprintf_s(portW, 16, L"%d", g_lhostPort);
        SetEnvironmentVariableW(L"PORT", portW);
        swprintf_s(cmd, MAX_PATH * 3, L"\"%s\" dist\\server.js", nodePath);
        if (!CreateProcessW(nodePath, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, srvDir, &si, &pi)) {
            flim_lhost_stop();
            strcpy_s(outErr, errCap, "Falha ao iniciar node server.js.");
            return 0;
        }
        if (g_lhostJob) AssignProcessToJobObject(g_lhostJob, pi.hProcess);
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }

    // 2) Launch cloudflared tunnel --url http://127.0.0.1:<port> with stderr piped
    HANDLE rd = NULL, wr = NULL;
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        flim_lhost_stop();
        strcpy_s(outErr, errCap, "Falha ao criar pipe do tunel.");
        return 0;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    {
        wchar_t cmd[MAX_PATH * 3];
        STARTUPINFOW si; PROCESS_INFORMATION pi;
        ZeroMemory(&si, sizeof(si)); si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = wr;
        si.hStdError  = wr;
        si.hStdInput  = NULL;
        ZeroMemory(&pi, sizeof(pi));
        swprintf_s(cmd, MAX_PATH * 3, L"\"%s\" tunnel --url http://127.0.0.1:%d", cfPath, g_lhostPort);
        if (!CreateProcessW(cfPath, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, srvDir, &si, &pi)) {
            CloseHandle(rd); CloseHandle(wr);
            flim_lhost_stop();
            strcpy_s(outErr, errCap, "Falha ao iniciar cloudflared.");
            return 0;
        }
        if (g_lhostJob) AssignProcessToJobObject(g_lhostJob, pi.hProcess);
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    CloseHandle(wr); // parent doesn't write

    // Read pipe up to 15s waiting for https://xxxx.trycloudflare.com
    char acc[16384];
    int accLen = 0;
    DWORD deadline = GetTickCount() + 15000;
    int found = 0;
    while (GetTickCount() < deadline && !found) {
        DWORD avail = 0;
        if (!PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL)) break;
        if (avail == 0) { Sleep(80); continue; }
        DWORD toRead = avail > 1024 ? 1024 : avail;
        char tmp[1025];
        DWORD got = 0;
        if (!ReadFile(rd, tmp, toRead, &got, NULL) || got == 0) break;
        tmp[got] = 0;
        if (accLen + (int)got < (int)sizeof(acc) - 1) {
            memcpy(acc + accLen, tmp, got);
            accLen += (int)got;
            acc[accLen] = 0;
        }
        const char *u = strstr(acc, "https://");
        while (u) {
            const char *end = u;
            while (*end && *end != ' ' && *end != '\r' && *end != '\n' && *end != '|' && *end != '"') end++;
            size_t ulen = (size_t)(end - u);
            if (ulen > 24 && ulen < (size_t)urlCap && strstr(u, ".trycloudflare.com") && strstr(u, ".trycloudflare.com") < end) {
                memcpy(outPublicUrl, u, ulen);
                outPublicUrl[ulen] = 0;
                strcpy_s(g_lhostPublicUrl, sizeof(g_lhostPublicUrl), outPublicUrl);
                found = 1;
                break;
            }
            u = strstr(end, "https://");
        }
    }

    if (!found) {
        CloseHandle(rd);
        flim_lhost_stop();
        strcpy_s(outErr, errCap, "Timeout aguardando URL do cloudflared (15s).");
        return 0;
    }

    // Keep draining cloudflared output in background so it never stalls.
    g_lhostPipeRd = rd;
    g_lhostDrainTh = CreateThread(NULL, 0, lhost_drain_thread, rd, 0, NULL);
    return 1;
}
