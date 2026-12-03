/* Native overlay and mouse input. No client patching or image recognition.
 * Layout/order verified against the installed Riot 16.23 champion-select assets:
 * champion-bench-item resolves benchChampions[index].championId.
 * https://raw.communitydragon.org/16.23/plugins/rcp-fe-lol-champ-select/global/default/rcp-fe-lol-champ-select.css
 * CSS pixels are transformed using the client area's current physical bounds.
 */
#define _WIN32_WINNT 0x0A00
#define _CRT_SECURE_NO_WARNINGS
#include "bench_ui.h"
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#define UI_REFRESH_MS 80
#define UI_QUEUE_SIZE 64
#define UI_UPDATE (WM_APP + 1)
#define BENCH_SLOTS 10
#define BASE_WIDTH 1280.0
#define BASE_HEIGHT 720.0
#define FIRST_SLOT_X 351.5
#define FIRST_SLOT_Y 11.0
#define SLOT_SIZE 50.0
#define SLOT_STRIDE (528.0 / 9.0)

typedef struct {
    RECT button;
    RECT slots[BENCH_SLOTS];
} BenchLayout;

typedef struct {
    CRITICAL_SECTION lock;
    int initialized, auto_mode, target_id, startup_ok;
    HANDLE command_event, thread, ready, program_stop;
    DWORD thread_id;
    HWND button, client;
    HHOOK mouse_hook;
    BenchUiSnapshot snapshot;
    BenchUiCommand queue[UI_QUEUE_SIZE];
    int queue_first, queue_count;
#ifdef BENCH_UI_TEST
    HWND test_client;
#endif
} UiState;

static UiState ui;

static LONG rounded(double value) { return (LONG)(value >= 0 ? value + 0.5 : value - 0.5); }

static RECT scaled_rect(POINT origin, double sx, double sy,
                        double left, double top, double width, double height) {
    RECT rect;
    rect.left = origin.x + rounded(left * sx);
    rect.top = origin.y + rounded(top * sy);
    rect.right = origin.x + rounded((left + width) * sx);
    rect.bottom = origin.y + rounded((top + height) * sy);
    return rect;
}

static int calculate_layout(int width, int height, POINT origin, BenchLayout *layout) {
    double sx, sy;
    int index;
    if (width <= 0 || height <= 0) return 0;
    sx = width / BASE_WIDTH;
    sy = height / BASE_HEIGHT;
    for (index = 0; index < BENCH_SLOTS; ++index)
        layout->slots[index] = scaled_rect(origin, sx, sy, FIRST_SLOT_X + index * SLOT_STRIDE,
            FIRST_SLOT_Y, SLOT_SIZE, SLOT_SIZE);
    layout->button = scaled_rect(origin, sx, sy, FIRST_SLOT_X - 112.0, FIRST_SLOT_Y, 104.0, SLOT_SIZE);
    return 1;
}

static int slot_at_point(const BenchLayout *layout, int count, POINT point) {
    int index;
    if (count > BENCH_SLOTS) count = BENCH_SLOTS;
    for (index = 0; index < count; ++index)
        if (PtInRect(&layout->slots[index], point)) return index;
    return -1;
}

static int window_layout(HWND client, BenchLayout *layout) {
    RECT bounds;
    POINT origin = {0, 0};
    if (!client || !IsWindow(client) || !GetClientRect(client, &bounds) ||
        !ClientToScreen(client, &origin)) return 0;
    return calculate_layout(bounds.right - bounds.left, bounds.bottom - bounds.top, origin, layout);
}

static void wake_ui(void) {
    if (ui.thread_id) PostThreadMessageW(ui.thread_id, UI_UPDATE, 0, 0);
}

static void enqueue_locked(int type, int champion_id, unsigned long generation) {
    int index;
    if (ui.queue_count == UI_QUEUE_SIZE) {
        ui.queue_first = (ui.queue_first + 1) % UI_QUEUE_SIZE;
        --ui.queue_count;
    }
    index = (ui.queue_first + ui.queue_count) % UI_QUEUE_SIZE;
    ui.queue[index].type = type;
    ui.queue[index].champion_id = champion_id;
    ui.queue[index].generation = generation;
    ++ui.queue_count;
    SetEvent(ui.command_event);
}

static void toggle_auto(void) {
    EnterCriticalSection(&ui.lock);
    ui.auto_mode = !ui.auto_mode;
    ui.target_id = 0;
    enqueue_locked(BENCH_UI_TOGGLE_AUTO, 0, ui.snapshot.generation);
    LeaveCriticalSection(&ui.lock);
    if (ui.button) InvalidateRect(ui.button, NULL, FALSE);
}

