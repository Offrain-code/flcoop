// Automatic zero-click setup for the official FL Studio Python MIDI Scripting bridge.
// Runs in flcoop.exe right before FL64.exe is launched:
//   1. Resolves FL Studio's User Data Folder (HKCU Shared\Paths "Shared data" ->
//      OneDrive\Documents\Image-Line -> Documents\Image-Line) and atomically writes
//      Settings\Hardware\flcoop\device_flcoop.py from flim_midi_script_gen.h.
//   2. Ensures HKCU\Software\Image-Line\FL Studio <major>\General\"Enable MIDI output" = "1"
//      so FL actually transmits SysEx replies from device.midiOutSysex().
//   3. Registers "flcoop Bridge" as enabled (Type=-3, ScriptFolder="flcoop Bridge") on a free
//      MIDI port under HKCU\Software\Image-Line\FL Studio <major>\Devices\MIDI input|output.
// Never modifies or disables any existing user MIDI hardware or UI filter preferences.
#include "flim_midi_setup.h"
#include <windows.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../common/flim_config.h"

#define FLCOOP_WANT_MIDI_SCRIPT_BODY
#include "flim_midi_script_gen.h"

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")

#define FLCOOP_MIDI_DEVICE_NAME_W L"flcoop Bridge"
#define FLCOOP_MIDI_SCRIPT_DIR_W  L"flcoop"
#define FLCOOP_MIDI_SCRIPT_FILE_W L"device_flcoop.py"

static int flcoop_dir_exists(const wchar_t *path) {
    DWORD a = GetFileAttributesW(path);
    return (a != INVALID_FILE_ATTRIBUTES) && ((a & FILE_ATTRIBUTE_DIRECTORY) != 0);
}

static void flcoop_trim_path_slashes(wchar_t *p) {
    size_t n = wcslen(p);
    while (n > 0 && (p[n - 1] == L' ' || p[n - 1] == L'\t')) p[--n] = 0;
    while (n > 3 && (p[n - 1] == L'\\' || p[n - 1] == L'/')) p[--n] = 0;
}

static int flcoop_ends_with_icase(const wchar_t *s, const wchar_t *suffix) {
    size_t ns = wcslen(s), nf = wcslen(suffix);
    return ns >= nf && _wcsicmp(s + ns - nf, suffix) == 0;
}

static int flcoop_read_shared_data_root(wchar_t *out, int cap) {
    HKEY hKey = NULL;
    wchar_t raw[MAX_PATH * 2];
    DWORD cb = sizeof(raw), type = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Image-Line\\Shared\\Paths", 0, KEY_READ, &hKey) != ERROR_SUCCESS)
        return 0;
    LONG rc = RegQueryValueExW(hKey, L"Shared data", NULL, &type, (LPBYTE)raw, &cb);
    RegCloseKey(hKey);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || cb < sizeof(wchar_t))
        return 0;
    raw[(cb / sizeof(wchar_t)) - 1] = 0;
    if (type == REG_EXPAND_SZ) {
        DWORD exp = ExpandEnvironmentStringsW(raw, out, (DWORD)cap);
        if (exp == 0 || exp >= (DWORD)cap) return 0;
    } else {
        wcsncpy_s(out, (size_t)cap, raw, _TRUNCATE);
    }
    flcoop_trim_path_slashes(out);
    return out[0] != 0;
}

static int flcoop_resolve_fl_settings_dir(wchar_t *settingsOut, int cap) {
    wchar_t root[MAX_PATH * 2];
    wchar_t cand[MAX_PATH * 2];

    // 1. Official FL Studio "User data folder" setting in HKCU.
    if (flcoop_read_shared_data_root(root, MAX_PATH * 2)) {
        if (flcoop_ends_with_icase(root, L"\\FL Studio\\Settings")) {
            wcsncpy_s(settingsOut, (size_t)cap, root, _TRUNCATE);
            return 1;
        }
        if (flcoop_ends_with_icase(root, L"\\FL Studio")) {
            swprintf_s(settingsOut, (size_t)cap, L"%s\\Settings", root);
            return 1;
        }
        swprintf_s(settingsOut, (size_t)cap, L"%s\\FL Studio\\Settings", root);
        return 1;
    }

    // 2. OneDrive Documents\Image-Line (only if already initialized by FL Studio).
    {
        wchar_t od[MAX_PATH * 2];
        DWORD n = GetEnvironmentVariableW(L"OneDrive", od, MAX_PATH * 2);
        if (n > 0 && n < MAX_PATH * 2) {
            flcoop_trim_path_slashes(od);
            swprintf_s(cand, MAX_PATH * 2, L"%s\\Documents\\Image-Line\\FL Studio\\Settings", od);
            if (flcoop_dir_exists(cand)) {
                wcsncpy_s(settingsOut, (size_t)cap, cand, _TRUNCATE);
                return 1;
            }
        }
    }

    // 3. Standard Documents\Image-Line\FL Studio\Settings.
    {
        PWSTR docs = NULL;
        if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_Documents, 0, NULL, &docs)) && docs) {
            swprintf_s(settingsOut, (size_t)cap, L"%s\\Image-Line\\FL Studio\\Settings", docs);
            CoTaskMemFree(docs);
            return 1;
        }
    }
    return 0;
}

