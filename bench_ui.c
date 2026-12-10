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
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define UI_REFRESH_MS 80
#define UI_INITIAL_QUEUE_SIZE 64
#define UI_UPDATE (WM_APP + 1)
#define BENCH_SLOTS 10
#define BASE_WIDTH 1280.0
#define BASE_HEIGHT 720.0
#define FIRST_SLOT_X 351.5
#define FIRST_SLOT_Y 11.0
#define SLOT_SIZE 50.0
#define SLOT_STRIDE (528.0 / 9.0)
#define PANEL_WIDTH 104.0
#define PANEL_HEIGHT 88.0

typedef struct {
    RECT button;
    RECT slots[BENCH_SLOTS];
} BenchLayout;

typedef struct {
    RECT automatic, control, status, detail;
} PanelLayout;

typedef struct {
    CRITICAL_SECTION lock;
    int initialized, auto_mode, target_id, startup_ok;
    int control_active, control_final_id, control_count, control_finishing;
    int input_error, pressed_action, swallow_left_up, panel_dirty;
    int overlay_visible, tooltip_visible, tooltip_active, tracking_leave;
    int tooltip_panel_width, tooltip_panel_height, tooltip_work_width, tooltip_padding;
    SIZE tooltip_size;
    volatile LONG update_pending;
    HANDLE command_event, thread, ready, program_stop;
    DWORD thread_id, client_process_id;
    HWND button, tooltip, client, panel_owner;
    RECT panel_bounds, tooltip_bounds;
    HFONT title_font, detail_font, help_font;
    int title_height, detail_height, help_height;
    HHOOK mouse_hook;
    BenchUiSnapshot snapshot;
    BenchUiCommand *queue;
    size_t queue_first, queue_count, queue_capacity;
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
    layout->button = scaled_rect(origin, sx, sy, FIRST_SLOT_X - 112.0, FIRST_SLOT_Y,
        PANEL_WIDTH, PANEL_HEIGHT);
    return 1;
}

static void calculate_panel(const RECT *bounds, PanelLayout *layout) {
    POINT origin = {bounds->left, bounds->top};
    double sx = (bounds->right - bounds->left) / PANEL_WIDTH;
    double sy = (bounds->bottom - bounds->top) / PANEL_HEIGHT;
    layout->automatic = scaled_rect(origin, sx, sy, 4, 3, 96, 25);
    layout->control = scaled_rect(origin, sx, sy, 4, 31, 96, 25);
    layout->status = scaled_rect(origin, sx, sy, 3, 57, 98, 13);
    layout->detail = scaled_rect(origin, sx, sy, 3, 71, 98, 13);
}

static int panel_action_at(const RECT *bounds, POINT point, int control_active) {
    PanelLayout layout;
    calculate_panel(bounds, &layout);
    if (!control_active && PtInRect(&layout.automatic, point)) return BENCH_UI_TOGGLE_AUTO;
    if (PtInRect(&layout.control, point))
        return control_active ? BENCH_UI_CONTROL_STOP : BENCH_UI_CONTROL_START;
    return 0;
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
    if (ui.thread_id && !InterlockedExchange(&ui.update_pending, 1) &&
        !PostThreadMessageW(ui.thread_id, UI_UPDATE, 0, 0))
        InterlockedExchange(&ui.update_pending, 0);
}

static int enqueue_locked(int type, int champion_id, unsigned long generation) {
    size_t index;
    if (ui.queue_count == ui.queue_capacity) {
        size_t capacity = ui.queue_capacity ? ui.queue_capacity * 2 : UI_INITIAL_QUEUE_SIZE;
        BenchUiCommand *queue;
        if (capacity < ui.queue_capacity || capacity > SIZE_MAX / sizeof(*queue)) queue = NULL;
        else queue = (BenchUiCommand *)malloc(capacity * sizeof(*queue));
        if (!queue) {
            ui.input_error = 1;
            ui.panel_dirty = 1;
            wake_ui();
            MessageBeep(MB_ICONERROR);
            return 0;
        }
        for (index = 0; index < ui.queue_count; ++index)
            queue[index] = ui.queue[(ui.queue_first + index) % ui.queue_capacity];
        free(ui.queue);
        ui.queue = queue;
        ui.queue_first = 0;
        ui.queue_capacity = capacity;
    }
    index = (ui.queue_first + ui.queue_count) % ui.queue_capacity;
    ui.queue[index].type = type;
    ui.queue[index].champion_id = champion_id;
    ui.queue[index].generation = generation;
    ++ui.queue_count;
    if (ui.input_error) {
        ui.input_error = 0;
        ui.panel_dirty = 1;
        wake_ui();
    }
    SetEvent(ui.command_event);
    return 1;
}

