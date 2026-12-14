#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")

#define WM_TRAYICON  (WM_APP + 1)
#define ID_TRAY_ICON 1
#define IDM_TOGGLE   1001
#define IDM_EXIT     1002

typedef enum { ACTION_NONE = 0, ACTION_MOVE, ACTION_RESIZE } ActionMode;

static HHOOK          g_kb_hook         = NULL;
static HHOOK          g_mouse_hook      = NULL;
static HANDLE         g_wake_event      = NULL;
static HANDLE         g_worker          = NULL;
static HWND           g_tray_hwnd       = NULL;
static UINT           g_wm_taskbar      = 0;
static NOTIFYICONDATAW g_nid            = {0};
static volatile BOOL  g_running         = TRUE;
static volatile LONG  g_enabled         = 1;
static SRWLOCK        g_lock            = SRWLOCK_INIT;

static BOOL           g_alt_down        = FALSE;
static ActionMode     g_mode            = ACTION_NONE;
static HWND           g_target          = NULL;
static POINT          g_start_pt        = {0};
static POINT          g_cur_pt          = {0};
static RECT           g_start_rect      = {0};
static int            g_edge_x          = 0;
static int            g_edge_y          = 0;

static BOOL is_resizable(HWND hwnd) {
    LONG style = GetWindowLongW(hwnd, GWL_STYLE);
    return (style & WS_THICKFRAME) != 0;
}

static void reset_state_locked(void) {
    g_mode   = ACTION_NONE;
    g_target = NULL;
    g_edge_x = 0;
    g_edge_y = 0;
}

static void update_tray_tooltip(void) {
    BOOL active = (InterlockedCompareExchange(&g_enabled, 1, 1) != 0);
    lstrcpynW(
        g_nid.szTip,
        active ? L"AltClick (Active)" : L"AltClick (Paused)",
        ARRAYSIZE(g_nid.szTip)
    );
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

static void toggle_enabled(void) {
    LONG prev = InterlockedXor(&g_enabled, 1);
    if (prev == 1) {
        // Was enabled, now paused: clear any active drag/alt state
        g_alt_down = FALSE;
        AcquireSRWLockExclusive(&g_lock);
        reset_state_locked();
        ReleaseSRWLockExclusive(&g_lock);
    }
    update_tray_tooltip();
}

static void show_tray_menu(HWND hwnd) {
    POINT pt;
    GetCursorPos(&pt);

    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    BOOL active = (InterlockedCompareExchange(&g_enabled, 1, 1) != 0);
    AppendMenuW(menu, MF_STRING | (active ? MF_CHECKED : MF_UNCHECKED), IDM_TOGGLE, L"Enabled");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Exit");

    // Required by Win32 so clicking outside the menu dismisses it properly
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, NULL);
    PostMessageW(hwnd, WM_NULL, 0, 0);

    DestroyMenu(menu);
}

static LRESULT CALLBACK tray_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (g_wm_taskbar != 0 && msg == g_wm_taskbar) {
        // Re-add icon if explorer.exe restarts
        Shell_NotifyIconW(NIM_ADD, &g_nid);
        return 0;
    }

    switch (msg) {
        case WM_TRAYICON:
            if (lparam == WM_LBUTTONUP) {
                toggle_enabled();
            } else if (lparam == WM_RBUTTONUP || lparam == WM_CONTEXTMENU) {
                show_tray_menu(hwnd);
            }
            return 0;

        case WM_COMMAND:
            switch (LOWORD(wparam)) {
                case IDM_TOGGLE:
                    toggle_enabled();
                    break;
                case IDM_EXIT:
                    PostQuitMessage(0);
                    break;
            }
            return 0;

        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }

    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

