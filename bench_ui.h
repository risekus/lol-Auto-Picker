#ifndef LCU_BENCH_UI_H
#define LCU_BENCH_UI_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#define BENCH_UI_MAX_CHAMPIONS 64

typedef struct {
    unsigned long generation;
    int active;
    int bench_enabled;
    int count;
    int champion_ids[BENCH_UI_MAX_CHAMPIONS];
    int current_champion_id;
} BenchUiSnapshot;

enum {
    BENCH_UI_TOGGLE_AUTO = 1,
    BENCH_UI_MANUAL_CLICK = 2,
    BENCH_UI_CONTROL_START = 3,
    BENCH_UI_CONTROL_STOP = 4,
    BENCH_UI_CONTROL_ADD = 5,
    BENCH_UI_CONTROL_SET_FINAL = 6
};

typedef struct {
    int type;
    int champion_id;
    unsigned long generation;
} BenchUiCommand;

int bench_ui_start(HANDLE stop_event, int auto_mode, int headless);
HANDLE bench_ui_command_event(void);
int bench_ui_pop_command(BenchUiCommand *command);
void bench_ui_publish(const BenchUiSnapshot *snapshot);
void bench_ui_set_mode(int auto_mode);
void bench_ui_set_target(int champion_id);
void bench_ui_set_control(int active, int final_id, int count, int finishing);
void bench_ui_stop(void);
int bench_ui_self_test(void);

#ifdef BENCH_UI_TEST
void bench_ui_test_window(HWND client_window);
void bench_ui_test_render(HDC dc, int width, int height);
void bench_ui_test_render_tooltip(HDC dc, int width, int height);
#endif

#endif