static void panel_action(int action) {
    EnterCriticalSection(&ui.lock);
    if ((action == BENCH_UI_TOGGLE_AUTO && !ui.control_active) ||
        (action == BENCH_UI_CONTROL_START && !ui.control_active) ||
        (action == BENCH_UI_CONTROL_STOP && ui.control_active))
        enqueue_locked(action, 0, ui.snapshot.generation);
    LeaveCriticalSection(&ui.lock);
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
    DWORD process_id = 0;
    client = ui.client;
    if (client && IsWindow(client)) {
        GetWindowThreadProcessId(client, &process_id);
        if (process_id && process_id == ui.client_process_id) return client;
    }
    client = NULL;
    EnumWindows(find_client_window, (LPARAM)&client);
    ui.client_process_id = 0;
    if (client) GetWindowThreadProcessId(client, &ui.client_process_id);
    return client;
#endif
}

static int bench_click_command(int control_active, int auto_mode, int shift_down) {
    if (control_active) return shift_down ? BENCH_UI_CONTROL_SET_FINAL : BENCH_UI_CONTROL_ADD;
    return auto_mode ? 0 : BENCH_UI_MANUAL_CLICK;
}

static int click_at(POINT point, int shift_down) {
    BenchUiSnapshot snapshot;
    BenchLayout layout;
    HWND client, hit;
    int auto_mode, control_active, index, command;
    EnterCriticalSection(&ui.lock);
    snapshot = ui.snapshot;
    auto_mode = ui.auto_mode;
    control_active = ui.control_active;
    client = ui.client;
    LeaveCriticalSection(&ui.lock);
    command = bench_click_command(control_active, auto_mode, shift_down);
    if (!command || !snapshot.active || !snapshot.bench_enabled ||
        !client || IsIconic(client) || !IsWindowVisible(client)) return 0;
    hit = GetAncestor(WindowFromPoint(point), GA_ROOT);
    /* A low-level mouse hook runs before Windows activates the clicked window. */
    if (hit != client || !window_layout(client, &layout)) return 0;
    index = slot_at_point(&layout, snapshot.count, point);
    if (index < 0 || snapshot.champion_ids[index] <= 0) return 0;
    EnterCriticalSection(&ui.lock);
    /* Reject a stale hit test after a simultaneous mode/session change. */
    if (bench_click_command(ui.control_active, ui.auto_mode, shift_down) == command &&
        ui.snapshot.active && ui.snapshot.bench_enabled && ui.snapshot.generation == snapshot.generation &&
        index < ui.snapshot.count && ui.snapshot.champion_ids[index] == snapshot.champion_ids[index]) {
        enqueue_locked(command, snapshot.champion_ids[index], snapshot.generation);
    }
    LeaveCriticalSection(&ui.lock);
    /* Registration must never turn into a native swap, even if enqueue fails. */
    return command == BENCH_UI_CONTROL_ADD || command == BENCH_UI_CONTROL_SET_FINAL;
}

static int consume_mouse_event(WPARAM message, int registration, int *consume_release) {
    if (message == WM_LBUTTONDOWN && registration) {
        *consume_release = 1;
        return 1;
    }
    if (message == WM_LBUTTONUP && *consume_release) {
        *consume_release = 0;
        return 1;
    }
    return 0;
}

