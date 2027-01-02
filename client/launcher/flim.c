// flim.exe launcher: start FL suspended, inject flim_engine.dll via classic
// LoadLibraryW remote-thread injection, then resume. On-disk FL is untouched.
// First run (or FL not found, or `flim.exe --setup`): a setup dialog asks for the
// FL Studio 2025 folder and a user name; both are saved in %APPDATA%\flim\flim.ini.

#include <windows.h>
#include <shobjidl.h>
#include <stdio.h>
#include "../common/flim_config.h"
#include "../common/flim_res.h"
#include "../common/flim_dark.h"
#include "flim_updater.h"
#include "flim_midi_setup.h"
#pragma comment(lib, "version.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' " \
                        "version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

static const wchar_t *DEFAULT_FL_DIR = L"C:\\Program Files (x86)\\Image-Line\\FL Studio 2025";

static void fail_box(HWND owner, const wchar_t *fmt, ...) {
    wchar_t msg[1024];
    va_list ap; va_start(ap, fmt); vswprintf_s(msg, 1024, fmt, ap); va_end(ap);
    MessageBoxW(owner, msg, L"flcoop", MB_OK | MB_ICONERROR);
}

// File version a.b.c.d of an exe/dll; 0 if it has none.
static int file_version(const wchar_t *file, WORD v[4]) {
    DWORD h = 0, n = GetFileVersionInfoSizeW(file, &h);
    VS_FIXEDFILEINFO *fi = NULL;
    UINT fl = 0;
    int ok = 0;
    void *buf;
    if (!n) return 0;
    buf = malloc(n);
    if (GetFileVersionInfoW(file, 0, n, buf) && VerQueryValueW(buf, L"\\", (void **)&fi, &fl) && fi) {
        v[0] = HIWORD(fi->dwFileVersionMS); v[1] = LOWORD(fi->dwFileVersionMS);
        v[2] = HIWORD(fi->dwFileVersionLS); v[3] = LOWORD(fi->dwFileVersionLS);
        ok = 1;
    }
    free(buf);
    return ok;
}

// Accepts the install folder or the FL64.exe path itself; normalizes `dir` to the folder.
// Returns 1 if it holds FL Studio 2025 (FL64.exe + FLEngine_x64.dll, version 25.x).
static int check_fl_dir(wchar_t *dir, wchar_t *why, int whycap, wchar_t *ver, int vercap) {
    wchar_t f[MAX_PATH * 2];
    WORD v[4];
    size_t n;
    while ((n = wcslen(dir)) > 0 && (dir[n - 1] == L' ' || dir[n - 1] == L'"')) dir[n - 1] = 0;
    while (dir[0] == L' ' || dir[0] == L'"') memmove(dir, dir + 1, wcslen(dir) * sizeof(wchar_t));
    n = wcslen(dir);
    if (n > 4 && _wcsicmp(dir + n - 4, L".exe") == 0) { wchar_t *s = wcsrchr(dir, L'\\'); if (s) *s = 0; }
    while ((n = wcslen(dir)) > 3 && dir[n - 1] == L'\\') dir[n - 1] = 0;
    ver[0] = 0;
    if (!dir[0]) { swprintf_s(why, whycap, L"Pick the FL Studio 2025 folder."); return 0; }
    {
        DWORD a = GetFileAttributesW(dir);
        if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) {
            swprintf_s(why, whycap, L"That folder doesn't exist."); return 0;
        }
    }
    swprintf_s(f, MAX_PATH * 2, L"%s\\FL64.exe", dir);
    if (GetFileAttributesW(f) == INVALID_FILE_ATTRIBUTES) { swprintf_s(why, whycap, L"No FL64.exe in that folder."); return 0; }
    if (!file_version(f, v)) { swprintf_s(why, whycap, L"FL64.exe has no version info - not FL Studio?"); return 0; }
    swprintf_s(ver, vercap, L"%u.%u.%u.%u", v[0], v[1], v[2], v[3]);
    if (v[0] != FLIM_FL_MAJOR) {
        swprintf_s(why, whycap, L"FL64.exe there is version %s, not FL Studio 2025 (25.x).", ver); return 0;
    }
    swprintf_s(f, MAX_PATH * 2, L"%s\\FLEngine_x64.dll", dir);
    if (GetFileAttributesW(f) == INVALID_FILE_ATTRIBUTES) { swprintf_s(why, whycap, L"No FLEngine_x64.dll in that folder."); return 0; }
    if (file_version(f, v)) swprintf_s(ver, vercap, L"%u.%u.%u.%u", v[0], v[1], v[2], v[3]);
    why[0] = 0;
    return 1;
}

