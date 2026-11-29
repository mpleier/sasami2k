/*
 * SASAMI2k single-file portable launcher.
 *
 * The finished executable is this stub with a payload appended:
 *
 *     [stub PE] [payload] [footer: "S2KPORT1" | u64 payload offset | u64 payload length]
 *
 * payload = repeated records  u16 path length | path (UTF-8, '\\'-separated) | u32 size | bytes
 *           terminated by a record with path length 0.
 *
 * At start the launcher
 *   1. unpacks the payload into a fresh private folder under %TEMP%,
 *   2. copies the user's state (SASAMI2k.ini, SASAMI2k_Translator.ini, sasami2k.m3u and
 *      the Plugins folder) from beside this executable into it, falling back to the
 *      shipped *.default.ini files on first run,
 *   3. starts sasami2k.exe there inside a job object and waits until every process of
 *      the job (the player and anything it starts, such as the Translator) has ended,
 *   4. copies changed state files back beside this executable and deletes the folder.
 *
 * The three DirectShow filters are not registered anywhere: the payload carries
 * sasami2k.exe.manifest, a registration-free COM manifest, so CoCreateInstance in the
 * player resolves the filter CLSIDs from the files next to it.
 *
 * Exit code: the player's exit code, or 1 if the launcher itself failed.
 */
#define WIN32_LEAN_AND_MEAN
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#define FOOTER_MAGIC "S2KPORT1"
#define FOOTER_SIZE 24
#define RUN_PREFIX L"SASAMI2k-run-"
#define PLAYER_EXE L"sasami2k.exe"
#define LOCAL_RUN_DIR L".SASAMI2k-run"

typedef struct {
    const wchar_t *live;     /* file beside the launcher and in the run folder */
    const wchar_t *fallback; /* payload file used when the live one does not exist yet */
} StateFile;

static const StateFile STATE_FILES[] = {
    { L"SASAMI2k.ini",            L"SASAMI2k.default.ini" },
    { L"SASAMI2k_Translator.ini", L"SASAMI2k_Translator.default.ini" },
    { L"sasami2k.m3u",            NULL },
};
#define STATE_COUNT (sizeof(STATE_FILES) / sizeof(STATE_FILES[0]))

static wchar_t g_selfPath[MAX_PATH * 2];
static wchar_t g_homeDir[MAX_PATH * 2];   /* folder of this executable */
static wchar_t g_runDir[MAX_PATH * 2];    /* private extraction folder */

static void fail(const wchar_t *fmt, ...)
{
    wchar_t msg[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf(msg, 2047, fmt, ap);
    va_end(ap);
    msg[2047] = 0;
    MessageBoxW(NULL, msg, L"SASAMI2k portable", MB_OK | MB_ICONERROR);
}

static void path_join(wchar_t *out, size_t cap, const wchar_t *a, const wchar_t *b)
{
    _snwprintf(out, cap - 1, L"%s\\%s", a, b);
    out[cap - 1] = 0;
}

static int read_file(const wchar_t *path, BYTE **data, DWORD *size)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart > 64 * 1024 * 1024) { CloseHandle(h); return 0; }
    BYTE *buf = (BYTE *)HeapAlloc(GetProcessHeap(), 0, (SIZE_T)sz.QuadPart + 1);
    DWORD got = 0;
    if (!buf) { CloseHandle(h); return 0; }
    if (sz.QuadPart && (!ReadFile(h, buf, (DWORD)sz.QuadPart, &got, NULL) || got != (DWORD)sz.QuadPart)) {
        HeapFree(GetProcessHeap(), 0, buf);
        CloseHandle(h);
        return 0;
    }
    CloseHandle(h);
    *data = buf;
    *size = (DWORD)sz.QuadPart;
    return 1;
}

static int write_file(const wchar_t *path, const BYTE *data, DWORD size)
{
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    DWORD put = 0;
    int ok = (size == 0) || (WriteFile(h, data, size, &put, NULL) && put == size);
    ok = CloseHandle(h) && ok;
    return ok;
}