static LRESULT CALLBACK mouse_callback(int code, WPARAM message, LPARAM parameter) {
    if (code == HC_ACTION) {
        int registration = 0;
        if (message == WM_LBUTTONDOWN) {
            const MSLLHOOKSTRUCT *mouse = (const MSLLHOOKSTRUCT *)parameter;
            registration = click_at(mouse->pt, (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);
        }
        if (consume_mouse_event(message, registration, &ui.swallow_left_up)) return 1;
    }
    return CallNextHookEx(ui.mouse_hook, code, message, parameter);
}

static void refresh_tooltip(void);

static void hide_tooltip(void) {
    if (ui.tooltip_visible) {
        ShowWindow(ui.tooltip, SW_HIDE);
        ui.tooltip_visible = 0;
    }
}

static void refresh_overlay(void) {
    BenchUiSnapshot snapshot;
    BenchLayout layout = {0};
    HWND client = current_client(), foreground = GetForegroundWindow();
    int visible, dirty, moved, resized;
    EnterCriticalSection(&ui.lock);
    ui.client = client;
    snapshot = ui.snapshot;
    dirty = ui.panel_dirty;
    LeaveCriticalSection(&ui.lock);
    visible = snapshot.active && snapshot.bench_enabled && client &&
        IsWindowVisible(client) && !IsIconic(client) &&
        (foreground == client || foreground == ui.button) && window_layout(client, &layout);
    if (!visible) {
        hide_tooltip();
        if (ui.overlay_visible) ShowWindow(ui.button, SW_HIDE);
        ui.overlay_visible = 0;
        return;
    }
    if (ui.panel_owner != client) {
        SetWindowLongPtrW(ui.button, GWLP_HWNDPARENT, (LONG_PTR)client);
        ui.panel_owner = client;
    }
    moved = !EqualRect(&ui.panel_bounds, &layout.button);
    resized = ui.panel_bounds.right - ui.panel_bounds.left != layout.button.right - layout.button.left ||
        ui.panel_bounds.bottom - ui.panel_bounds.top != layout.button.bottom - layout.button.top;
    if (!ui.overlay_visible || moved) {
        SetWindowPos(ui.button, HWND_TOPMOST, layout.button.left, layout.button.top,
            layout.button.right - layout.button.left, layout.button.bottom - layout.button.top,
            SWP_NOACTIVATE | SWP_SHOWWINDOW);
        ui.panel_bounds = layout.button;
    }
    if (dirty || resized || !ui.overlay_visible) {
        EnterCriticalSection(&ui.lock);
        ui.panel_dirty = 0;
        LeaveCriticalSection(&ui.lock);
        InvalidateRect(ui.button, NULL, FALSE);
    }
    ui.overlay_visible = 1;
    refresh_tooltip();
}

static HFONT make_font(int height, int weight) {
    return CreateFontW(-height, 0, 0, 0, weight, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH, L"Segoe UI");
}

static void ensure_font(HFONT *font, int *old_height, int height, int weight) {
    if (!*font || *old_height != height) {
        HFONT replacement = make_font(height, weight);
        if (replacement) {
            if (*font) DeleteObject(*font);
            *font = replacement;
            *old_height = height;
        }
    }
}

static void ensure_fonts(int panel_height) {
    int title = panel_height * 12 / (int)PANEL_HEIGHT;
    int detail = panel_height * 9 / (int)PANEL_HEIGHT;
    if (title < 8) title = 8;
    if (detail < 8) detail = 8;
    ensure_font(&ui.title_font, &ui.title_height, title, FW_BOLD);
    ensure_font(&ui.detail_font, &ui.detail_height, detail, FW_NORMAL);
    ensure_font(&ui.help_font, &ui.help_height, title < 11 ? 11 : title, FW_NORMAL);
}

static const wchar_t *control_help(int active) {
    return active ? L"일반 클릭: 통제 목록에 추가\nShift+클릭: 최종 챔피언 지정\n최종 챔피언은 통제 목록에도 포함\nOFF: 목록과 최종 챔피언 삭제" :
        L"ON: 현재 챔피언을 최종 대상으로 시작\n통제 중 일반 클릭: 목록에 추가\nShift+클릭: 최종 챔피언 지정\n최종 챔피언은 통제 목록에도 포함\nOFF: 목록과 최종 챔피언 삭제";
}

static int control_hover_at(const RECT *bounds, POINT point) {
    PanelLayout panel;
    calculate_panel(bounds, &panel);
    return PtInRect(&panel.control, point);
}

static RECT place_tooltip(const RECT *panel, const RECT *work, SIZE size, int gap) {
    RECT result;
    LONG width = size.cx < work->right - work->left ? size.cx : work->right - work->left;
    LONG height = size.cy < work->bottom - work->top ? size.cy : work->bottom - work->top;
    result.left = panel->left;
    if (result.left + width > work->right) result.left = work->right - width;
    if (result.left < work->left) result.left = work->left;
    result.top = panel->bottom + gap;
    if (result.top + height > work->bottom) result.top = panel->top - height - gap;
    if (result.top < work->top) result.top = work->top;
    result.right = result.left + width;
    result.bottom = result.top + height;
    return result;
}

static void fill_color(HDC dc, const RECT *rect, COLORREF color, int frame) {
    HBRUSH brush = (HBRUSH)GetStockObject(DC_BRUSH);
    SetDCBrushColor(dc, color);
    if (frame) FrameRect(dc, rect, brush);
    else FillRect(dc, rect, brush);
}

static void draw_control(HDC dc, const RECT *rect, const wchar_t *text,
                         int enabled, int selected, int pressed) {
    RECT text_rect = *rect;
    fill_color(dc, rect, pressed ? RGB(43, 57, 65) :
        enabled ? RGB(27, 39, 47) : RGB(20, 28, 34), 0);
    fill_color(dc, rect, !enabled ? RGB(57, 65, 70) :
        selected ? RGB(0, 195, 170) : RGB(178, 137, 71), 1);
    SetTextColor(dc, !enabled ? RGB(98, 106, 111) :
        selected ? RGB(92, 247, 218) : RGB(255, 211, 147));
    DrawTextW(dc, text, -1, &text_rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

static void draw_panel(HDC dc, const RECT *rect) {
    PanelLayout layout;
    HGDIOBJ previous;
    wchar_t status[80], detail[80];
    int auto_mode, target_id, control_active, final_id, count, finishing, input_error;
    int height = rect->bottom - rect->top;
    EnterCriticalSection(&ui.lock);
    auto_mode = ui.auto_mode;
    target_id = ui.target_id;
    control_active = ui.control_active;
    final_id = ui.control_final_id;
    count = ui.control_count;
    finishing = ui.control_finishing;
    input_error = ui.input_error;
    LeaveCriticalSection(&ui.lock);
    ensure_fonts(height);
    calculate_panel(rect, &layout);
    fill_color(dc, rect, RGB(18, 28, 36), 0);
    fill_color(dc, rect, RGB(108, 91, 62), 1);
    SetBkMode(dc, TRANSPARENT);
    previous = SelectObject(dc, ui.title_font ? ui.title_font : GetStockObject(DEFAULT_GUI_FONT));
    draw_control(dc, &layout.automatic, auto_mode ? L"AUTO ON" : L"AUTO OFF",
        !control_active, auto_mode, ui.pressed_action == BENCH_UI_TOGGLE_AUTO);
    draw_control(dc, &layout.control, control_active ? L"통제 ON" : L"통제 OFF", 1, control_active,
        ui.pressed_action == (control_active ? BENCH_UI_CONTROL_STOP : BENCH_UI_CONTROL_START));
    SelectObject(dc, ui.detail_font ? ui.detail_font : GetStockObject(DEFAULT_GUI_FONT));
    if (control_active) {
        swprintf(status, sizeof(status) / sizeof(status[0]),
            finishing ? L"복귀 #%d" : L"최종 #%d", final_id);
        swprintf(detail, sizeof(detail) / sizeof(detail[0]), L"목록 %d", count);
    } else {
        if (target_id) swprintf(status, sizeof(status) / sizeof(status[0]), L"#%d 예약", target_id);
        else wcscpy(status, auto_mode ? L"자동 선택" : L"수동 대기");
        wcscpy(detail, L"통제 대기");
    }
    if (input_error) wcscpy(detail, L"입력 메모리 오류");
    SetTextColor(dc, RGB(216, 211, 194));
    DrawTextW(dc, status, -1, &layout.status, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    SetTextColor(dc, input_error ? RGB(255, 130, 130) : RGB(160, 170, 175));
    DrawTextW(dc, detail, -1, &layout.detail, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    SelectObject(dc, previous);
}

static void draw_tooltip(HDC dc, const RECT *rect) {
    HGDIOBJ previous;
    RECT text = *rect;
    int active, padding = ui.tooltip_padding ? ui.tooltip_padding : 8;
    EnterCriticalSection(&ui.lock);
    active = ui.control_active;
    LeaveCriticalSection(&ui.lock);
    fill_color(dc, rect, RGB(18, 28, 36), 0);
    fill_color(dc, rect, RGB(108, 91, 62), 1);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(216, 211, 194));
    previous = SelectObject(dc, ui.help_font ? ui.help_font : GetStockObject(DEFAULT_GUI_FONT));
    InflateRect(&text, -padding, -padding);
    DrawTextW(dc, control_help(active), -1, &text, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
    SelectObject(dc, previous);
}

static void refresh_tooltip(void) {
    POINT cursor;
    MONITORINFO monitor;
    RECT text, bounds;
    HDC dc;
    HGDIOBJ previous;
    int active, width, height, changed, padding, max_width;
    if (!ui.tooltip || !ui.overlay_visible || !GetCursorPos(&cursor) ||
        !control_hover_at(&ui.panel_bounds, cursor) ||
        GetAncestor(WindowFromPoint(cursor), GA_ROOT) != ui.button) {
        hide_tooltip();
        return;
    }
    memset(&monitor, 0, sizeof(monitor));
    monitor.cbSize = sizeof(monitor);
    if (!GetMonitorInfoW(MonitorFromRect(&ui.panel_bounds, MONITOR_DEFAULTTONEAREST), &monitor)) {
        hide_tooltip();
        return;
    }
    EnterCriticalSection(&ui.lock);
    active = ui.control_active;
    LeaveCriticalSection(&ui.lock);
    width = ui.panel_bounds.right - ui.panel_bounds.left;
    height = ui.panel_bounds.bottom - ui.panel_bounds.top;
    changed = !ui.tooltip_size.cx || ui.tooltip_active != active ||
        ui.tooltip_panel_width != width || ui.tooltip_panel_height != height ||
        ui.tooltip_work_width != monitor.rcWork.right - monitor.rcWork.left;
    if (changed) {
        ensure_fonts(height);
        padding = ui.help_height * 2 / 3;
        if (padding < 6) padding = 6;
        max_width = rounded(320.0 * width / PANEL_WIDTH);
        if (max_width > monitor.rcWork.right - monitor.rcWork.left - 2 * padding)
            max_width = monitor.rcWork.right - monitor.rcWork.left - 2 * padding;
        if (max_width < 1) { hide_tooltip(); return; }
        SetRect(&text, 0, 0, max_width, 0);
        dc = GetDC(ui.tooltip);
        if (!dc) { hide_tooltip(); return; }
        previous = SelectObject(dc, ui.help_font ? ui.help_font : GetStockObject(DEFAULT_GUI_FONT));
        DrawTextW(dc, control_help(active), -1, &text, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, previous);
        ReleaseDC(ui.tooltip, dc);
        ui.tooltip_size.cx = text.right + 2 * padding;
        ui.tooltip_size.cy = text.bottom + 2 * padding;
        ui.tooltip_padding = padding;
        ui.tooltip_active = active;
        ui.tooltip_panel_width = width;
        ui.tooltip_panel_height = height;
        ui.tooltip_work_width = monitor.rcWork.right - monitor.rcWork.left;
    }
    bounds = place_tooltip(&ui.panel_bounds, &monitor.rcWork, ui.tooltip_size,
        ui.tooltip_padding / 2);
    if (!ui.tooltip_visible || !EqualRect(&bounds, &ui.tooltip_bounds)) {
        SetWindowPos(ui.tooltip, HWND_TOPMOST, bounds.left, bounds.top,
            bounds.right - bounds.left, bounds.bottom - bounds.top,
            SWP_NOACTIVATE | SWP_SHOWWINDOW);
        ui.tooltip_bounds = bounds;
    }
    if (!ui.tooltip_visible || changed) InvalidateRect(ui.tooltip, NULL, FALSE);
    ui.tooltip_visible = 1;
}

static LRESULT CALLBACK tooltip_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_NCHITTEST: return HTTRANSPARENT;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT paint;
        RECT rect;
        HDC dc = BeginPaint(window, &paint);
        GetClientRect(window, &rect);
        draw_tooltip(dc, &rect);
        EndPaint(window, &paint);
        return 0;
    }
    default: return DefWindowProcW(window, message, wparam, lparam);
    }
}

static void paint_button(HWND window) {
    PAINTSTRUCT paint;
    HDC dc = BeginPaint(window, &paint);
    RECT rect;
    GetClientRect(window, &rect);
    draw_panel(dc, &rect);
    EndPaint(window, &paint);
}

static int window_action_at(HWND window, LPARAM parameter) {
    RECT bounds;
    POINT point = {(short)LOWORD(parameter), (short)HIWORD(parameter)};
    int control_active;
    GetClientRect(window, &bounds);
    EnterCriticalSection(&ui.lock);
    control_active = ui.control_active;
    LeaveCriticalSection(&ui.lock);
    return panel_action_at(&bounds, point, control_active);
}

static void set_pressed_action(HWND window, int action) {
    if (ui.pressed_action != action) {
        ui.pressed_action = action;
        InvalidateRect(window, NULL, FALSE);
    }
}

static LRESULT CALLBACK button_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: paint_button(window); return 0;
    case WM_MOUSEMOVE:
        if (!ui.tracking_leave) {
            TRACKMOUSEEVENT tracking = {sizeof(tracking), TME_LEAVE, window, 0};
            ui.tracking_leave = TrackMouseEvent(&tracking);
        }
        refresh_tooltip();
        return 0;
    case WM_MOUSELEAVE:
        ui.tracking_leave = 0;
        hide_tooltip();
        return 0;
    case WM_LBUTTONDOWN:
        set_pressed_action(window, window_action_at(window, lparam));
        if (ui.pressed_action) SetCapture(window);
        return 0;
    case WM_LBUTTONUP: {
        int action = window_action_at(window, lparam);
        int pressed = ui.pressed_action;
        set_pressed_action(window, 0);
        if (GetCapture() == window) ReleaseCapture();
        if (action && action == pressed) panel_action(action);
        return 0;
    }
    case WM_CANCELMODE:
        if (GetCapture() == window) ReleaseCapture();
        set_pressed_action(window, 0);
        return 0;
    case WM_CAPTURECHANGED:
        set_pressed_action(window, 0);
        return 0;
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
        window_class.lpszClassName, L"LCU AUTO / CONTROL", WS_POPUP, 0, 0, 104, 88,
        NULL, NULL, instance, NULL);
    window_class.lpfnWndProc = tooltip_proc;
    window_class.hCursor = LoadCursorW(NULL, IDC_ARROW);
    window_class.lpszClassName = L"LCU_CONTROL_HINT";
    if (RegisterClassW(&window_class) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS)
        ui.tooltip = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST |
            WS_EX_LAYERED | WS_EX_TRANSPARENT,
            window_class.lpszClassName, L"LCU control help", WS_POPUP, 0, 0, 0, 0,
            ui.button, NULL, instance, NULL);
    if (ui.tooltip && !SetLayeredWindowAttributes(ui.tooltip, 0, 255, LWA_ALPHA)) {
        DestroyWindow(ui.tooltip);
        ui.tooltip = NULL;
    }
    if (ui.button && ui.tooltip) ui.mouse_hook = SetWindowsHookExW(WH_MOUSE_LL, mouse_callback, instance, 0);
    ui.startup_ok = ui.button && ui.tooltip && ui.mouse_hook;
    if (ui.startup_ok) SetTimer(ui.button, 1, UI_REFRESH_MS, NULL);
    SetEvent(ui.ready);
    if (ui.startup_ok) {
        while (GetMessageW(&message, NULL, 0, 0) > 0) {
            if (WaitForSingleObject(ui.program_stop, 0) == WAIT_OBJECT_0) break;
            if (message.message == UI_UPDATE) {
                InterlockedExchange(&ui.update_pending, 0);
                refresh_overlay();
            }
            else { TranslateMessage(&message); DispatchMessageW(&message); }
        }
    }
    if (ui.mouse_hook) UnhookWindowsHookEx(ui.mouse_hook);
    if (ui.tooltip && IsWindow(ui.tooltip)) DestroyWindow(ui.tooltip);
    if (ui.button && IsWindow(ui.button)) { KillTimer(ui.button, 1); DestroyWindow(ui.button); }
    ui.mouse_hook = NULL;
    ui.button = NULL;
    ui.tooltip = NULL;
    UnregisterClassW(L"LCU_CONTROL_HINT", instance);
    UnregisterClassW(L"LCU_AUTO_MODE_SWITCH", instance);
    return 0;
}