static void browse_folder(HWND dlg) {
    IFileOpenDialog *fd = NULL;
    IShellItem *it = NULL;
    wchar_t *path = NULL;
    if (FAILED(CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileOpenDialog, (void **)&fd)))
        return;
    fd->lpVtbl->SetOptions(fd, FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    fd->lpVtbl->SetTitle(fd, L"Select the FL Studio 2025 folder (contains FL64.exe)");
    if (SUCCEEDED(fd->lpVtbl->Show(fd, dlg)) && SUCCEEDED(fd->lpVtbl->GetResult(fd, &it))) {
        if (SUCCEEDED(it->lpVtbl->GetDisplayName(it, SIGDN_FILESYSPATH, &path))) {
            SetDlgItemTextW(dlg, IDC_FLDIR, path);
            CoTaskMemFree(path);
        }
        it->lpVtbl->Release(it);
    }
    fd->lpVtbl->Release(fd);
}

static void show_fl_info(HWND dlg) {
    wchar_t dir[MAX_PATH * 2], why[256], ver[64], line[320];
    GetDlgItemTextW(dlg, IDC_FLDIR, dir, MAX_PATH * 2);
    if (check_fl_dir(dir, why, 256, ver, 64)) swprintf_s(line, 320, L"\x2714 FL Studio %s found.", ver);
    else swprintf_s(line, 320, L"\x2716 %s", why);
    SetDlgItemTextW(dlg, IDC_FLINFO, line);
}

