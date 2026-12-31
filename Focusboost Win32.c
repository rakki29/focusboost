/*
 * FocusBoost Win32 v1.0.0
 * Ultra-lightweight background resource optimizer for Windows 10 32-bit (2 GB RAM / Core 2 Duo).
 * - Uses ~1 MB RAM and ~0% CPU (pure Win32 API, zero external DLLs!)
 * - Automatically boosts CPU priority of the active foreground app (e.g. Chrome, TabMirrorWiFi).
 * - Lowers priority of non-critical background apps while skipping essential Windows processes.
 * - Gently trims idle background RAM working sets when free physical RAM drops below 300 MB.
 * - System tray icon with Pause/Resume, Trim RAM Now, and Exit (restores all priorities on exit).
 */

#define _WIN32_WINNT 0x0600
#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <shellapi.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>

#define WM_TRAYICON   (WM_USER + 1)
#define ID_TIMER      100
#define ID_MENU_PAUSE 2001
#define ID_MENU_TRIM  2002
#define ID_MENU_EXIT  2003

#define LOW_RAM_MB    300ULL
#define MAX_TRACKED   256

typedef struct {
    DWORD pid;
    DWORD orig_priority;
} TrackedProc;

static NOTIFYICONDATAA g_nid;
static BOOL g_enabled = TRUE;
static DWORD g_active_pid = 0;
static char g_active_name[64] = "Idle";
static TrackedProc g_tracked[MAX_TRACKED];
static int g_tracked_count = 0;
static DWORD g_last_trim_tick = 0;

static const char *PROTECTED_NAMES[] = {
    "system",
    "system idle process",
    "registry",
    "smss.exe",
    "csrss.exe",
    "wininit.exe",
    "services.exe",
    "lsass.exe",
    "winlogon.exe",
    "svchost.exe",
    "dwm.exe",
    "explorer.exe",
    "fontdrvhost.exe",
    "audiodg.exe",
    "spoolsv.exe",
    "taskmgr.exe",
    "conhost.exe",
    "ctfmon.exe",
    "focusboost-win32.exe",
    "tabmirrorwifi-win32.exe",
    NULL
};

static void to_lower_copy(const char *src, char *dst, size_t max_len) {
    size_t i = 0;
    for (; src[i] && i + 1 < max_len; i++) {
        dst[i] = (char)tolower((unsigned char)src[i]);
    }
    dst[i] = '\0';
}

static BOOL is_protected_name(const char *exe_name) {
    char low[MAX_PATH];
    to_lower_copy(exe_name, low, sizeof(low));
    for (int i = 0; PROTECTED_NAMES[i] != NULL; i++) {
        if (strcmp(low, PROTECTED_NAMES[i]) == 0) return TRUE;
    }
    return FALSE;
}

static int find_tracked(DWORD pid) {
    for (int i = 0; i < g_tracked_count; i++) {
        if (g_tracked[i].pid == pid) return i;
    }
    return -1;
}

static void record_original_priority(DWORD pid, DWORD orig) {
    if (find_tracked(pid) >= 0) return;
    if (g_tracked_count < MAX_TRACKED) {
        g_tracked[g_tracked_count].pid = pid;
        g_tracked[g_tracked_count].orig_priority = orig;
        g_tracked_count++;
    }
}

static void restore_all_priorities(void) {
    for (int i = 0; i < g_tracked_count; i++) {
        HANDLE h = OpenProcess(PROCESS_SET_INFORMATION, FALSE, g_tracked[i].pid);
        if (h) {
            SetPriorityClass(h, g_tracked[i].orig_priority);
            CloseHandle(h);
        }
    }
    g_tracked_count = 0;
    g_active_pid = 0;
}

static void trim_background_ram(DWORD keep_pid) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;

    PROCESSENTRY32 pe;
    pe.dwSize = sizeof(pe);
    if (Process32First(snap, &pe)) {
        do {
            DWORD pid = pe.th32ProcessID;
            if (pid <= 4 || pid == keep_pid || pid == GetCurrentProcessId()) continue;
            if (is_protected_name(pe.szExeFile)) continue;

            HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_SET_QUOTA, FALSE, pid);
            if (h) {
                EmptyWorkingSet(h);
                CloseHandle(h);
            }
        } while (Process32Next(snap, &pe));
    }
    CloseHandle(snap);
}

static void get_exe_name_for_pid(DWORD pid, char *out, size_t max_len) {
    out[0] = '\0';
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32 pe;
    pe.dwSize = sizeof(pe);
    if (Process32First(snap, &pe)) {
        do {
            if (pe.th32ProcessID == pid) {
                strncpy(out, pe.szExeFile, max_len - 1);
                out[max_len - 1] = '\0';
                break;
            }
        } while (Process32Next(snap, &pe));
    }
    CloseHandle(snap);
}

static void update_tray_tooltip(DWORD free_mb) {
    if (!g_enabled) {
        snprintf(g_nid.szTip, sizeof(g_nid.szTip), "FocusBoost: Paused | Free RAM: %lu MB", (unsigned long)free_mb);
    } else {
        snprintf(g_nid.szTip, sizeof(g_nid.szTip), "FocusBoost: %s | Free: %lu MB", g_active_name, (unsigned long)free_mb);
    }
    g_nid.szTip[sizeof(g_nid.szTip) - 1] = '\0';
    Shell_NotifyIconA(NIM_MODIFY, &g_nid);
}