static DWORD WINAPI worker_thread(LPVOID param) {
    (void)param;

    while (WaitForSingleObject(g_wake_event, INFINITE) == WAIT_OBJECT_0) {
        if (!g_running) break;

        AcquireSRWLockShared(&g_lock);
        ActionMode mode       = g_mode;
        HWND       target     = g_target;
        POINT      start_pt   = g_start_pt;
        POINT      cur_pt     = g_cur_pt;
        RECT       start_rect = g_start_rect;
        int        edge_x     = g_edge_x;
        int        edge_y     = g_edge_y;
        ReleaseSRWLockShared(&g_lock);

        if (mode == ACTION_NONE || !target) continue;

        int dx = cur_pt.x - start_pt.x;
        int dy = cur_pt.y - start_pt.y;

        if (mode == ACTION_MOVE) {
            SetWindowPos(
                target, NULL,
                start_rect.left + dx,
                start_rect.top  + dy,
                0, 0,
                SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE
            );
        } else if (mode == ACTION_RESIZE) {
            const int min_w = 100;
            const int min_h = 50;
            RECT r = start_rect;

            if (edge_x == -1) {
                r.left += dx;
                if (r.right - r.left < min_w) r.left = r.right - min_w;
            } else if (edge_x == 1) {
                r.right += dx;
                if (r.right - r.left < min_w) r.right = r.left + min_w;
            }

            if (edge_y == -1) {
                r.top += dy;
                if (r.bottom - r.top < min_h) r.top = r.bottom - min_h;
            } else if (edge_y == 1) {
                r.bottom += dy;
                if (r.bottom - r.top < min_h) r.bottom = r.top + min_h;
            }

            SetWindowPos(
                target, NULL,
                r.left,
                r.top,
                r.right - r.left,
                r.bottom - r.top,
                SWP_NOZORDER | SWP_NOACTIVATE
            );
        }
    }
    return 0;
}

static LRESULT CALLBACK kb_proc(int code, WPARAM wparam, LPARAM lparam) {
    if (code == HC_ACTION) {
        KBDLLHOOKSTRUCT *kb = (KBDLLHOOKSTRUCT *)lparam;
        if (kb->vkCode == VK_LMENU || kb->vkCode == VK_RMENU) {
            if (wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN) {
                if (InterlockedCompareExchange(&g_enabled, 1, 1) != 0) {
                    g_alt_down = TRUE;
                }
            } else if (wparam == WM_KEYUP || wparam == WM_SYSKEYUP) {
                g_alt_down = FALSE;
                AcquireSRWLockExclusive(&g_lock);
                reset_state_locked();
                ReleaseSRWLockExclusive(&g_lock);
            }
        }
    }
    return CallNextHookEx(g_kb_hook, code, wparam, lparam);
}