int bench_ui_start(HANDLE stop_event, int auto_mode, int headless) {
    memset(&ui, 0, sizeof(ui));
    InitializeCriticalSection(&ui.lock);
    ui.initialized = 1;
    ui.panel_dirty = 1;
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
        ui.queue_first = (ui.queue_first + 1) % ui.queue_capacity;
        --ui.queue_count;
        result = 1;
    } else ResetEvent(ui.command_event);
    LeaveCriticalSection(&ui.lock);
    return result;
}

void bench_ui_publish(const BenchUiSnapshot *snapshot) {
    BenchUiSnapshot next = *snapshot;
    int changed;
    if (!ui.initialized) return;
    if (next.count < 0) next.count = 0;
    if (next.count > BENCH_UI_MAX_CHAMPIONS) next.count = BENCH_UI_MAX_CHAMPIONS;
    EnterCriticalSection(&ui.lock);
    changed = ui.snapshot.active != next.active || ui.snapshot.bench_enabled != next.bench_enabled;
    if ((ui.snapshot.generation != next.generation || !next.active) && ui.target_id) {
        ui.target_id = 0;
        ui.panel_dirty = 1;
        changed = 1;
    }
    ui.snapshot = next;
    LeaveCriticalSection(&ui.lock);
    if (changed) wake_ui();
}