/* Create every directory on the way to a file path (the file itself excluded). */
static void make_parents(const wchar_t *filePath)
{
    wchar_t tmp[MAX_PATH * 2];
    wcsncpy(tmp, filePath, MAX_PATH * 2 - 1);
    tmp[MAX_PATH * 2 - 1] = 0;
    size_t base = wcslen(g_runDir) + 1;
    for (wchar_t *p = tmp + base; *p; ++p) {
        if (*p == L'\\') {
            *p = 0;
            CreateDirectoryW(tmp, NULL);
            *p = L'\\';
        }
    }
}

static void delete_tree(const wchar_t *dir)
{
    wchar_t pattern[MAX_PATH * 2], child[MAX_PATH * 2];
    WIN32_FIND_DATAW fd;
    path_join(pattern, MAX_PATH * 2, dir, L"*");
    HANDLE f = FindFirstFileW(pattern, &fd);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            path_join(child, MAX_PATH * 2, dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                delete_tree(child);
            } else {
                SetFileAttributesW(child, FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(child);
            }
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    RemoveDirectoryW(dir);
}

/* Remove run folders that earlier launches could not delete (a crash, a file still in use). */
static void sweep_stale_runs(const wchar_t *tempDir)
{
    wchar_t pattern[MAX_PATH * 2], child[MAX_PATH * 2];
    WIN32_FIND_DATAW fd;
    path_join(pattern, MAX_PATH * 2, tempDir, RUN_PREFIX L"*");
    HANDLE f = FindFirstFileW(pattern, &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        path_join(child, MAX_PATH * 2, tempDir, fd.cFileName);
        /* A live run holds its lock file open without delete sharing, so this fails there. */
        wchar_t lock[MAX_PATH * 2];
        path_join(lock, MAX_PATH * 2, child, L".lock");
        if (GetFileAttributesW(lock) != INVALID_FILE_ATTRIBUTES && !DeleteFileW(lock)) continue;
        delete_tree(child);
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}

static void err_text(DWORD code, wchar_t *buf, DWORD cap)
{
    buf[0] = 0;
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, code, 0, buf, cap, NULL);
    for (size_t n = wcslen(buf); n && (buf[n - 1] == L'\r' || buf[n - 1] == L'\n' || buf[n - 1] == L'.'); --n)
        buf[n - 1] = 0;
}

/* Create <base>\SASAMI2k-run-<pid>-<tick>-<n> (and <base> itself if missing) into g_runDir. */
static int make_run_dir(const wchar_t *base, DWORD *err)
{
    if (!CreateDirectoryW(base, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
        int rc = SHCreateDirectoryExW(NULL, base, NULL);
        if (rc != ERROR_SUCCESS && rc != ERROR_ALREADY_EXISTS) { *err = (DWORD)rc; return 0; }
    }
    sweep_stale_runs(base);
    for (int attempt = 0; attempt < 8; ++attempt) {
        _snwprintf(g_runDir, MAX_PATH * 2 - 1, L"%s\\" RUN_PREFIX L"%lu-%lu-%d", base,
                   GetCurrentProcessId(), GetTickCount(), attempt);
        g_runDir[MAX_PATH * 2 - 1] = 0;
        if (CreateDirectoryW(g_runDir, NULL)) return 1;
        *err = GetLastError();
        if (*err != ERROR_ALREADY_EXISTS) return 0;
    }
    return 0;
}

static int extract_payload(void)
{
    BYTE *self = NULL;
    DWORD selfSize = 0;
    if (!read_file(g_selfPath, &self, &selfSize) || selfSize < FOOTER_SIZE) {
        fail(L"Cannot read %s.", g_selfPath);
        return 0;
    }
    const BYTE *foot = self + selfSize - FOOTER_SIZE;
    uint64_t off, len;
    memcpy(&off, foot + 8, 8);
    memcpy(&len, foot + 16, 8);
    if (memcmp(foot, FOOTER_MAGIC, 8) || off + len + FOOTER_SIZE != selfSize) {
        fail(L"This launcher carries no SASAMI2k payload.\n\nBuild it with pack.py.");
        return 0;
    }
    const BYTE *p = self + off, *end = self + off + len;
    int files = 0;
    for (;;) {
        uint16_t nlen;
        uint32_t size;
        if (p + 2 > end) goto corrupt;
        memcpy(&nlen, p, 2); p += 2;
        if (nlen == 0) break;
        if (p + nlen + 4 > end || nlen >= 512) goto corrupt;
        char name[512];
        memcpy(name, p, nlen); name[nlen] = 0; p += nlen;
        memcpy(&size, p, 4); p += 4;
        if (p + size > end) goto corrupt;
        if (strstr(name, "..") || name[0] == '\\' || strchr(name, ':')) goto corrupt;

        wchar_t wname[512], dest[MAX_PATH * 2];
        if (!MultiByteToWideChar(CP_UTF8, 0, name, -1, wname, 512)) goto corrupt;
        path_join(dest, MAX_PATH * 2, g_runDir, wname);
        make_parents(dest);
        if (!write_file(dest, p, size)) {
            fail(L"Cannot write %s (error %lu).", dest, GetLastError());
            HeapFree(GetProcessHeap(), 0, self);
            return 0;
        }
        p += size;
        ++files;
    }
    HeapFree(GetProcessHeap(), 0, self);
    return files;
corrupt:
    HeapFree(GetProcessHeap(), 0, self);
    fail(L"The embedded payload is damaged. Download or rebuild the executable.");
    return 0;
}

static int copy_file(const wchar_t *from, const wchar_t *to)
{
    return CopyFileW(from, to, FALSE) != 0;
}

/* Copy Plugins\* beside the launcher into the run folder (one level, as the player expects). */
static void stage_plugins(void)
{
    wchar_t src[MAX_PATH * 2], pattern[MAX_PATH * 2], dst[MAX_PATH * 2], a[MAX_PATH * 2], b[MAX_PATH * 2];
    WIN32_FIND_DATAW fd;
    path_join(src, MAX_PATH * 2, g_homeDir, L"Plugins");
    path_join(dst, MAX_PATH * 2, g_runDir, L"Plugins");
    path_join(pattern, MAX_PATH * 2, src, L"*");
    HANDLE f = FindFirstFileW(pattern, &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    CreateDirectoryW(dst, NULL);
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        path_join(a, MAX_PATH * 2, src, fd.cFileName);
        path_join(b, MAX_PATH * 2, dst, fd.cFileName);
        copy_file(a, b);
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}

typedef struct { BYTE *data; DWORD size; int present; } Snapshot;

static void snapshot(const wchar_t *path, Snapshot *s)
{
    s->data = NULL; s->size = 0;
    s->present = read_file(path, &s->data, &s->size);
}

static int same_as(const wchar_t *path, const Snapshot *s)
{
    Snapshot now;
    snapshot(path, &now);
    int same = (now.present == s->present) &&
               (!now.present || (now.size == s->size && !memcmp(now.data, s->data, s->size)));
    if (now.data) HeapFree(GetProcessHeap(), 0, now.data);
    return same;
}

/* Append one argument to a command line using the CommandLineToArgvW quoting rules. */
static void append_arg(wchar_t *cmd, size_t cap, const wchar_t *arg)
{
    size_t n = wcslen(cmd);
    if (n + 4 >= cap) return;
    cmd[n++] = L' ';
    cmd[n++] = L'"';
    for (const wchar_t *s = arg; *s && n + 4 < cap; ++s) {
        size_t bs = 0;
        while (*s == L'\\') { ++bs; ++s; }
        if (*s == 0) { for (size_t i = 0; i < bs * 2 && n + 3 < cap; ++i) cmd[n++] = L'\\'; break; }
        if (*s == L'"') { for (size_t i = 0; i < bs * 2 + 1 && n + 3 < cap; ++i) cmd[n++] = L'\\'; }
        else { for (size_t i = 0; i < bs && n + 3 < cap; ++i) cmd[n++] = L'\\'; }
        cmd[n++] = *s;
    }
    cmd[n++] = L'"';
    cmd[n] = 0;
}

/* The player's idle window is a small captionless popup that is easy to lose behind other
   windows. Once it exists, hand it the foreground this launcher received from Explorer. */
typedef struct { DWORD pid; HWND found; } FindWin;

static BOOL CALLBACK find_player_window(HWND h, LPARAM lp)
{
    FindWin *fw = (FindWin *)lp;
    DWORD pid = 0;
    RECT r;
    GetWindowThreadProcessId(h, &pid);
    if (pid == fw->pid && IsWindowVisible(h) && GetWindowRect(h, &r) &&
        r.right - r.left > 16 && r.bottom - r.top > 16) {
        fw->found = h;
        return FALSE;
    }
    return TRUE;
}

static void bring_to_front(HANDLE proc, DWORD pid)
{
    WaitForInputIdle(proc, 10000);
    for (int i = 0; i < 50; ++i) {               /* up to ~10 s for the form to appear */
        FindWin fw = { pid, NULL };
        EnumWindows(find_player_window, (LPARAM)&fw);
        if (fw.found) {
            if (IsIconic(fw.found)) ShowWindow(fw.found, SW_RESTORE);
            SetForegroundWindow(fw.found);
            BringWindowToTop(fw.found);
            return;
        }
        if (WaitForSingleObject(proc, 200) != WAIT_TIMEOUT) return;
    }
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, LPWSTR cmdLine, int show)
{
    (void)inst; (void)prev; (void)cmdLine; (void)show;

    DWORD n = GetModuleFileNameW(NULL, g_selfPath, MAX_PATH * 2);
    if (!n || n >= MAX_PATH * 2) { fail(L"Cannot determine the launcher path."); return 1; }
    wcscpy(g_homeDir, g_selfPath);
    wchar_t *slash = wcsrchr(g_homeDir, L'\\');
    if (!slash) return 1;
    *slash = 0;

    /* Settings must be able to live beside the executable. */
    {
        wchar_t probe[MAX_PATH * 2];
        path_join(probe, MAX_PATH * 2, g_homeDir, L".sasami2k-write-test");
        HANDLE h = CreateFileW(probe, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            fail(L"SASAMI2k keeps its settings next to this executable, but this folder is not writable:\n\n%s\n\n"
                 L"Move the executable to a folder you can write to (Desktop, a USB stick, ...).", g_homeDir);
            return 1;
        }
        CloseHandle(h);
    }

    /* Private run folder: %TEMP% first, then a hidden folder beside the executable. */
    wchar_t tempDir[MAX_PATH * 2], localDir[MAX_PATH * 2];
    DWORD tl = GetTempPathW(MAX_PATH * 2, tempDir);
    if (!tl || tl >= MAX_PATH * 2) tempDir[0] = 0;
    else if (tempDir[tl - 1] == L'\\') tempDir[tl - 1] = 0;
    path_join(localDir, MAX_PATH * 2, g_homeDir, LOCAL_RUN_DIR);
    const wchar_t *bases[2] = { tempDir, localDir };
    DWORD errs[2] = { ERROR_PATH_NOT_FOUND, 0 };
    int made = 0;
    for (int b = 0; b < 2 && !made; ++b) {
        if (!bases[b][0]) continue;
        made = make_run_dir(bases[b], &errs[b]);
        if (made && b == 1) SetFileAttributesW(localDir, FILE_ATTRIBUTE_HIDDEN);
    }
    if (!made) {
        wchar_t e0[256], e1[256];
        err_text(errs[0], e0, 256);
        err_text(errs[1], e1, 256);
        fail(L"Cannot create a working folder for the player.\n\n%s\\" RUN_PREFIX L"...\n  error %lu: %s\n\n%s\\" RUN_PREFIX L"...\n  error %lu: %s",
             tempDir, errs[0], e0, localDir, errs[1], e1);
        return 1;
    }

    wchar_t lockPath[MAX_PATH * 2];
    path_join(lockPath, MAX_PATH * 2, g_runDir, L".lock");
    HANDLE lock = CreateFileW(lockPath, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_HIDDEN, NULL);

    int rc = 1;
    if (!extract_payload()) goto cleanup;

    /* Stage the user's state. */
    Snapshot staged[STATE_COUNT];
    wchar_t homeFile[STATE_COUNT][MAX_PATH * 2], runFile[STATE_COUNT][MAX_PATH * 2];
    for (size_t i = 0; i < STATE_COUNT; ++i) {
        path_join(homeFile[i], MAX_PATH * 2, g_homeDir, STATE_FILES[i].live);
        path_join(runFile[i], MAX_PATH * 2, g_runDir, STATE_FILES[i].live);
        if (GetFileAttributesW(homeFile[i]) != INVALID_FILE_ATTRIBUTES) {
            copy_file(homeFile[i], runFile[i]);
        } else if (STATE_FILES[i].fallback) {
            wchar_t def[MAX_PATH * 2];
            path_join(def, MAX_PATH * 2, g_runDir, STATE_FILES[i].fallback);
            copy_file(def, runFile[i]);
        }
        snapshot(runFile[i], &staged[i]);
        /* A first run always writes the settings file out, even if the player leaves it alone. */
        if (GetFileAttributesW(homeFile[i]) == INVALID_FILE_ATTRIBUTES && staged[i].present) {
            HeapFree(GetProcessHeap(), 0, staged[i].data);
            staged[i].data = NULL; staged[i].size = 0; staged[i].present = 0;
        }
    }
    stage_plugins();

    /* Command line: player path, then our arguments with existing relative files made absolute
       (the player runs with the run folder as its working directory). */
    wchar_t player[MAX_PATH * 2], shortRun[MAX_PATH * 2], shortPlayer[MAX_PATH * 2];
    path_join(player, MAX_PATH * 2, g_runDir, PLAYER_EXE);
    /* The player is an ANSI program: hand it 8.3 paths so a non-ASCII user name still works. */
    if (!GetShortPathNameW(g_runDir, shortRun, MAX_PATH * 2)) wcscpy(shortRun, g_runDir);
    if (!GetShortPathNameW(player, shortPlayer, MAX_PATH * 2)) wcscpy(shortPlayer, player);

    static wchar_t cmd[32768];
    _snwprintf(cmd, 32767, L"\"%s\"", shortPlayer);
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; argv && i < argc; ++i) {
        wchar_t full[MAX_PATH * 2];
        const wchar_t *a = argv[i];
        if (a[0] != L'/' && GetFullPathNameW(a, MAX_PATH * 2, full, NULL) &&
            GetFileAttributesW(full) != INVALID_FILE_ATTRIBUTES) {
            a = full;
        }
        append_arg(cmd, 32768, a);
    }
    if (argv) LocalFree(argv);

    HANDLE job = CreateJobObjectW(NULL, NULL);
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof si);
    si.cb = sizeof si;
    ZeroMemory(&pi, sizeof pi);
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, shortRun, &si, &pi)) {
        fail(L"Cannot start the player (error %lu).", GetLastError());
        goto cleanup;
    }
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    AllowSetForegroundWindow(pi.dwProcessId);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    bring_to_front(pi.hProcess, pi.dwProcessId);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    rc = (int)code;

    /* Wait for anything the player started (the Translator) before taking the state back. */
    if (job) {
        for (;;) {
            JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info;
            if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &info, sizeof info, NULL) ||
                info.ActiveProcesses == 0)
                break;
            Sleep(500);
        }
        CloseHandle(job);
    }

    for (size_t i = 0; i < STATE_COUNT; ++i) {
        if (!same_as(runFile[i], &staged[i]) && GetFileAttributesW(runFile[i]) != INVALID_FILE_ATTRIBUTES) {
            if (!copy_file(runFile[i], homeFile[i]))
                fail(L"Could not save %s (error %lu).", homeFile[i], GetLastError());
        }
        if (staged[i].data) HeapFree(GetProcessHeap(), 0, staged[i].data);
    }

cleanup:
    if (lock != INVALID_HANDLE_VALUE) CloseHandle(lock);
    delete_tree(g_runDir);
    return rc;
}