static void run_boost_tick(void) {
    MEMORYSTATUSEX mem;
    mem.dwLength = sizeof(mem);
    DWORD free_mb = 0;
    if (GlobalMemoryStatusEx(&mem)) {
        free_mb = (DWORD)(mem.ullAvailPhys / (1024ULL * 1024ULL));
    }

    if (!g_enabled) {
        update_tray_tooltip(free_mb);
        return;
    }

    HWND fg = GetForegroundWindow();
    DWORD fg_pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &fg_pid);

    if (fg_pid > 4 && fg_pid != GetCurrentProcessId() && fg_pid != g_active_pid) {
        char fg_name[64];
        get_exe_name_for_pid(fg_pid, fg_name, sizeof(fg_name));
        if (fg_name[0] != '\0' && !is_protected_name(fg_name)) {
            g_active_pid = fg_pid;
            strncpy(g_active_name, fg_name, sizeof(g_active_name) - 1);
            g_active_name[sizeof(g_active_name) - 1] = '\0';

            // 1. Boost the foreground app & lower other non-critical user apps
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if (snap != INVALID_HANDLE_VALUE) {
                PROCESSENTRY32 pe;
                pe.dwSize = sizeof(pe);
                if (Process32First(snap, &pe)) {
                    do {
                        DWORD pid = pe.th32ProcessID;
                        if (pid <= 4 || pid == GetCurrentProcessId()) continue;
                        if (is_protected_name(pe.szExeFile)) continue;

                        HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_SET_INFORMATION, FALSE, pid);
                        if (!h) continue;

                        DWORD cur = GetPriorityClass(h);
                        if (cur != 0) {
                            record_original_priority(pid, cur);
                            if (pid == fg_pid) {
                                // Boost active app safely (never REALTIME!)
                                SetPriorityClass(h, ABOVE_NORMAL_PRIORITY_CLASS);
                            } else {
                                // Throttle non-critical background apps
                                SetPriorityClass(h, BELOW_NORMAL_PRIORITY_CLASS);
                            }
                        }
                        CloseHandle(h);
                    } while (Process32Next(snap, &pe));
                }
                CloseHandle(snap);
            }
        }
    }

    // 2. Gently trim idle background RAM when free physical RAM is low (< 300 MB)
    DWORD now = GetTickCount();
    if (free_mb > 0 && free_mb < LOW_RAM_MB && (now - g_last_trim_tick) > 15000) {
        g_last_trim_tick = now;
        trim_background_ram(g_active_pid);
    }

    update_tray_tooltip(free_mb);
}

static void show_tray_menu(HWND hwnd) {
    POINT pt;
    GetCursorPos(&pt);
    HMENU menu = CreatePopupMenu();
    AppendMenuA(menu, MF_STRING, ID_MENU_PAUSE, g_enabled ? "Pause FocusBoost" : "Resume FocusBoost");
    AppendMenuA(menu, MF_STRING, ID_MENU_TRIM, "Free Background RAM Now");
    AppendMenuA(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuA(menu, MF_STRING, ID_MENU_EXIT, "Exit (Restore Priorities)");

    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, NULL);
    PostMessageA(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_TIMER:
            if (wp == ID_TIMER) run_boost_tick();
            return 0;

        case WM_TRAYICON:
            if (lp == WM_RBUTTONUP || lp == WM_LBUTTONUP) {
                show_tray_menu(hwnd);
            }
            return 0;

        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case ID_MENU_PAUSE:
                    g_enabled = !g_enabled;
                    if (!g_enabled) restore_all_priorities();
                    run_boost_tick();
                    break;
                case ID_MENU_TRIM:
                    trim_background_ram(g_active_pid);
                    run_boost_tick();
                    break;
                case ID_MENU_EXIT:
                    KillTimer(hwnd, ID_TIMER);
                    restore_all_priorities();
                    Shell_NotifyIconA(NIM_DELETE, &g_nid);
                    PostQuitMessage(0);
                    break;
            }
            return 0;

        case WM_DESTROY:
            KillTimer(hwnd, ID_TIMER);
            restore_all_priorities();
            Shell_NotifyIconA(NIM_DELETE, &g_nid);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR cmd, int show) {
    (void)hPrev; (void)cmd; (void)show;

    // Prevent multiple instances
    HANDLE mutex = CreateMutexA(NULL, TRUE, "FocusBoostWin32SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (mutex) CloseHandle(mutex);
        return 0;
    }

    WNDCLASSA wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hInst;
    wc.lpszClassName = "FocusBoostWin32Class";
    RegisterClassA(&wc);

    HWND hwnd = CreateWindowA(wc.lpszClassName, "FocusBoost", 0, 0, 0, 0, 0, NULL, NULL, hInst, NULL);
    if (!hwnd) return 1;

    memset(&g_nid, 0, sizeof(g_nid));
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon = LoadIconA(NULL, IDI_SHIELD);
    strcpy(g_nid.szTip, "FocusBoost: Starting...");
    Shell_NotifyIconA(NIM_ADD, &g_nid);

    SetTimer(hwnd, ID_TIMER, 1500, NULL);
    run_boost_tick();

    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    if (mutex) CloseHandle(mutex);
    return 0;
}