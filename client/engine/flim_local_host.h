// Integrated local host manager: spawns local flim-server (standalone flim-server.exe or Node.js)
// + cloudflared Quick Tunnel invisibly inside a Windows Job Object (KILL_ON_JOB_CLOSE).
// Hardened: binds 127.0.0.1 only, uses ephemeral random FLIM_PASSWORD, auto-downloads cloudflared if absent.
#pragma once
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <shlobj.h>
#include <wintrust.h>
#include <softpub.h>
#include <wincrypt.h>
#include <stdio.h>
#include <string.h>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "crypt32.lib")

static HANDLE g_lhostJob = NULL;
static HANDLE g_lhostSrvProc = NULL;
static HANDLE g_lhostCfProc = NULL;
static HANDLE g_lhostDrainTh = NULL;
static HANDLE g_lhostPipeRd = NULL;
static wchar_t g_lhostCfPath[MAX_PATH * 2] = L"";
static wchar_t g_lhostSrvDir[MAX_PATH * 2] = L"";
static char   g_lhostPublicUrl[300] = "";
static char   g_lhostOwnerKey[65] = "";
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
        addr.sin_port = 0;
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

static void flim_gen_ephemeral_key(char outHex[65]) {
    unsigned char raw[16];
    BCryptGenRandom(NULL, raw, sizeof(raw), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    for (int i = 0; i < 16; i++) sprintf_s(outHex + i * 2, 3, "%02x", raw[i]);
    outHex[32] = 0;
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
        CloseHandle(g_lhostJob);
        g_lhostJob = NULL;
    }
    if (g_lhostSrvProc) { CloseHandle(g_lhostSrvProc); g_lhostSrvProc = NULL; }
    if (g_lhostCfProc)  { CloseHandle(g_lhostCfProc);  g_lhostCfProc = NULL; }
    if (g_lhostDrainTh) {
        CloseHandle(g_lhostDrainTh);
        g_lhostDrainTh = NULL;
    }
    g_lhostPipeRd = NULL;
    g_lhostPublicUrl[0] = 0;
    SecureZeroMemory(g_lhostOwnerKey, sizeof(g_lhostOwnerKey));
}

// Watchdog health check: returns 1 if local host is active, with per-process liveness flags.
static int flim_lhost_health(int *srvAlive, int *tunnelAlive) {
    if (srvAlive) *srvAlive = 0;
    if (tunnelAlive) *tunnelAlive = 0;
    if (!g_lhostJob) return 0;
    if (srvAlive) *srvAlive = (g_lhostSrvProc && WaitForSingleObject(g_lhostSrvProc, 0) == WAIT_TIMEOUT) ? 1 : 0;
    if (tunnelAlive) *tunnelAlive = (g_lhostCfProc && WaitForSingleObject(g_lhostCfProc, 0) == WAIT_TIMEOUT) ? 1 : 0;
    return 1;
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

// Find standalone flim-server.exe first (zero Node.js needed).
static int flim_lhost_find_standalone_server(HMODULE mod, wchar_t *outExe, int cap) {
    wchar_t exeDir[MAX_PATH * 2], appdata[MAX_PATH], probe[MAX_PATH * 2];
    flim_exe_dir(mod, exeDir, MAX_PATH * 2);
    swprintf_s(probe, MAX_PATH * 2, L"%s\\flcoop-server.exe", exeDir);
    if (flim_file_exists(probe)) { wcscpy_s(outExe, cap, probe); return 1; }
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, appdata))) {
        swprintf_s(probe, MAX_PATH * 2, L"%s\\flcoop\\flcoop-server.exe", appdata);
        if (flim_file_exists(probe)) { wcscpy_s(outExe, cap, probe); return 1; }
    }
    return 0;
}