#ifndef BENCH_UI_TEST
static int is_target_window(HWND window) {
    DWORD process_id = 0;
    HANDLE process;
    wchar_t path[2048], *name;
    DWORD length = (DWORD)(sizeof(path) / sizeof(path[0]));
    if (!window || !IsWindow(window)) return 0;
    GetWindowThreadProcessId(window, &process_id);
    process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id);
    if (!process) return 0;
    if (!QueryFullProcessImageNameW(process, 0, path, &length)) { CloseHandle(process); return 0; }
    CloseHandle(process);
    name = wcsrchr(path, L'\\');
    return _wcsicmp(name ? name + 1 : path, L"LeagueClientUx.exe") == 0;
}

static BOOL CALLBACK find_client_window(HWND window, LPARAM parameter) {
    HWND *result = (HWND *)parameter;
    wchar_t title[128];
    if (!IsWindowVisible(window) || GetWindow(window, GW_OWNER)) return TRUE;
    GetWindowTextW(window, title, (int)(sizeof(title) / sizeof(title[0])));
    if (_wcsicmp(title, L"League of Legends") == 0 && is_target_window(window)) {
        *result = window;
        return FALSE;
    }
    return TRUE;
}
#endif

static HWND current_client(void) {
    HWND client;
#ifdef BENCH_UI_TEST
    EnterCriticalSection(&ui.lock);
    client = ui.test_client;
    LeaveCriticalSection(&ui.lock);
    return client && IsWindow(client) ? client : NULL;
#else
    client = ui.client;
    if (client && IsWindow(client) && is_target_window(client)) return client;
    client = NULL;
    EnumWindows(find_client_window, (LPARAM)&client);
    return client;
#endif
}

static void click_at(POINT point) {
    BenchUiSnapshot snapshot;
    BenchLayout layout;
    HWND client, hit;
    int auto_mode, index;
    EnterCriticalSection(&ui.lock);
    snapshot = ui.snapshot;
    auto_mode = ui.auto_mode;
    client = ui.client;
    LeaveCriticalSection(&ui.lock);
    if (auto_mode || !snapshot.active || !snapshot.bench_enabled ||
        !client || IsIconic(client) || !IsWindowVisible(client)) return;
    hit = GetAncestor(WindowFromPoint(point), GA_ROOT);
    /* A low-level mouse hook runs before Windows activates the clicked window. */
    if (hit != client || !window_layout(client, &layout)) return;
    index = slot_at_point(&layout, snapshot.count, point);
    if (index < 0 || snapshot.champion_ids[index] <= 0) return;
    EnterCriticalSection(&ui.lock);
    /* Reject a stale hit test after a simultaneous mode/session change. */
    if (!ui.auto_mode && ui.snapshot.active && ui.snapshot.generation == snapshot.generation &&
        index < ui.snapshot.count && ui.snapshot.champion_ids[index] == snapshot.champion_ids[index]) {
        enqueue_locked(BENCH_UI_MANUAL_CLICK, snapshot.champion_ids[index], snapshot.generation);
    }
    LeaveCriticalSection(&ui.lock);
}

static LRESULT CALLBACK mouse_callback(int code, WPARAM message, LPARAM parameter) {
    if (code == HC_ACTION && message == WM_LBUTTONDOWN) {
        const MSLLHOOKSTRUCT *mouse = (const MSLLHOOKSTRUCT *)parameter;
        click_at(mouse->pt);
    }
    return CallNextHookEx(ui.mouse_hook, code, message, parameter);
}