static INT_PTR CALLBACK setup_proc(HWND dlg, UINT m, WPARAM wp, LPARAM lp) {
    (void)lp;
    switch (m) {
    case WM_INITDIALOG: {
        wchar_t v[MAX_PATH * 2];
        HICON ic = LoadIconW(GetModuleHandleW(NULL), L"IDI_FLIM");
        flim_dark_init(dlg);
        if (ic) { SendMessageW(dlg, WM_SETICON, ICON_BIG, (LPARAM)ic); SendMessageW(dlg, WM_SETICON, ICON_SMALL, (LPARAM)ic); }
        flimcfg_get(L"fl_dir", v, MAX_PATH * 2);
        if (!v[0]) wcscpy_s(v, MAX_PATH * 2, DEFAULT_FL_DIR);
        SetDlgItemTextW(dlg, IDC_FLDIR, v);
        flimcfg_get(L"name", v, MAX_PATH * 2);
        SetDlgItemTextW(dlg, IDC_NAME, v);
        SendDlgItemMessageW(dlg, IDC_NAME, EM_LIMITTEXT, 64, 0);
        show_fl_info(dlg);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_BROWSE: browse_folder(dlg); return TRUE;
        case IDC_FLDIR: if (HIWORD(wp) == EN_CHANGE) show_fl_info(dlg); return TRUE;
        case IDOK: {
            wchar_t dir[MAX_PATH * 2], why[256], ver[64], raw[128], name[FLIM_NAME_MAX + 1];
            GetDlgItemTextW(dlg, IDC_FLDIR, dir, MAX_PATH * 2);
            if (!check_fl_dir(dir, why, 256, ver, 64)) {
                fail_box(dlg, L"%s", why);
                SetFocus(GetDlgItem(dlg, IDC_FLDIR));
                return TRUE;
            }
            GetDlgItemTextW(dlg, IDC_NAME, raw, 128);
            if (!flim_sanitize_name(raw, name, FLIM_NAME_MAX + 1)) {
                fail_box(dlg, L"Enter a name with at least one letter or digit.");
                SetFocus(GetDlgItem(dlg, IDC_NAME));
                return TRUE;
            }
            flimcfg_set(L"fl_dir", dir);
            flimcfg_set(L"name", name);
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        case IDCANCEL: EndDialog(dlg, IDCANCEL); return TRUE;
        }
        break;
    case WM_CTLCOLORDLG:
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORBTN:
        return flim_dark_ctlcolor(m, wp);
    }
    return FALSE;
}

static int config_ok(void) {
    wchar_t dir[MAX_PATH * 2], name[128], why[256], ver[64];
    flimcfg_get(L"fl_dir", dir, MAX_PATH * 2);
    flimcfg_get(L"name", name, 128);
    return name[0] && check_fl_dir(dir, why, 256, ver, 64);
}

static int launch(const wchar_t *flDir) {
    wchar_t fl[MAX_PATH * 2], dll[MAX_PATH * 2], why[256], ver[64], dirCopy[MAX_PATH * 2];

    wcscpy_s(dirCopy, MAX_PATH * 2, flDir);
    check_fl_dir(dirCopy, why, 256, ver, 64);
    {
        int i, known = 0;
        for (i = 0; i < (int)(sizeof(FLIM_FL_BUILDS) / sizeof(FLIM_FL_BUILDS[0])); i++)
            if (wcscmp(ver, FLIM_FL_BUILDS[i]) == 0) known = 1;
        if (!known) {
            wchar_t msg[768];
            swprintf_s(msg, 768,
                L"This FL Studio is version %s. flcoop supports these builds: %s.\n\n"
                L"flcoop needs to know where things are inside each FL build, so with this one it stays "
                L"off and FL runs as usual.\n\nStart FL Studio anyway?",
                ver, FLIM_FL_BUILDS_TEXT);
            if (MessageBoxW(NULL, msg, L"flcoop", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return 1;
        }
    }
    swprintf_s(fl, MAX_PATH * 2, L"%s\\FL64.exe", flDir);

    // engine DLL sits next to flcoop.exe
    GetModuleFileNameW(NULL, dll, MAX_PATH * 2);
    wchar_t *slash = wcsrchr(dll, L'\\');
    if (slash) wcscpy_s(slash + 1, MAX_PATH * 2 - (size_t)(slash + 1 - dll), L"flcoop_engine.dll");
    if (GetFileAttributesW(dll) == INVALID_FILE_ATTRIBUTES) {
        fail_box(NULL, L"flcoop_engine.dll was not found next to flcoop.exe:\n%s", dll);
        return 1;
    }

    // Ensure official FL Studio Python MIDI bridge script + registry binding are ready before FL boots.
    {
        int flMajor = _wtoi(ver);
        if (flMajor <= 0) flMajor = FLIM_FL_MAJOR;
        flcoop_midi_bridge_setup(flMajor);
    }

    STARTUPINFOW si; PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si)); si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));

    // FL's working directory = its install folder, as when started from its own shortcut
    if (!CreateProcessW(fl, NULL, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, flDir, &si, &pi)) {
        fail_box(NULL, L"Could not start FL Studio (error %lu):\n%s", GetLastError(), fl);
        return 1;
    }

    SIZE_T nbytes = (wcslen(dll) + 1) * sizeof(wchar_t);
    void *remote = VirtualAllocEx(pi.hProcess, NULL, nbytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote || !WriteProcessMemory(pi.hProcess, remote, dll, nbytes, NULL)) {
        fail_box(NULL, L"Could not load the flcoop engine into FL (alloc/write error %lu).", GetLastError());
        TerminateProcess(pi.hProcess, 1); return 1;
    }

    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    LPTHREAD_START_ROUTINE loadlib = (LPTHREAD_START_ROUTINE)GetProcAddress(k32, "LoadLibraryW");
    HANDLE th = CreateRemoteThread(pi.hProcess, NULL, 0, loadlib, remote, 0, NULL);
    if (!th) {
        fail_box(NULL, L"Could not load the flcoop engine into FL (CreateRemoteThread error %lu).", GetLastError());
        TerminateProcess(pi.hProcess, 1); return 1;
    }
    DWORD wr = WaitForSingleObject(th, 15000);
    if (wr != WAIT_OBJECT_0) {
        fail_box(NULL, L"Timed out loading flcoop_engine.dll into FL Studio (wait=%lu, err=%lu).\n\n"
                       L"Check if antivirus is blocking DLL loading.", wr, GetLastError());
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(th); CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        return 1;
    }
    DWORD exitCode = 0;
    BOOL gotExit = GetExitCodeThread(th, &exitCode);
    VirtualFreeEx(pi.hProcess, remote, 0, MEM_RELEASE);
    if (!gotExit || exitCode == 0) {
        fail_box(NULL, L"FL Studio failed to load flcoop_engine.dll (LoadLibraryW returned 0).\n\n"
                       L"Make sure flcoop_engine.dll is in the same folder as flcoop.exe.");
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(th); CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        return 1;
    }

    ResumeThread(pi.hThread);

    CloseHandle(th); CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return 0;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show) {
    int argc = 0, i, setup = 0, noUpdate = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    wchar_t dir[MAX_PATH * 2], flDir[MAX_PATH * 2] = L"";
    (void)prev; (void)cmd; (void)show;
    for (i = 1; i < argc; i++) {
        if (_wcsicmp(argv[i], L"--setup") == 0 || _wcsicmp(argv[i], L"/setup") == 0) setup = 1;
        else if (_wcsicmp(argv[i], L"--no-update") == 0) noUpdate = 1;
        // dev / tests: start the FL in another folder this once (flim.ini keeps its own)
        else if (_wcsicmp(argv[i], L"--fl-dir") == 0 && i + 1 < argc) wcscpy_s(flDir, MAX_PATH * 2, argv[++i]);
    }
    LocalFree(argv);

    SetProcessDPIAware();
    if (!noUpdate && flim_check_and_update()) return 0;
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (setup || !config_ok()) {
        if (DialogBoxParamW(inst, MAKEINTRESOURCEW(IDD_SETUP), NULL, setup_proc, 0) != IDOK) return 1;
    }
    CoUninitialize();
    if (flDir[0]) return launch(flDir);
    flimcfg_get(L"fl_dir", dir, MAX_PATH * 2);
    return launch(dir);
}