static int flim_lhost_find_server(HMODULE mod, wchar_t *outDir, int cap) {
    wchar_t exeDir[MAX_PATH * 2], probe[MAX_PATH * 2];
    flim_exe_dir(mod, exeDir, MAX_PATH * 2);

    swprintf_s(probe, MAX_PATH * 2, L"%s\\server\\dist\\server.js", exeDir);
    if (flim_file_exists(probe)) { swprintf_s(outDir, cap, L"%s\\server", exeDir); return 1; }

    swprintf_s(probe, MAX_PATH * 2, L"%s\\..\\..\\server\\dist\\server.js", exeDir);
    if (flim_file_exists(probe)) {
        wchar_t rel[MAX_PATH * 2];
        swprintf_s(rel, MAX_PATH * 2, L"%s\\..\\..\\server", exeDir);
        GetFullPathNameW(rel, cap, outDir, NULL);
        return 1;
    }

    wchar_t prof[MAX_PATH];
    if (GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH)) {
        swprintf_s(probe, MAX_PATH * 2, L"%s\\flim-server\\server\\dist\\server.js", prof);
        if (flim_file_exists(probe)) { swprintf_s(outDir, cap, L"%s\\flim-server\\server", prof); return 1; }
    }
    return 0;
}

static int flim_wcs_contains_ci(const wchar_t *haystack, const wchar_t *needle) {
    if (!haystack || !needle || !*needle) return 0;
    size_t nlen = wcslen(needle);
    for (const wchar_t *p = haystack; *p; p++) {
        if (_wcsnicmp(p, needle, nlen) == 0) return 1;
    }
    return 0;
}

static int flim_verify_authenticode(const wchar_t *path) {
    WINTRUST_FILE_INFO fileInfo;
    ZeroMemory(&fileInfo, sizeof(fileInfo));
    fileInfo.cbStruct = sizeof(fileInfo);
    fileInfo.pcwszFilePath = path;

    GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    WINTRUST_DATA wtd;
    ZeroMemory(&wtd, sizeof(wtd));
    wtd.cbStruct = sizeof(wtd);
    wtd.dwUIChoice = WTD_UI_NONE;
    wtd.fdwRevocationChecks = WTD_REVOKE_NONE;
    wtd.dwUnionChoice = WTD_CHOICE_FILE;
    wtd.pFile = &fileInfo;
    wtd.dwStateAction = WTD_STATEACTION_VERIFY;
    wtd.dwProvFlags = WTD_SAFER_FLAG;

    LONG status = WinVerifyTrust(NULL, &policy, &wtd);
    wtd.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(NULL, &policy, &wtd);
    if (status != ERROR_SUCCESS) return 0;

    // Verify that the Authenticode signer subject belongs to Cloudflare.
    DWORD encoding = 0, contentType = 0, formatType = 0;
    HCERTSTORE hStore = NULL;
    HCRYPTMSG hMsg = NULL;
    int signerOk = 0;
    if (CryptQueryObject(CERT_QUERY_OBJECT_FILE, path,
                         CERT_QUERY_CONTENT_FLAG_PKCS7_SIGNED_EMBED,
                         CERT_QUERY_FORMAT_FLAG_BINARY, 0,
                         &encoding, &contentType, &formatType,
                         &hStore, &hMsg, NULL)) {
        DWORD signerInfoSz = 0;
        if (CryptMsgGetParam(hMsg, CMSG_SIGNER_INFO_PARAM, 0, NULL, &signerInfoSz) && signerInfoSz > 0) {
            PCMSG_SIGNER_INFO signerInfo = (PCMSG_SIGNER_INFO)malloc(signerInfoSz);
            if (signerInfo) {
                if (CryptMsgGetParam(hMsg, CMSG_SIGNER_INFO_PARAM, 0, signerInfo, &signerInfoSz)) {
                    CERT_INFO ci;
                    ZeroMemory(&ci, sizeof(ci));
                    ci.Issuer = signerInfo->Issuer;
                    ci.SerialNumber = signerInfo->SerialNumber;
                    PCCERT_CONTEXT pCert = CertFindCertificateInStore(
                        hStore, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
                        0, CERT_FIND_SUBJECT_CERT, &ci, NULL);
                    if (pCert) {
                        wchar_t signerName[256] = L"";
                        if (CertGetNameStringW(pCert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, NULL, signerName, 256) > 1) {
                            signerOk = flim_wcs_contains_ci(signerName, L"Cloudflare");
                        }
                        CertFreeCertificateContext(pCert);
                    }
                }
                free(signerInfo);
            }
        }
        if (hStore) CertCloseStore(hStore, 0);
        if (hMsg) CryptMsgClose(hMsg);
    }
    return signerOk;
}