static void refresh_overlay(void) {
    BenchUiSnapshot snapshot;
    BenchLayout layout = {0};
    HWND client = current_client(), foreground = GetForegroundWindow();
    int visible;
    EnterCriticalSection(&ui.lock);
    ui.client = client;
    snapshot = ui.snapshot;
    LeaveCriticalSection(&ui.lock);
    visible = snapshot.active && snapshot.bench_enabled && client &&
        IsWindowVisible(client) && !IsIconic(client) &&
        (foreground == client || foreground == ui.button) && window_layout(client, &layout);
    if (!visible) { ShowWindow(ui.button, SW_HIDE); return; }
    SetWindowLongPtrW(ui.button, GWLP_HWNDPARENT, (LONG_PTR)client);
    SetWindowPos(ui.button, HWND_TOPMOST, layout.button.left, layout.button.top,
        layout.button.right - layout.button.left, layout.button.bottom - layout.button.top,
        SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(ui.button, NULL, FALSE);
}

static void paint_button(HWND window) {
    PAINTSTRUCT paint;
    HDC dc = BeginPaint(window, &paint);
    RECT rect, primary, secondary;
    HBRUSH background, border;
    HFONT title_font, detail_font;
    HGDIOBJ previous;
    wchar_t label[80];
    int auto_mode, target_id, height;
    EnterCriticalSection(&ui.lock);
    auto_mode = ui.auto_mode;
    target_id = ui.target_id;
    LeaveCriticalSection(&ui.lock);
    GetClientRect(window, &rect);
    height = rect.bottom - rect.top;
    background = CreateSolidBrush(RGB(18, 28, 36));
    border = CreateSolidBrush(auto_mode ? RGB(0, 195, 170) : RGB(222, 162, 75));
    FillRect(dc, &rect, background);
    FrameRect(dc, &rect, border);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, auto_mode ? RGB(92, 247, 218) : RGB(255, 211, 147));
    title_font = CreateFontW(-(height * 28 / 100), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH, L"Segoe UI");
    detail_font = CreateFontW(-(height * 21 / 100), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH, L"Segoe UI");
    previous = SelectObject(dc, title_font);
    primary = rect;
    primary.top += height / 10;
    primary.bottom = height * 60 / 100;
    DrawTextW(dc, auto_mode ? L"AUTO ON" : L"AUTO OFF", -1, &primary,
        DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(dc, detail_font);
    secondary = rect;
    secondary.top = height * 57 / 100;
    secondary.bottom -= height / 10;
    if (target_id) swprintf(label, sizeof(label) / sizeof(label[0]), L"#%d queued", target_id);
    else wcscpy(label, auto_mode ? L"Priority list" : L"Click a champion");
    DrawTextW(dc, label, -1, &secondary, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(dc, previous);
    DeleteObject(title_font);
    DeleteObject(detail_font);
    DeleteObject(background);
    DeleteObject(border);
    EndPaint(window, &paint);
}

static LRESULT CALLBACK button_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: paint_button(window); return 0;
    case WM_LBUTTONUP: toggle_auto(); return 0;
    case WM_TIMER: refresh_overlay(); return 0;
    case WM_DPICHANGED: refresh_overlay(); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    default: return DefWindowProcW(window, message, wparam, lparam);
    }
}

static DWORD WINAPI ui_thread(void *unused) {
    WNDCLASSW window_class;
    MSG message;
    HINSTANCE instance = GetModuleHandleW(NULL);
    (void)unused;
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    memset(&window_class, 0, sizeof(window_class));
    window_class.lpfnWndProc = button_proc;
    window_class.hInstance = instance;
    window_class.hCursor = LoadCursorW(NULL, IDC_HAND);
    window_class.lpszClassName = L"LCU_AUTO_MODE_SWITCH";
    if (!RegisterClassW(&window_class) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        SetEvent(ui.ready);
        return 1;
    }
    ui.button = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
        window_class.lpszClassName, L"LCU AUTO ON/OFF", WS_POPUP, 0, 0, 104, 50,
        NULL, NULL, instance, NULL);
    if (ui.button) ui.mouse_hook = SetWindowsHookExW(WH_MOUSE_LL, mouse_callback, instance, 0);
    ui.startup_ok = ui.button && ui.mouse_hook;
    if (ui.startup_ok) SetTimer(ui.button, 1, UI_REFRESH_MS, NULL);
    SetEvent(ui.ready);
    if (ui.startup_ok) {
        while (GetMessageW(&message, NULL, 0, 0) > 0) {
            if (WaitForSingleObject(ui.program_stop, 0) == WAIT_OBJECT_0) break;
            if (message.message == UI_UPDATE) refresh_overlay();
            else { TranslateMessage(&message); DispatchMessageW(&message); }
        }
    }
    if (ui.mouse_hook) UnhookWindowsHookEx(ui.mouse_hook);
    if (ui.button && IsWindow(ui.button)) { KillTimer(ui.button, 1); DestroyWindow(ui.button); }
    ui.mouse_hook = NULL;
    ui.button = NULL;
    UnregisterClassW(window_class.lpszClassName, instance);
    return 0;
}