static LRESULT CALLBACK mouse_proc(int code, WPARAM wparam, LPARAM lparam) {
    if (code != HC_ACTION || InterlockedCompareExchange(&g_enabled, 1, 1) == 0) {
        return CallNextHookEx(g_mouse_hook, code, wparam, lparam);
    }

    MSLLHOOKSTRUCT *ms = (MSLLHOOKSTRUCT *)lparam;

    if (wparam == WM_MOUSEMOVE) {
        AcquireSRWLockExclusive(&g_lock);
        BOOL active = (g_mode != ACTION_NONE && g_target != NULL);
        if (active) {
            g_cur_pt = ms->pt;
        }
        ReleaseSRWLockExclusive(&g_lock);

        if (active) {
            SetEvent(g_wake_event);
        }
        return CallNextHookEx(g_mouse_hook, code, wparam, lparam);
    }

    if (wparam == WM_LBUTTONUP || wparam == WM_RBUTTONUP) {
        AcquireSRWLockExclusive(&g_lock);
        BOOL was_active =
            (wparam == WM_LBUTTONUP && g_mode == ACTION_MOVE) ||
            (wparam == WM_RBUTTONUP && g_mode == ACTION_RESIZE);
        if (was_active) {
            reset_state_locked();
        }
        ReleaseSRWLockExclusive(&g_lock);

        if (was_active) return 1;
    }

    if (g_alt_down && (wparam == WM_LBUTTONDOWN || wparam == WM_RBUTTONDOWN)) {
        HWND hwnd = WindowFromPoint(ms->pt);
        if (hwnd) {
            hwnd = GetAncestor(hwnd, GA_ROOT);
        }

        HWND shell = GetShellWindow();
        if (hwnd && hwnd != shell) {
            if (wparam == WM_RBUTTONDOWN && !is_resizable(hwnd)) {
                return CallNextHookEx(g_mouse_hook, code, wparam, lparam);
            }

            if (IsZoomed(hwnd)) {
                ShowWindow(hwnd, SW_RESTORE);
            }

            RECT rect;
            GetWindowRect(hwnd, &rect);

            AcquireSRWLockExclusive(&g_lock);
            g_start_rect = rect;
            g_start_pt   = ms->pt;
            g_cur_pt     = ms->pt;
            g_target     = hwnd;

            if (wparam == WM_LBUTTONDOWN) {
                g_mode = ACTION_MOVE;
            } else {
                g_mode = ACTION_RESIZE;

                int w     = rect.right - rect.left;
                int h     = rect.bottom - rect.top;
                int rel_x = ms->pt.x - rect.left;
                int rel_y = ms->pt.y - rect.top;

                if (rel_x < w / 3)            g_edge_x = -1;
                else if (rel_x > (w * 2) / 3) g_edge_x =  1;
                else                          g_edge_x =  0;

                if (rel_y < h / 3)            g_edge_y = -1;
                else if (rel_y > (h * 2) / 3) g_edge_y =  1;
                else                          g_edge_y =  0;

                if (g_edge_x == 0 && g_edge_y == 0) {
                    g_edge_x = 1;
                    g_edge_y = 1;
                }
            }
            ReleaseSRWLockExclusive(&g_lock);

            SetForegroundWindow(hwnd);
            return 1;
        }
    }

    return CallNextHookEx(g_mouse_hook, code, wparam, lparam);
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR lpCmd, int nShow) {
    (void)hPrev;
    (void)lpCmd;
    (void)nShow;

    HANDLE single_mutex = CreateMutexW(NULL, TRUE, L"Local\\AltClick_SingleInstance");
    if (single_mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(single_mutex);
        return 0;
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    g_wm_taskbar = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc   = {0};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = tray_wnd_proc;
    wc.hInstance     = hInst;
    wc.lpszClassName = L"AltClickTrayClass";
    if (!RegisterClassExW(&wc)) return 1;

    // Top-level hidden window (not HWND_MESSAGE) so it receives TaskbarCreated broadcasts
    g_tray_hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"AltClick",
        0, 0, 0, 0, 0,
        NULL, NULL, hInst, NULL
    );
    if (!g_tray_hwnd) return 1;

    g_nid.cbSize           = sizeof(g_nid);
    g_nid.hWnd             = g_tray_hwnd;
    g_nid.uID              = ID_TRAY_ICON;
    g_nid.uFlags           = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon            = LoadIconW(hInst, MAKEINTRESOURCEW(1));
    lstrcpynW(g_nid.szTip, L"AltClick (Active)", ARRAYSIZE(g_nid.szTip));
    Shell_NotifyIconW(NIM_ADD, &g_nid);

    g_wake_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_wake_event) return 1;

    g_worker = CreateThread(NULL, 0, worker_thread, NULL, 0, NULL);
    if (!g_worker) return 1;

    g_kb_hook    = SetWindowsHookExW(WH_KEYBOARD_LL, kb_proc,    hInst, 0);
    g_mouse_hook = SetWindowsHookExW(WH_MOUSE_LL,    mouse_proc, hInst, 0);
    if (!g_kb_hook || !g_mouse_hook) return 1;

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    UnhookWindowsHookEx(g_kb_hook);
    UnhookWindowsHookEx(g_mouse_hook);

    Shell_NotifyIconW(NIM_DELETE, &g_nid);
    DestroyWindow(g_tray_hwnd);

    g_running = FALSE;
    SetEvent(g_wake_event);
    WaitForSingleObject(g_worker, 1000);
    CloseHandle(g_worker);
    CloseHandle(g_wake_event);
    if (single_mutex) CloseHandle(single_mutex);
    return 0;
}