// Download official cloudflared-windows-amd64.exe over HTTPS into %APPDATA%\flcoop\cloudflared.exe.
static int flim_download_cloudflared(wchar_t *outPath, int cap) {
    wchar_t appdata[MAX_PATH], dir[MAX_PATH * 2], tmp[MAX_PATH * 2];
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, appdata))) return 0;
    swprintf_s(dir, MAX_PATH * 2, L"%s\\flcoop", appdata);
    CreateDirectoryW(dir, NULL);
    swprintf_s(outPath, cap, L"%s\\cloudflared.exe", dir);
    swprintf_s(tmp, MAX_PATH * 2, L"%s\\cloudflared.exe.new", dir);

    HINTERNET ses = WinHttpOpen(L"flcoop-lhost/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return 0;
    WinHttpSetTimeouts(ses, 5000, 10000, 10000, 60000);
    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(ses, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));

    HINTERNET con = WinHttpConnect(ses, L"github.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET",
        L"/cloudflare/cloudflared/releases/latest/download/cloudflared-windows-amd64.exe",
        NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : NULL;
    HANDLE hf = INVALID_HANDLE_VALUE;
    DWORD status = 0, stSz = sizeof(status), avail = 0, rd = 0, total = 0;
    int ok = 0;

    if (req && WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, NULL, 0, 0, 0) &&
        WinHttpReceiveResponse(req, NULL) &&
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &stSz, WINHTTP_NO_HEADER_INDEX) && status == 200) {
        hf = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (hf != INVALID_HANDLE_VALUE) {
            char buf[32768];
            int ioOk = 1;
            while (ioOk && WinHttpQueryDataAvailable(req, &avail) && avail > 0) {
                while (avail > 0) {
                    DWORD ch = avail > sizeof(buf) ? (DWORD)sizeof(buf) : avail;
                    DWORD wr = 0;
                    if (!WinHttpReadData(req, buf, ch, &rd) || rd == 0 || !WriteFile(hf, buf, rd, &wr, NULL) || wr != rd) {
                        ioOk = 0; break;
                    }
                    total += rd; avail -= rd;
                }
            }
            CloseHandle(hf); hf = INVALID_HANDLE_VALUE;
            // Verify PE header ('MZ'), minimum realistic size (>= 1 MB), and Authenticode signature.
            if (ioOk && total >= 1024 * 1024) {
                HANDLE vr = CreateFileW(tmp, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
                char hdr[2] = { 0, 0 }; DWORD hrd = 0;
                if (vr != INVALID_HANDLE_VALUE) {
                    int isPe = ReadFile(vr, hdr, 2, &hrd, NULL) && hrd == 2 && hdr[0] == 'M' && hdr[1] == 'Z';
                    CloseHandle(vr);
                    if (isPe && flim_verify_authenticode(tmp)) ok = 1;
                }
            }
        }
    }
    if (hf != INVALID_HANDLE_VALUE) CloseHandle(hf);
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);

    if (ok && MoveFileExW(tmp, outPath, MOVEFILE_REPLACE_EXISTING)) return 1;
    DeleteFileW(tmp);
    return 0;
}

static int flim_lhost_find_cloudflared(HMODULE mod, wchar_t *outPath, int cap) {
    wchar_t exeDir[MAX_PATH * 2], appdata[MAX_PATH], probe[MAX_PATH * 2];
    flim_exe_dir(mod, exeDir, MAX_PATH * 2);

    swprintf_s(probe, MAX_PATH * 2, L"%s\\cloudflared.exe", exeDir);
    if (flim_file_exists(probe)) { wcscpy_s(outPath, cap, probe); return 1; }

    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, appdata))) {
        swprintf_s(probe, MAX_PATH * 2, L"%s\\flcoop\\cloudflared.exe", appdata);
        if (flim_file_exists(probe)) { wcscpy_s(outPath, cap, probe); return 1; }
        swprintf_s(probe, MAX_PATH * 2, L"%s\\flim\\cloudflared.exe", appdata);
        if (flim_file_exists(probe)) { wcscpy_s(outPath, cap, probe); return 1; }
    }

    const wchar_t *stdPaths[] = {
        L"C:\\Program Files (x86)\\cloudflared\\cloudflared.exe",
        L"C:\\Program Files\\cloudflared\\cloudflared.exe"
    };
    for (int i = 0; i < 2; i++) {
        if (flim_file_exists(stdPaths[i])) { wcscpy_s(outPath, cap, stdPaths[i]); return 1; }
    }
    if (SearchPathW(NULL, L"cloudflared.exe", NULL, cap, outPath, NULL) > 0) return 1;
    return flim_download_cloudflared(outPath, cap);
}