static void flcoop_ensure_dir_tree(const wchar_t *dir) {
    wchar_t tmp[MAX_PATH * 2];
    wcsncpy_s(tmp, MAX_PATH * 2, dir, _TRUNCATE);
    for (wchar_t *p = tmp; *p; p++) {
        if (*p == L'\\' || *p == L'/') {
            if (p > tmp && p[-1] != L':') {
                wchar_t save = *p;
                *p = 0;
                CreateDirectoryW(tmp, NULL);
                *p = save;
            }
        }
    }
    CreateDirectoryW(tmp, NULL);
}

static int flcoop_write_file_if_changed_atomic(const wchar_t *path, const unsigned char *data, DWORD len) {
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz;
        if (GetFileSizeEx(h, &sz) && sz.QuadPart == (LONGLONG)len) {
            unsigned char *buf = (unsigned char *)malloc(len ? len : 1);
            if (buf) {
                DWORD got = 0;
                int same = ReadFile(h, buf, len, &got, NULL) && got == len && memcmp(buf, data, len) == 0;
                free(buf);
                if (same) { CloseHandle(h); return 1; }
            }
        }
        CloseHandle(h);
    }

    wchar_t tmpPath[MAX_PATH * 2];
    swprintf_s(tmpPath, MAX_PATH * 2, L"%s.tmp", path);
    h = CreateFileW(tmpPath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    DWORD written = 0;
    BOOL ok = WriteFile(h, data, len, &written, NULL) && written == len;
    if (ok) FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok) {
        DeleteFileW(tmpPath);
        return 0;
    }
    if (!MoveFileExW(tmpPath, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmpPath);
        return 0;
    }
    return 1;
}

static void flcoop_install_midi_script(void) {
    wchar_t settingsDir[MAX_PATH * 2];
    wchar_t scriptDir[MAX_PATH * 2];
    wchar_t scriptPath[MAX_PATH * 2];
    if (!flcoop_resolve_fl_settings_dir(settingsDir, MAX_PATH * 2))
        return;

    swprintf_s(scriptDir, MAX_PATH * 2, L"%s\\Hardware\\%s", settingsDir, FLCOOP_MIDI_SCRIPT_DIR_W);
    flcoop_ensure_dir_tree(scriptDir);
    swprintf_s(scriptPath, MAX_PATH * 2, L"%s\\%s", scriptDir, FLCOOP_MIDI_SCRIPT_FILE_W);

    flcoop_write_file_if_changed_atomic(scriptPath, FLCOOP_MIDI_SCRIPT_BYTES, (DWORD)FLCOOP_MIDI_SCRIPT_LEN);
}

static int flcoop_reg_read_port(HKEY hKey, int *outPort) {
    wchar_t buf[32];
    DWORD cb = sizeof(buf), type = 0;
    if (RegQueryValueExW(hKey, L"Port", NULL, &type, (LPBYTE)buf, &cb) != ERROR_SUCCESS) return 0;
    if (type == REG_SZ && cb >= sizeof(wchar_t)) {
        buf[(cb / sizeof(wchar_t)) - 1] = 0;
        int p = _wtoi(buf);
        if (p >= 0 && p < 256) { *outPort = p; return 1; }
    } else if (type == REG_DWORD && cb == sizeof(DWORD)) {
        int p = (int)*(DWORD *)buf;
        if (p >= 0 && p < 256) { *outPort = p; return 1; }
    }
    return 0;
}

static void flcoop_reg_set_sz(HKEY hKey, const wchar_t *name, const wchar_t *val) {
    RegSetValueExW(hKey, name, 0, REG_SZ, (const BYTE *)val, (DWORD)((wcslen(val) + 1) * sizeof(wchar_t)));
}