void bench_ui_set_mode(int auto_mode) {
    int changed;
    if (!ui.initialized) return;
    EnterCriticalSection(&ui.lock);
    changed = ui.auto_mode != !!auto_mode;
    ui.auto_mode = !!auto_mode;
    if (changed) ui.panel_dirty = 1;
    LeaveCriticalSection(&ui.lock);
    if (changed) wake_ui();
}

void bench_ui_set_target(int champion_id) {
    int changed;
    if (!ui.initialized) return;
    EnterCriticalSection(&ui.lock);
    changed = ui.target_id != champion_id;
    ui.target_id = champion_id;
    if (changed) ui.panel_dirty = 1;
    LeaveCriticalSection(&ui.lock);
    if (changed) wake_ui();
}

void bench_ui_set_control(int active, int final_id, int count, int finishing) {
    int changed;
    if (!ui.initialized) return;
    active = !!active;
    final_id = active && final_id > 0 ? final_id : 0;
    count = active && count > 0 ? count : 0;
    finishing = active && finishing;
    EnterCriticalSection(&ui.lock);
    changed = ui.control_active != active || ui.control_final_id != final_id ||
        ui.control_count != count || ui.control_finishing != finishing;
    ui.control_active = active;
    ui.control_final_id = final_id;
    ui.control_count = count;
    ui.control_finishing = finishing;
    if (changed) ui.panel_dirty = 1;
    LeaveCriticalSection(&ui.lock);
    if (changed) wake_ui();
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
    if (ui.title_font) DeleteObject(ui.title_font);
    if (ui.detail_font) DeleteObject(ui.detail_font);
    if (ui.help_font) DeleteObject(ui.help_font);
    free(ui.queue);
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
            {
                PanelLayout panel;
                POINT automatic, control_left, control_right, gap;
                calculate_panel(&layout.button, &panel);
                automatic.x = (panel.automatic.left + panel.automatic.right) / 2;
                automatic.y = (panel.automatic.top + panel.automatic.bottom) / 2;
                control_left.x = panel.control.left + (panel.control.right - panel.control.left) / 4;
                control_left.y = (panel.control.top + panel.control.bottom) / 2;
                control_right.x = panel.control.right - (panel.control.right - panel.control.left) / 4;
                control_right.y = control_left.y;
                gap.x = automatic.x;
                gap.y = (panel.automatic.bottom + panel.control.top) / 2;
#define UI_CHECK(expression) do { ++checks; if (!(expression)) ++failures; } while (0)
                UI_CHECK(panel_action_at(&layout.button, automatic, 0) == BENCH_UI_TOGGLE_AUTO);
                UI_CHECK(panel_action_at(&layout.button, automatic, 1) == 0);
                UI_CHECK(panel_action_at(&layout.button, control_left, 0) == BENCH_UI_CONTROL_START);
                UI_CHECK(panel_action_at(&layout.button, control_left, 1) == BENCH_UI_CONTROL_STOP);
                UI_CHECK(panel_action_at(&layout.button, control_right, 0) == BENCH_UI_CONTROL_START);
                UI_CHECK(panel_action_at(&layout.button, control_right, 1) == BENCH_UI_CONTROL_STOP);
                UI_CHECK(panel_action_at(&layout.button, gap, 0) == 0);
                UI_CHECK(panel_action_at(&layout.button, gap, 1) == 0);
                UI_CHECK(control_hover_at(&layout.button, control_left));
                UI_CHECK(!control_hover_at(&layout.button, automatic));
                UI_CHECK(!control_hover_at(&layout.button, gap));
            }
        }
    }
    for (index = 0; index < 8; ++index) {
        int control_active = (index >> 2) & 1;
        int auto_mode = (index >> 1) & 1;
        int shift_down = index & 1;
        int expected = control_active ? (shift_down ? BENCH_UI_CONTROL_SET_FINAL : BENCH_UI_CONTROL_ADD) :
            (auto_mode ? 0 : BENCH_UI_MANUAL_CLICK);
        UI_CHECK(bench_click_command(control_active, auto_mode, shift_down) == expected);
    }
    {
        int release = 0;
        UI_CHECK(!consume_mouse_event(WM_LBUTTONDOWN, 0, &release) && !release);
        UI_CHECK(!consume_mouse_event(WM_LBUTTONUP, 0, &release) && !release);
        UI_CHECK(consume_mouse_event(WM_LBUTTONDOWN, 1, &release) && release);
        UI_CHECK(!consume_mouse_event(WM_MOUSEMOVE, 0, &release) && release);
        UI_CHECK(consume_mouse_event(WM_LBUTTONUP, 0, &release) && !release);
        UI_CHECK(!consume_mouse_event(WM_LBUTTONUP, 0, &release) && !release);
    }
    {
        RECT work = {-1920, 80, 0, 1160};
        RECT panel = {-105, 1080, -1, 1168};
        SIZE size = {320, 100};
        RECT bounds = place_tooltip(&panel, &work, size, 4);
        UI_CHECK(bounds.left >= work.left && bounds.right <= work.right);
        UI_CHECK(bounds.top >= work.top && bounds.bottom < panel.top);
        panel.left = -2000;
        panel.top = 20;
        panel.right = -1896;
        panel.bottom = 108;
        size.cx = 3000;
        size.cy = 2000;
        bounds = place_tooltip(&panel, &work, size, 4);
        UI_CHECK(EqualRect(&bounds, &work));
        UI_CHECK(wcsstr(control_help(1), L"Shift+클릭") != NULL);
        UI_CHECK(wcsstr(control_help(1), L"목록에도 포함") != NULL);
        UI_CHECK(wcsstr(control_help(0), L"ON:") != NULL);
    }
#undef UI_CHECK
    printf("UI layout/input: %d/%d passed (scaled toggles, hover hints, slot mapping, registration clicks).\n",
        checks - failures, checks);
    return failures ? 1 : 0;
}

#ifdef BENCH_UI_TEST
void bench_ui_test_window(HWND client_window) {
    EnterCriticalSection(&ui.lock);
    ui.test_client = client_window;
    LeaveCriticalSection(&ui.lock);
    wake_ui();
}

void bench_ui_test_render(HDC dc, int width, int height) {
    RECT bounds = {0, 0, width, height};
    if (ui.initialized && dc && width > 0 && height > 0) draw_panel(dc, &bounds);
}

void bench_ui_test_render_tooltip(HDC dc, int width, int height) {
    RECT bounds = {0, 0, width, height};
    if (ui.initialized && dc && width > 0 && height > 0) {
        if (!ui.help_font) ensure_fonts((int)PANEL_HEIGHT);
        draw_tooltip(dc, &bounds);
    }
}

#endif