// Build an isolated Unicode environment block for the child server process without mutating FL64.exe's env.
static wchar_t *flim_lhost_build_env(int port, const wchar_t *keyW, size_t *outChars) {
    LPWCH base = GetEnvironmentStringsW();
    if (!base) return NULL;
    size_t baseLen = 0;
    for (const wchar_t *p = base; *p; p += wcslen(p) + 1) baseLen += wcslen(p) + 1;
    wchar_t extra[256];
    int eLen = swprintf_s(extra, 256, L"PORT=%d%cFLIM_HOST=127.0.0.1%cFLIM_TRUST_PROXY=cloudflare%cFLIM_PASSWORD=%s%c",
                          port, L'\0', L'\0', L'\0', keyW, L'\0');
    if (eLen < 0) { FreeEnvironmentStringsW(base); return NULL; }
    size_t cap = baseLen + (size_t)eLen + 2;
    wchar_t *buf = (wchar_t *)malloc(cap * sizeof(wchar_t));
    if (!buf) { FreeEnvironmentStringsW(base); return NULL; }
    size_t o = 0;
    for (const wchar_t *p = base; *p; ) {
        size_t l = wcslen(p);
        if (_wcsnicmp(p, L"PORT=", 5) != 0 &&
            _wcsnicmp(p, L"FLIM_HOST=", 10) != 0 &&
            _wcsnicmp(p, L"FLIM_TRUST_PROXY=", 17) != 0 &&
            _wcsnicmp(p, L"FLIM_PASSWORD=", 14) != 0) {
            memcpy(buf + o, p, (l + 1) * sizeof(wchar_t));
            o += l + 1;
        }
        p += l + 1;
    }
    FreeEnvironmentStringsW(base);
    memcpy(buf + o, extra, (size_t)eLen * sizeof(wchar_t));
    o += (size_t)eLen;
    buf[o++] = L'\0';
    if (outChars) *outChars = o;
    return buf;
}