static void flcoop_scan_used_ports(HKEY hDevices, const wchar_t *subName, unsigned char used[256]) {
    HKEY hSub = NULL;
    if (RegOpenKeyExW(hDevices, subName, 0, KEY_READ, &hSub) != ERROR_SUCCESS) return;
    DWORD idx = 0;
    wchar_t name[256];
    for (;;) {
        DWORD nlen = 256;
        if (RegEnumKeyExW(hSub, idx++, name, &nlen, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
        if (_wcsicmp(name, FLCOOP_MIDI_DEVICE_NAME_W) == 0) continue;
        HKEY hDev = NULL;
        if (RegOpenKeyExW(hSub, name, 0, KEY_READ, &hDev) == ERROR_SUCCESS) {
            int port = -1;
            if (flcoop_reg_read_port(hDev, &port) && port >= 0 && port < 256) {
                used[port] = 1;
            }
            RegCloseKey(hDev);
        }
    }
    RegCloseKey(hSub);
}

static void flcoop_register_midi_device(int flMajor) {
    wchar_t genKey[128], baseKey[128], portStr[16];
    HKEY hGen = NULL, hDevices = NULL;
    if (flMajor <= 0) flMajor = FLIM_FL_MAJOR;

    // Ensure FL Studio has MIDI output enabled; without it FL silently drops device.midiOutSysex().
    swprintf_s(genKey, 128, L"Software\\Image-Line\\FL Studio %d\\General", flMajor);
    if (RegCreateKeyExW(HKEY_CURRENT_USER, genKey, 0, NULL, 0, KEY_WRITE, NULL, &hGen, NULL) == ERROR_SUCCESS) {
        flcoop_reg_set_sz(hGen, L"Enable MIDI output", L"1");
        RegCloseKey(hGen);
    }

    swprintf_s(baseKey, 128, L"Software\\Image-Line\\FL Studio %d\\Devices", flMajor);
    if (RegCreateKeyExW(HKEY_CURRENT_USER, baseKey, 0, NULL, 0, KEY_READ | KEY_WRITE, NULL, &hDevices, NULL) != ERROR_SUCCESS)
        return;

    unsigned char used[256];
    memset(used, 0, sizeof(used));
    flcoop_scan_used_ports(hDevices, L"MIDI input", used);
    flcoop_scan_used_ports(hDevices, L"MIDI output", used);

    // Keep existing port if already assigned and free, else pick highest free port <= 249.
    int chosenPort = 249;
    {
        HKEY hExisting = NULL;
        wchar_t inPath[128];
        swprintf_s(inPath, 128, L"MIDI input\\%s", FLCOOP_MIDI_DEVICE_NAME_W);
        if (RegOpenKeyExW(hDevices, inPath, 0, KEY_READ, &hExisting) == ERROR_SUCCESS) {
            int port = -1;
            if (flcoop_reg_read_port(hExisting, &port) && port >= 0 && port < 256 && !used[port]) {
                chosenPort = port;
            }
            RegCloseKey(hExisting);
        }
        if (used[chosenPort]) {
            int p;
            for (p = 249; p >= 100; p--) {
                if (!used[p]) { chosenPort = p; break; }
            }
        }
    }
    swprintf_s(portStr, 16, L"%d", chosenPort);

    // Configure MIDI input\flcoop Bridge (all FL Studio device values are REG_SZ strings)
    {
        HKEY hIn = NULL;
        wchar_t inPath[128];
        swprintf_s(inPath, 128, L"MIDI input\\%s", FLCOOP_MIDI_DEVICE_NAME_W);
        if (RegCreateKeyExW(hDevices, inPath, 0, NULL, 0, KEY_WRITE, NULL, &hIn, NULL) == ERROR_SUCCESS) {
            flcoop_reg_set_sz(hIn, L"Type", L"-3");
            flcoop_reg_set_sz(hIn, L"ScriptFolder", FLCOOP_MIDI_DEVICE_NAME_W);
            flcoop_reg_set_sz(hIn, L"IDString", L"-");
            flcoop_reg_set_sz(hIn, L"Port", portStr);
            flcoop_reg_set_sz(hIn, L"Enabled", L"1");
            RegCloseKey(hIn);
        }
    }

    // Configure MIDI output\flcoop Bridge
    {
        HKEY hOut = NULL;
        wchar_t outPath[128];
        swprintf_s(outPath, 128, L"MIDI output\\%s", FLCOOP_MIDI_DEVICE_NAME_W);
        if (RegCreateKeyExW(hDevices, outPath, 0, NULL, 0, KEY_WRITE, NULL, &hOut, NULL) == ERROR_SUCCESS) {
            flcoop_reg_set_sz(hOut, L"Port", portStr);
            flcoop_reg_set_sz(hOut, L"Sync", L"0");
            flcoop_reg_set_sz(hOut, L"SendAllNotesOff", L"0");
            flcoop_reg_set_sz(hOut, L"IDString", L"-");
            RegCloseKey(hOut);
        }
    }

    RegCloseKey(hDevices);
}

void flcoop_midi_bridge_setup(int flMajor) {
    flcoop_install_midi_script();
    flcoop_register_midi_device(flMajor);
}