int bench_ui_start(HANDLE stop_event, int auto_mode, int headless) {
    memset(&ui, 0, sizeof(ui));
    InitializeCriticalSection(&ui.lock);
    ui.initialized = 1;
    ui.auto_mode = !!auto_mode;
    ui.program_stop = stop_event;
    ui.command_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ui.command_event) { bench_ui_stop(); return 0; }
    if (headless) return 1;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    ui.ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (ui.ready) ui.thread = CreateThread(NULL, 0, ui_thread, NULL, 0, &ui.thread_id);
    if (!ui.thread || WaitForSingleObject(ui.ready, 5000) != WAIT_OBJECT_0 || !ui.startup_ok) {
        bench_ui_stop();
        return 0;
    }
    return 1;
}

HANDLE bench_ui_command_event(void) { return ui.command_event; }

int bench_ui_pop_command(BenchUiCommand *command) {
    int result = 0;
    if (!ui.initialized) return 0;
    EnterCriticalSection(&ui.lock);
    if (ui.queue_count) {
        *command = ui.queue[ui.queue_first];
        ui.queue_first = (ui.queue_first + 1) % UI_QUEUE_SIZE;
        --ui.queue_count;
        result = 1;
    } else ResetEvent(ui.command_event);
    LeaveCriticalSection(&ui.lock);
    return result;
}

void bench_ui_publish(const BenchUiSnapshot *snapshot) {
    if (!ui.initialized) return;
    EnterCriticalSection(&ui.lock);
    if (ui.snapshot.generation != snapshot->generation || !snapshot->active) ui.target_id = 0;
    ui.snapshot = *snapshot;
    if (ui.snapshot.count < 0) ui.snapshot.count = 0;
    if (ui.snapshot.count > BENCH_UI_MAX_CHAMPIONS) ui.snapshot.count = BENCH_UI_MAX_CHAMPIONS;
    LeaveCriticalSection(&ui.lock);
    wake_ui();
}

void bench_ui_set_mode(int auto_mode) {
    if (!ui.initialized) return;
    EnterCriticalSection(&ui.lock);
    ui.auto_mode = !!auto_mode;
    LeaveCriticalSection(&ui.lock);
    wake_ui();
}

void bench_ui_set_target(int champion_id) {
    if (!ui.initialized) return;
    EnterCriticalSection(&ui.lock);
    ui.target_id = champion_id;
    LeaveCriticalSection(&ui.lock);
    wake_ui();
}

void bench_ui_stop(void) {
    if (!ui.initialized) return;
    if (ui.thread) {
        PostThreadMessageW(ui.thread_id, WM_QUIT, 0, 0);
        WaitForSingleObject(ui.thread, INFINITE);
        CloseHandle(ui.thread);
    }
    if (ui.command_event) CloseHandle(ui.command_event);
    if (ui.ready) CloseHandle(ui.ready);
    DeleteCriticalSection(&ui.lock);
    memset(&ui, 0, sizeof(ui));
}

int bench_ui_self_test(void) {
    static const int sizes[][2] = {{854,480},{1024,576},{1280,720},{1366,768},
        {1600,900},{1920,1080},{2560,1440},{3440,1440},{3840,2160},{5120,2880}};
    static const POINT origins[] = {{0,0},{-1920,80},{2560,-720}};
    int size_index, origin_index, index, checks = 0, failures = 0;
    for (size_index = 0; size_index < (int)(sizeof(sizes) / sizeof(sizes[0])); ++size_index) {
        for (origin_index = 0; origin_index < (int)(sizeof(origins) / sizeof(origins[0])); ++origin_index) {
            BenchLayout layout;
            calculate_layout(sizes[size_index][0], sizes[size_index][1], origins[origin_index], &layout);
            for (index = 0; index < BENCH_SLOTS; ++index) {
                POINT center = {(layout.slots[index].left + layout.slots[index].right) / 2,
                    (layout.slots[index].top + layout.slots[index].bottom) / 2};
                ++checks;
                if (slot_at_point(&layout, BENCH_SLOTS, center) != index) ++failures;
                ++checks;
                if (slot_at_point(&layout, index, center) != -1) ++failures;
            }
            {
                POINT button_center = {(layout.button.left + layout.button.right) / 2,
                    (layout.button.top + layout.button.bottom) / 2};
                ++checks;
                if (slot_at_point(&layout, BENCH_SLOTS, button_center) != -1) ++failures;
                ++checks;
                if (layout.button.right >= layout.slots[0].left) ++failures;
            }
        }
    }
    printf("UI layout: %d/%d passed (window sizes and multi-monitor origins).\n", checks - failures, checks);
    return failures ? 1 : 0;
}

#ifdef BENCH_UI_TEST
void bench_ui_test_window(HWND client_window) {
    EnterCriticalSection(&ui.lock);
    ui.test_client = client_window;
    LeaveCriticalSection(&ui.lock);
    wake_ui();
}

#endif