// Start local server (127.0.0.1:<freePort> + ephemeral FLIM_PASSWORD) + cloudflared tunnel.
static int flim_lhost_start(HMODULE mod, char *outPublicUrl, int urlCap, char *outErr, int errCap) {
    wchar_t standaloneExe[MAX_PATH * 2] = L"", srvDir[MAX_PATH * 2] = L"", cfPath[MAX_PATH * 2], nodePath[MAX_PATH * 2] = L"";
    int useStandalone = 0;
    flim_lhost_stop();
    outPublicUrl[0] = 0;
    outErr[0] = 0;

    if (flim_lhost_find_standalone_server(mod, standaloneExe, MAX_PATH * 2)) {
        useStandalone = 1;
        flim_exe_dir(mod, srvDir, MAX_PATH * 2);
    } else {
        if (!flim_lhost_find_server(mod, srvDir, MAX_PATH * 2)) {
            strcpy_s(outErr, errCap, "flcoop-server.exe / server/dist/server.js nao encontrado.");
            return 0;
        }
        if (SearchPathW(NULL, L"node.exe", NULL, MAX_PATH * 2, nodePath, NULL) == 0) {
            strcpy_s(outErr, errCap, "node.exe nao encontrado (e sem flcoop-server.exe).");
            return 0;
        }
    }
    if (!flim_lhost_find_cloudflared(mod, cfPath, MAX_PATH * 2)) {
        strcpy_s(outErr, errCap, "Falha ao localizar ou baixar cloudflared.exe.");
        return 0;
    }

    g_lhostJob = CreateJobObjectW(NULL, NULL);
    if (g_lhostJob) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
        ZeroMemory(&jeli, sizeof(jeli));
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(g_lhostJob, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    }

    // 1) Launch local server bound ONLY to 127.0.0.1 with ephemeral random FLIM_PASSWORD
    g_lhostPort = flim_pick_free_port();
    flim_gen_ephemeral_key(g_lhostOwnerKey);
    {
        wchar_t cmd[MAX_PATH * 3], keyW[65];
        STARTUPINFOW si; PROCESS_INFORMATION pi;
        ZeroMemory(&si, sizeof(si)); si.cb = sizeof(si);
        ZeroMemory(&pi, sizeof(pi));
        MultiByteToWideChar(CP_UTF8, 0, g_lhostOwnerKey, -1, keyW, 65);
        size_t envChars = 0;
        wchar_t *envBlock = flim_lhost_build_env(g_lhostPort, keyW, &envChars);
        if (useStandalone) swprintf_s(cmd, MAX_PATH * 3, L"\"%s\"", standaloneExe);
        else               swprintf_s(cmd, MAX_PATH * 3, L"\"%s\" dist\\server.js", nodePath);
        BOOL started = envBlock && CreateProcessW(useStandalone ? standaloneExe : nodePath, cmd, NULL, NULL, FALSE,
                                                  CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
                                                  envBlock, srvDir, &si, &pi);
        if (envBlock) { SecureZeroMemory(envBlock, envChars * sizeof(wchar_t)); free(envBlock); }
        SecureZeroMemory(keyW, sizeof(keyW));
        if (!started) {
            flim_lhost_stop();
            strcpy_s(outErr, errCap, "Falha ao iniciar servidor local.");
            return 0;
        }
        if (g_lhostJob) AssignProcessToJobObject(g_lhostJob, pi.hProcess);
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        g_lhostSrvProc = pi.hProcess;
    }
    wcscpy_s(g_lhostCfPath, MAX_PATH * 2, cfPath);
    wcscpy_s(g_lhostSrvDir, MAX_PATH * 2, srvDir);

    // 2) Launch cloudflared tunnel --url http://127.0.0.1:<port>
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
        g_lhostCfProc = pi.hProcess;
    }
    CloseHandle(wr);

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

    g_lhostPipeRd = rd;
    g_lhostDrainTh = CreateThread(NULL, 0, lhost_drain_thread, rd, 0, NULL);
    return 1;
}

// Recreate only the cloudflared tunnel pointing to the still-running local server, without restarting FL Studio.
static int flim_lhost_restart_tunnel(char *outPublicUrl, int urlCap, char *outErr, int errCap) {
    outPublicUrl[0] = 0;
    outErr[0] = 0;
    if (!g_lhostJob || !g_lhostPort || !g_lhostCfPath[0]) {
        strcpy_s(outErr, errCap, "Servidor local nao esta ativo.");
        return 0;
    }
    if (g_lhostCfProc) {
        if (WaitForSingleObject(g_lhostCfProc, 0) == WAIT_TIMEOUT) TerminateProcess(g_lhostCfProc, 0);
        CloseHandle(g_lhostCfProc);
        g_lhostCfProc = NULL;
    }
    if (g_lhostDrainTh) {
        CloseHandle(g_lhostDrainTh);
        g_lhostDrainTh = NULL;
    }
    g_lhostPipeRd = NULL;

    HANDLE rd = NULL, wr = NULL;
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        strcpy_s(outErr, errCap, "Falha ao criar pipe do tunel.");
        return 0;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    wchar_t cmd[MAX_PATH * 3];
    STARTUPINFOW si; PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si)); si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError  = wr;
    si.hStdInput  = NULL;
    ZeroMemory(&pi, sizeof(pi));
    swprintf_s(cmd, MAX_PATH * 3, L"\"%s\" tunnel --url http://127.0.0.1:%d", g_lhostCfPath, g_lhostPort);
    if (!CreateProcessW(g_lhostCfPath, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, g_lhostSrvDir, &si, &pi)) {
        CloseHandle(rd); CloseHandle(wr);
        strcpy_s(outErr, errCap, "Falha ao reiniciar cloudflared.");
        return 0;
    }
    if (g_lhostJob) AssignProcessToJobObject(g_lhostJob, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    g_lhostCfProc = pi.hProcess;
    CloseHandle(wr);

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
        strcpy_s(outErr, errCap, "Timeout aguardando nova URL do cloudflared (15s).");
        return 0;
    }
    g_lhostPipeRd = rd;
    g_lhostDrainTh = CreateThread(NULL, 0, lhost_drain_thread, rd, 0, NULL);
    return 1;
}
