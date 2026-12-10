/* Windows 10/11, C17. Only talks to the local League client (127.0.0.1).
 * JSON tokenizer: jsmn.h, MIT license included in that file.
 */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0602
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <winhttp.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <wchar.h>
#include <ctype.h>
#include <limits.h>
#include <errno.h>
#include <math.h>
#define JSMN_STATIC
#define JSMN_STRICT
#include "jsmn.h"
#include "bench_ui.h"

#define PATH_CAP 2048
#define RECEIVE_CHUNK 65536
#define SESSION_URI "/lol-champ-select/v1/session"
#define MAX_CHAMPIONS 32

typedef struct {
    int champion_ids[MAX_CHAMPIONS], champion_count;
    int auto_mode;
    DWORD retry_ms, reconnect_ms;
    DWORD control_champion_period_ms, control_finish_before_ms;
    wchar_t lockfile[PATH_CAP], log_file[PATH_CAP];
} Config;
typedef struct { int port; char password[256]; } Credentials;
typedef struct { char *data; size_t length, capacity; } Buffer;
typedef struct { const char *text; jsmntok_t *tokens; size_t capacity; int count, parse_error; } Json;
typedef struct {
    int active, candidate_rank, current, allowed, bench_enabled, bench_visible;
    int bench_count, bench_ids[BENCH_UI_MAX_CHAMPIONS];
    int finalization, game_starting, deadline_known;
    ULONGLONG phase_deadline;
} Selection;
typedef struct {
    HINTERNET session, connection, request, socket, closing;
    HANDLE ready, closed;
    DWORD error, received;
    int request_callback_ready;
    WINHTTP_WEB_SOCKET_BUFFER_TYPE type;
    Buffer message;
} WebSocket;
typedef struct { HINTERNET session, connection; wchar_t auth[512]; } Rest;
typedef struct {
    Selection selection;
    int best_rank, attempted_target, last_status;
    unsigned attempts;
    ULONGLONG next_attempt, rate_limit_until;
} PickState;
typedef struct {
    int active, final_id, count, ids[BENCH_UI_MAX_CHAMPIONS];
    int current_id, target_id, finishing, held;
    ULONGLONG next_step_at, confirmed_at, max_rtt_ms;
    ULONGLONG released_at[BENCH_UI_MAX_CHAMPIONS];
    ULONGLONG retry_after[BENCH_UI_MAX_CHAMPIONS];
    unsigned char release_known[BENCH_UI_MAX_CHAMPIONS];
    unsigned char missed_logged[BENCH_UI_MAX_CHAMPIONS];
} ControlState;
typedef struct {
    int auto_mode, manual_target, ui_started;
    unsigned long generation;
    wchar_t config_path[PATH_CAP];
    ControlState control;
} Runtime;

static HANDLE stop_event;
static FILE *log_stream;
static ULONGLONG deadline;
static wchar_t base_dir[PATH_CAP];
static Json document;
static Buffer response_body;
static Runtime runtime;
static INIT_ONCE clock_once = INIT_ONCE_STATIC_INIT;
static LARGE_INTEGER clock_frequency;

static BOOL CALLBACK initialize_monotonic_clock(PINIT_ONCE once, PVOID parameter, PVOID *context) {
    (void)once;
    (void)parameter;
    (void)context;
    if (!QueryPerformanceFrequency(&clock_frequency) || clock_frequency.QuadPart <= 0)
        clock_frequency.QuadPart = 0;
    return TRUE;
}

static ULONGLONG monotonic_ms(void) {
    LARGE_INTEGER counter;
    if (InitOnceExecuteOnce(&clock_once, initialize_monotonic_clock, NULL, NULL) &&
        clock_frequency.QuadPart > 0 && QueryPerformanceCounter(&counter) && counter.QuadPart >= 0) {
        ULONGLONG ticks = (ULONGLONG)counter.QuadPart;
        ULONGLONG frequency = (ULONGLONG)clock_frequency.QuadPart;
        ULONGLONG seconds = ticks / frequency;
        ULONGLONG remainder = ticks % frequency;
        ULONGLONG fractional = (ULONGLONG)((double)remainder / (double)frequency * 1000.0);
        if (fractional > 999) fractional = 999;
        if (seconds <= (ULLONG_MAX - fractional) / 1000ULL)
            return seconds * 1000ULL + fractional;
    }
    return GetTickCount64(); /* Only used if the high-resolution clock is unavailable. */
}

static int buffer_reserve(Buffer *buffer, size_t minimum) {
    size_t capacity;
    char *data;
    if (minimum <= buffer->capacity) return 1;
    capacity = buffer->capacity ? buffer->capacity : RECEIVE_CHUNK;
    while (capacity < minimum) {
        if (capacity > SIZE_MAX / 2) { capacity = minimum; break; }
        capacity *= 2;
    }
    data = (char *)realloc(buffer->data, capacity);
    if (!data) return 0;
    buffer->data = data;
    buffer->capacity = capacity;
    return 1;
}

static int buffer_room(Buffer *buffer, size_t extra) {
    if (buffer->length == SIZE_MAX || extra > SIZE_MAX - buffer->length - 1) return 0;
    return buffer_reserve(buffer, buffer->length + extra + 1);
}

static int json_grow_tokens(Json *json) {
    size_t capacity = json->capacity ? json->capacity * 2 : 256;
    jsmntok_t *tokens;
    /* jsmn uses int token indexes; these checks prevent numeric overflow. */
    if (capacity < json->capacity || capacity > INT_MAX || capacity > SIZE_MAX / sizeof(*tokens)) return 0;
    tokens = (jsmntok_t *)realloc(json->tokens, capacity * sizeof(*tokens));
    if (!tokens) return 0;
    json->tokens = tokens;
    json->capacity = capacity;
    return 1;
}

static void log_line(const char *level, const char *format, ...) {
    SYSTEMTIME time;
    char message[1024], line[1200];
    va_list args;
    GetLocalTime(&time);
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    snprintf(line, sizeof(line), "%04u-%02u-%02u %02u:%02u:%02u.%03u [%s] %s\n",
        time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute,
        time.wSecond, time.wMilliseconds, level, message);
    fputs(line, stdout);
    fflush(stdout);
    if (log_stream) { fputs(line, log_stream); fflush(log_stream); }
}

static BOOL WINAPI on_console(DWORD reason) {
    if (reason == CTRL_C_EVENT || reason == CTRL_BREAK_EVENT ||
        reason == CTRL_CLOSE_EVENT || reason == CTRL_SHUTDOWN_EVENT) {
        if (stop_event) SetEvent(stop_event);
        return TRUE;
    }
    return FALSE;
}

static int stopping(void) {
    return WaitForSingleObject(stop_event, 0) == WAIT_OBJECT_0 ||
        (deadline && monotonic_ms() >= deadline);
}

static DWORD bounded_wait(DWORD milliseconds) {
    if (deadline) {
        ULONGLONG now = monotonic_ms();
        if (now >= deadline) return 0;
        if (deadline - now < milliseconds) return (DWORD)(deadline - now);
    }
    return milliseconds;
}

static int make_path(const wchar_t *input, wchar_t *output) {
    int written;
    if ((iswalpha(input[0]) && input[1] == L':') || input[0] == L'\\' || input[0] == L'/')
        written = swprintf(output, PATH_CAP, L"%ls", input);
    else
        written = swprintf(output, PATH_CAP, L"%ls\\%ls", base_dir, input);
    return written >= 0 && written < PATH_CAP;
}

static char *trim(char *text) {
    char *end;
    while (isspace((unsigned char)*text)) ++text;
    end = text + strlen(text);
    while (end > text && isspace((unsigned char)end[-1])) --end;
    *end = '\0';
    return text;
}

static int parse_integer(const char *text, int minimum, int maximum, int *value) {
    char *end;
    long number;
    if (!*text) return 0;
    errno = 0;
    number = strtol(text, &end, 10);
    if (errno == ERANGE || *end || number < minimum || number > maximum) return 0;
    *value = (int)number;
    return 1;
}

static int parse_champions(char *value, int multiple, Config *config) {
    int ids[MAX_CHAMPIONS], count = 0, index;
    char *item = value;
    for (;;) {
        char *comma = strchr(item, ',');
        if (comma) {
            if (!multiple) return 0;
            *comma = '\0';
        }
        if (count >= MAX_CHAMPIONS || !parse_integer(trim(item), 1, 100000, &ids[count])) return 0;
        for (index = 0; index < count; ++index) if (ids[index] == ids[count]) return 0;
        ++count;
        if (!comma) break;
        item = comma + 1;
    }
    memcpy(config->champion_ids, ids, (size_t)count * sizeof(ids[0]));
    config->champion_count = count;
    return 1;
}

static int champion_rank(const Config *config, int champion_id) {
    int index;
    for (index = 0; index < config->champion_count; ++index)
        if (config->champion_ids[index] == champion_id) return index;
    return config->champion_count;
}

/* UTF-8 INI; paths containing Korean work without changing the system locale. */
static int load_config(const wchar_t *path, Config *config) {
    FILE *file = _wfopen(path, L"rb");
    char line[8192];
    int line_number = 0, in_section = 0, found_id = 0, ok = 1;
    memset(config, 0, sizeof(*config));
    config->retry_ms = 200;
    config->reconnect_ms = 2000;
    config->control_champion_period_ms = 2950;
    config->control_finish_before_ms = 1000;
    config->auto_mode = 1;
    wcscpy(config->lockfile, L"auto");
    wcscpy(config->log_file, L"auto_pick.log");
    if (!file) { fprintf(stderr, "Cannot open config file.\n"); return 0; }
    while (fgets(line, sizeof(line), file)) {
        char *key, *value, *equals;
        int number;
        ++line_number;
        if (!strchr(line, '\n') && !feof(file)) { ok = 0; break; }
        key = line;
        if (line_number == 1 && strncmp(key, "\xEF\xBB\xBF", 3) == 0) key += 3;
        key = trim(key);
        if (!*key || *key == ';' || *key == '#') continue;
        if (*key == '[') { in_section = strcmp(key, "[auto_pick]") == 0; continue; }
        if (!in_section) continue;
        equals = strchr(key, '=');
        if (!equals) { ok = 0; break; }
        *equals = '\0';
        value = trim(equals + 1);
        key = trim(key);
        if (strcmp(key, "champion_ids") == 0 || strcmp(key, "champion_id") == 0) {
            ok = !found_id && parse_champions(value, strcmp(key, "champion_ids") == 0, config);
            found_id = ok;
        } else if (strcmp(key, "auto_mode") == 0) {
            ok = parse_integer(value, 0, 1, &config->auto_mode);
        } else if (strcmp(key, "control_champion_period_ms") == 0 ||
                   strcmp(key, "control_interval_ms") == 0 || strcmp(key, "control_finish_before_ms") == 0) {
            int interval = strcmp(key, "control_finish_before_ms") != 0;
            ok = parse_integer(value, interval ? 100 : 1, interval ? 60000 : 600000, &number);
            if (ok) {
                if (interval) config->control_champion_period_ms = (DWORD)number;
                else config->control_finish_before_ms = (DWORD)number;
            }
        } else if (strcmp(key, "retry_ms") == 0 || strcmp(key, "reconnect_ms") == 0) {
            int retry = strcmp(key, "retry_ms") == 0;
            ok = parse_integer(value, retry ? 100 : 500, 30000, &number);
            if (ok) { if (retry) config->retry_ms = (DWORD)number; else config->reconnect_ms = (DWORD)number; }
        } else if (strcmp(key, "lockfile") == 0 || strcmp(key, "log_file") == 0) {
            wchar_t *destination = strcmp(key, "lockfile") == 0 ? config->lockfile : config->log_file;
            ok = *value && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value, -1,
                destination, PATH_CAP) > 0;
        } else { ok = 0; }
        if (!ok) break;
    }
    if (ferror(file)) ok = 0;
    fclose(file);
    if (!ok || !found_id) {
        fprintf(stderr, "Invalid config near line %d. Use champion_ids=103,99,81 (1..32 unique positive IDs).\n", line_number);
        return 0;
    }
    return 1;
}

static int config_append(Buffer *buffer, const char *data, size_t length) {
    if (!buffer_room(buffer, length)) return 0;
    memcpy(buffer->data + buffer->length, data, length);
    buffer->length += length;
    buffer->data[buffer->length] = '\0';
    return 1;
}

static int config_append_mode(Buffer *buffer, int enabled, const char *eol) {
    if (buffer->length && buffer->data[buffer->length - 1] != '\n' &&
        !config_append(buffer, eol, strlen(eol))) return 0;
    return config_append(buffer, enabled ? "auto_mode=1" : "auto_mode=0", 11) &&
        config_append(buffer, eol, strlen(eol));
}

/* Preserve UTF-8 bytes, comments and unrelated settings; replace the complete
 * file only after its same-directory temporary file has been flushed. */
static int save_auto_mode(const wchar_t *path, int enabled) {
    Buffer source = {0}, output = {0};
    FILE *file = _wfopen(path, L"rb");
    char chunk[4096];
    wchar_t temporary[PATH_CAP] = {0};
    HANDLE replacement = INVALID_HANDLE_VALUE;
    size_t length, offset = 0;
    int in_section = 0, found_section = 0, found_mode = 0, ok = 0, attempt;
    DWORD error = ERROR_NOT_ENOUGH_MEMORY;
    const char *eol = "\r\n", *first_newline;
    if (!file) { SetLastError(ERROR_OPEN_FAILED); return 0; }
    while ((length = fread(chunk, 1, sizeof(chunk), file)) != 0)
        if (!config_append(&source, chunk, length)) goto cleanup;
    if (ferror(file)) { error = ERROR_READ_FAULT; goto cleanup; }
    if (!source.length || memchr(source.data, '\0', source.length)) {
        error = ERROR_INVALID_DATA;
        goto cleanup;
    }
    fclose(file);
    file = NULL;
    first_newline = (const char *)memchr(source.data, '\n', source.length);
    if (first_newline && (first_newline == source.data || first_newline[-1] != '\r')) eol = "\n";
    while (offset < source.length) {
        const char *newline = (const char *)memchr(source.data + offset, '\n', source.length - offset);
        size_t end = newline ? (size_t)(newline - source.data) + 1 : source.length;
        size_t begin = offset, content_end = end, equals, value_end;
        int mode_line = 0;
        if (!offset && source.length >= 3 && memcmp(source.data, "\xEF\xBB\xBF", 3) == 0) begin += 3;
        while (begin < content_end && isspace((unsigned char)source.data[begin])) ++begin;
        while (content_end > begin && isspace((unsigned char)source.data[content_end - 1])) --content_end;
        if (begin < content_end && source.data[begin] == '[') {
            if (in_section && !found_mode && !config_append_mode(&output, enabled, eol)) goto cleanup;
            in_section = content_end - begin == 11 && memcmp(source.data + begin, "[auto_pick]", 11) == 0;
            if (in_section) found_section = 1;
            found_mode = 0;
        } else if (in_section && begin < content_end && source.data[begin] != ';' && source.data[begin] != '#') {
            for (equals = begin; equals < content_end && source.data[equals] != '='; ++equals) {}
            value_end = equals;
            while (value_end > begin && isspace((unsigned char)source.data[value_end - 1])) --value_end;
            if (equals < content_end && value_end - begin == 9 &&
                memcmp(source.data + begin, "auto_mode", 9) == 0) {
                size_t value_begin = equals + 1;
                while (value_begin < content_end && isspace((unsigned char)source.data[value_begin])) ++value_begin;
                if (!config_append(&output, source.data + offset, value_begin - offset) ||
                    !config_append(&output, enabled ? "1" : "0", 1) ||
                    !config_append(&output, source.data + content_end, end - content_end)) goto cleanup;
                found_mode = mode_line = 1;
            }
        }
        if (!mode_line && !config_append(&output, source.data + offset, end - offset)) goto cleanup;
        offset = end;
    }
    if (in_section && !found_mode && !config_append_mode(&output, enabled, eol)) goto cleanup;
    if (!found_section) { error = ERROR_INVALID_DATA; goto cleanup; }
    for (attempt = 0; attempt < 16; ++attempt) {
        int written = swprintf(temporary, PATH_CAP, L"%ls.tmp.%lu.%llu.%d", path,
            GetCurrentProcessId(), GetTickCount64(), attempt);
        if (written < 0 || written >= PATH_CAP) { temporary[0] = L'\0'; error = ERROR_FILENAME_EXCED_RANGE; goto cleanup; }
        replacement = CreateFileW(temporary, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (replacement != INVALID_HANDLE_VALUE) break;
        error = GetLastError();
        temporary[0] = L'\0';
        if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS) goto cleanup;
    }
    if (replacement == INVALID_HANDLE_VALUE) goto cleanup;
    offset = 0;
    while (offset < output.length) {
        DWORD written = 0;
        DWORD wanted = (DWORD)((output.length - offset) > sizeof(chunk) ? sizeof(chunk) : output.length - offset);
        if (!WriteFile(replacement, output.data + offset, wanted, &written, NULL)) { error = GetLastError(); goto cleanup; }
        if (!written) { error = ERROR_WRITE_FAULT; goto cleanup; }
        offset += written;
    }
    if (!FlushFileBuffers(replacement)) { error = GetLastError(); goto cleanup; }
    CloseHandle(replacement);
    replacement = INVALID_HANDLE_VALUE;
    if (!ReplaceFileW(path, temporary, NULL, 0, NULL, NULL)) { error = GetLastError(); goto cleanup; }
    temporary[0] = L'\0';
    ok = 1;
cleanup:
    if (file) fclose(file);
    if (replacement != INVALID_HANDLE_VALUE) CloseHandle(replacement);
    if (temporary[0]) DeleteFileW(temporary);
    free(source.data);
    free(output.data);
    if (!ok) SetLastError(error);
    return ok;
}

static void set_auto_mode(int enabled) {
    int changed = runtime.auto_mode != enabled;
    runtime.auto_mode = enabled;
    if (runtime.ui_started) bench_ui_set_mode(enabled);
    if (changed && runtime.config_path[0]) {
        if (save_auto_mode(runtime.config_path, enabled))
            log_line("INFO", "Saved auto_mode=%d to the configuration.", enabled);
        else
            log_line("WARN", "Could not save auto_mode=%d (Windows error %lu). Current mode remains active; next launch uses the previous setting.",
                enabled, GetLastError());
    }
}

static int json_parse(Json *json, const char *text) {
    jsmn_parser parser;
    const char *tail;
    size_t length = strlen(text);
    json->text = text;
    json->count = 0;
    json->parse_error = 0;
    if (length > INT_MAX) { json->parse_error = -100; return 0; }
    if (!json->capacity && !json_grow_tokens(json)) { json->parse_error = -101; return 0; }
    for (;;) {
        jsmn_init(&parser);
        json->count = jsmn_parse(&parser, text, length, json->tokens, (unsigned int)json->capacity);
        if (json->count != JSMN_ERROR_NOMEM) break;
        if (!json_grow_tokens(json)) { json->parse_error = -101; return 0; }
    }
    if (json->count <= 0) { json->parse_error = json->count; return 0; }
    tail = text + json->tokens[0].end;
    while (isspace((unsigned char)*tail)) ++tail;
    if (*tail) { json->parse_error = JSMN_ERROR_INVAL; return 0; }
    return 1;
}

static int json_equal(const Json *json, int index, const char *value) {
    const jsmntok_t *token;
    if (index < 0 || index >= json->count) return 0;
    token = &json->tokens[index];
    return (size_t)(token->end - token->start) == strlen(value) &&
        memcmp(json->text + token->start, value, strlen(value)) == 0;
}

static int json_skip(const Json *json, int index) {
    int end = json->tokens[index].end;
    ++index;
    while (index < json->count && json->tokens[index].start < end) ++index;
    return index;
}

static int json_field(const Json *json, int object, const char *key) {
    int index;
    if (object < 0 || object >= json->count || json->tokens[object].type != JSMN_OBJECT) return -1;
    index = object + 1;
    while (index < json->count && json->tokens[index].start < json->tokens[object].end) {
        int value = index + 1;
        if (value >= json->count) return -1;
        if (json->tokens[index].type == JSMN_STRING && json_equal(json, index, key)) return value;
        index = json_skip(json, value);
    }
    return -1;
}

static int json_integer(const Json *json, int index, int fallback) {
    char value[32];
    int length, number;
    if (index < 0 || index >= json->count || json->tokens[index].type != JSMN_PRIMITIVE) return fallback;
    length = json->tokens[index].end - json->tokens[index].start;
    if (length <= 0 || length >= (int)sizeof(value)) return fallback;
    memcpy(value, json->text + json->tokens[index].start, (size_t)length);
    value[length] = '\0';
    return parse_integer(value, 0, INT_MAX, &number) ? number : fallback;
}

static int json_number(const Json *json, int index, double *number) {
    char text[64], *end;
    int length;
    if (index < 0 || index >= json->count || json->tokens[index].type != JSMN_PRIMITIVE) return 0;
    length = json->tokens[index].end - json->tokens[index].start;
    if (length <= 0 || length >= (int)sizeof(text)) return 0;
    memcpy(text, json->text + json->tokens[index].start, (size_t)length);
    text[length] = '\0';
    errno = 0;
    *number = strtod(text, &end);
    return end != text && !*end && errno != ERANGE && isfinite(*number);
}

static double epoch_milliseconds(void) {
    FILETIME file_time;
    ULARGE_INTEGER value;
    GetSystemTimeAsFileTime(&file_time);
    value.LowPart = file_time.dwLowDateTime;
    value.HighPart = file_time.dwHighDateTime;
    return (double)(value.QuadPart / 10000ULL) - 11644473600000.0;
}

static void parse_selection_timer(const Json *json, int timer, Selection *selection) {
    double remaining, internal_now;
    int phase = json_field(json, timer, "phase");
    selection->finalization = json_equal(json, phase, "FINALIZATION");
    selection->game_starting = json_equal(json, phase, "GAME_STARTING");
    if (!selection->finalization || json_equal(json, json_field(json, timer, "isInfinite"), "true") ||
        !json_number(json, json_field(json, timer, "adjustedTimeLeftInPhase"), &remaining) || remaining < 0) return;
    if (json_number(json, json_field(json, timer, "internalNowInEpochMs"), &internal_now) && internal_now > 0)
        remaining -= epoch_milliseconds() - internal_now;
    if (remaining < 0) remaining = 0;
    if (remaining > 86400000.0) return;
    selection->deadline_known = 1;
    selection->phase_deadline = monotonic_ms() + (ULONGLONG)remaining;
}

static int parse_selection(const Json *json, int root, const Config *config, Selection *selection) {
    int local, team, bench, index, timer, enabled;
    memset(selection, 0, sizeof(*selection));
    selection->candidate_rank = config->champion_count;
    local = json_integer(json, json_field(json, root, "localPlayerCellId"), -1);
    team = json_field(json, root, "myTeam");
    if (local < 0 || team < 0 || json->tokens[team].type != JSMN_ARRAY) return 0;
    for (index = team + 1; index < json->count && json->tokens[index].start < json->tokens[team].end;
         index = json_skip(json, index)) {
        if (json_integer(json, json_field(json, index, "cellId"), -2) == local) {
            selection->active = 1;
            selection->current = json_integer(json, json_field(json, index, "championId"), 0);
        }
    }
    if (!selection->active) return 0;
    bench = json_field(json, root, "benchChampions");
    if (bench >= 0 && json->tokens[bench].type == JSMN_ARRAY) {
        for (index = bench + 1; index < json->count && json->tokens[index].start < json->tokens[bench].end;
             index = json_skip(json, index)) {
            int id = json_integer(json, json_field(json, index, "championId"), 0);
            int rank = champion_rank(config, id);
            if (selection->bench_count >= BENCH_UI_MAX_CHAMPIONS) return 0;
            selection->bench_ids[selection->bench_count++] = id;
            if (id > 0 && rank < selection->candidate_rank) selection->candidate_rank = rank;
        }
    } else {
        bench = json_field(json, root, "benchChampionIds");
        if (bench >= 0 && json->tokens[bench].type == JSMN_ARRAY) {
            for (index = bench + 1; index < json->count && json->tokens[index].start < json->tokens[bench].end;
                 index = json_skip(json, index)) {
                int id = json_integer(json, index, 0);
                int rank = champion_rank(config, id);
                if (selection->bench_count >= BENCH_UI_MAX_CHAMPIONS) return 0;
                selection->bench_ids[selection->bench_count++] = id;
                if (id > 0 && rank < selection->candidate_rank) selection->candidate_rank = rank;
            }
        }
    }
    enabled = json_field(json, root, "benchEnabled");
    selection->bench_enabled = bench >= 0 && !json_equal(json, enabled, "false");
    selection->allowed = selection->bench_enabled;
    timer = json_field(json, root, "timer");
    selection->bench_visible = selection->bench_enabled &&
        (json_equal(json, json_field(json, timer, "phase"), "FINALIZATION") ||
         (json_equal(json, json_field(json, root, "allowSubsetChampionPicks"), "true") &&
          json_equal(json, json_field(json, timer, "phase"), "BAN_PICK")));
    if (json_equal(json, json_field(json, root, "allowSubsetChampionPicks"), "true") &&
        json_equal(json, json_field(json, timer, "phase"), "BAN_PICK")) selection->allowed = 0;
    parse_selection_timer(json, timer, selection);
    return 1;
}

/* 0: unrelated event, 1: session data, 2: session deleted, -1: malformed. */
static int decode_event(Json *json, const char *text, int *root) {
    int index, event, uri;
    const char *start = text;
    while (isspace((unsigned char)*start)) ++start;
    if (!*start) return 0; /* LCU subscription acknowledgement can be empty. */
    if (!json_parse(json, text)) return -1;
    if (json->tokens[0].type != JSMN_ARRAY || json->tokens[0].size != 3) return 0;
    if (!json_equal(json, 1, "8")) return 0;
    index = json_skip(json, 1);
    if (!json_equal(json, index, "OnJsonApiEvent")) return 0;
    event = json_skip(json, index);
    uri = json_field(json, event, "uri");
    if (!json_equal(json, uri, SESSION_URI)) return 0;
    if (json_equal(json, json_field(json, event, "eventType"), "Delete")) return 2;
    *root = json_field(json, event, "data");
    return *root >= 0 && json->tokens[*root].type == JSMN_OBJECT ? 1 : -1;
}

static int read_lockfile(const wchar_t *path, Credentials *credentials) {
    FILE *file = _wfopen(path, L"rb");
    char data[1024], *parts[5], *position;
    int index, port, ok = 0;
    size_t length;
    if (!file) return 0;
    length = fread(data, 1, sizeof(data) - 1, file);
    data[length] = '\0';
    fclose(file);
    position = trim(data);
    for (index = 0; index < 5; ++index) {
        parts[index] = position;
        if (index < 4) {
            position = strchr(position, ':');
            if (!position) goto cleanup;
            *position++ = '\0';
        }
    }
    if (!parse_integer(parts[2], 1, 65535, &port) || strcmp(parts[4], "https") != 0 ||
        !*parts[3] || strlen(parts[3]) >= sizeof(credentials->password)) goto cleanup;
    credentials->port = port;
    strcpy(credentials->password, parts[3]);
    ok = 1;
cleanup:
    SecureZeroMemory(data, sizeof(data));
    return ok;
}

static int discover_credentials(const Config *config, Credentials *credentials) {
    wchar_t path[PATH_CAP];
    HANDLE snapshot;
    PROCESSENTRY32W process;
    int found = 0;
    if (_wcsicmp(config->lockfile, L"auto") != 0)
        return make_path(config->lockfile, path) && read_lockfile(path, credentials);
    snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot != INVALID_HANDLE_VALUE) {
        memset(&process, 0, sizeof(process));
        process.dwSize = sizeof(process);
        if (Process32FirstW(snapshot, &process)) do {
            HANDLE handle;
            DWORD size = PATH_CAP;
            wchar_t *slash;
            if (_wcsicmp(process.szExeFile, L"LeagueClient.exe") != 0 &&
                _wcsicmp(process.szExeFile, L"LeagueClientUx.exe") != 0) continue;
            handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process.th32ProcessID);
            if (!handle) continue;
            if (QueryFullProcessImageNameW(handle, 0, path, &size)) {
                slash = wcsrchr(path, L'\\');
                if (slash && (size_t)(slash - path) + 10 < PATH_CAP) {
                    wcscpy(slash + 1, L"lockfile");
                    found = read_lockfile(path, credentials);
                }
            }
            CloseHandle(handle);
        } while (!found && Process32NextW(snapshot, &process));
        CloseHandle(snapshot);
    }
    if (!found) found = read_lockfile(L"C:\\Riot Games\\League of Legends\\lockfile", credentials);
    if (!found) found = read_lockfile(L"D:\\Riot Games\\League of Legends\\lockfile", credentials);
    return found;
}

static void auth_header(const Credentials *credentials, wchar_t *header, size_t capacity) {
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    unsigned char raw[272];
    char encoded[368];
    size_t length, index, out = 0;
    snprintf((char *)raw, sizeof(raw), "riot:%s", credentials->password);
    length = strlen((char *)raw);
    for (index = 0; index < length; index += 3) {
        uint32_t value = (uint32_t)raw[index] << 16;
        if (index + 1 < length) value |= (uint32_t)raw[index + 1] << 8;
        if (index + 2 < length) value |= raw[index + 2];
        encoded[out++] = alphabet[(value >> 18) & 63];
        encoded[out++] = alphabet[(value >> 12) & 63];
        encoded[out++] = index + 1 < length ? alphabet[(value >> 6) & 63] : '=';
        encoded[out++] = index + 2 < length ? alphabet[value & 63] : '=';
    }
    encoded[out] = '\0';
    swprintf(header, capacity, L"Authorization: Basic %hs\r\n", encoded);
    SecureZeroMemory(raw, sizeof(raw));
    SecureZeroMemory(encoded, sizeof(encoded));
}

static int prepare_request(HINTERNET request, const wchar_t *auth) {
    /* LCU's self-signed certificate is accepted ONLY on hardcoded loopback.
     * Redirects and proxies are disabled so credentials cannot leave loopback.
     */
    DWORD security = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
        SECURITY_FLAG_IGNORE_CERT_DATE_INVALID | SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
    DWORD disabled = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES;
    return WinHttpSetOption(request, WINHTTP_OPTION_SECURITY_FLAGS, &security, sizeof(security)) &&
        WinHttpSetOption(request, WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof(disabled)) &&
        WinHttpAddRequestHeaders(request, auth, (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD);
}

static int rest_open(Rest *rest, const Credentials *credentials) {
    memset(rest, 0, sizeof(*rest));
    auth_header(credentials, rest->auth, sizeof(rest->auth) / sizeof(rest->auth[0]));
    rest->session = WinHttpOpen(L"LCU-Auto-Pick/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!rest->session) return 0;
    WinHttpSetTimeouts(rest->session, 2000, 2000, 2000, 2000);
    rest->connection = WinHttpConnect(rest->session, L"127.0.0.1", (INTERNET_PORT)credentials->port, 0);
    return rest->connection != NULL;
}

static void rest_close(Rest *rest) {
    if (rest->connection) WinHttpCloseHandle(rest->connection);
    if (rest->session) WinHttpCloseHandle(rest->session);
    SecureZeroMemory(rest, sizeof(*rest));
}

/* Returns HTTP status, or 0 for transport/read failure. Bodies are never logged. */
static int rest_request(Rest *rest, const wchar_t *method, const wchar_t *path, Buffer *body) {
    HINTERNET request = WinHttpOpenRequest(rest->connection, method, path, NULL,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    DWORD status = 0, size = sizeof(status), count;
    int ok = 0;
    if (body) body->length = 0;
    if (!request) return 0;
    if (!prepare_request(request, rest->auth) ||
        !WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request, NULL) ||
        !WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX)) goto cleanup;
    for (;;) {
        char discard[2048];
        char *destination;
        DWORD room = body ? RECEIVE_CHUNK : (DWORD)sizeof(discard);
        if (body && !buffer_room(body, room)) {
            log_line("ERROR", "Could not allocate memory for an HTTP response.");
            goto cleanup;
        }
        destination = body ? body->data + body->length : discard;
        if (!WinHttpReadData(request, destination, room, &count)) goto cleanup;
        if (!count) break;
        if (body) body->length += count;
    }
    if (body) body->data[body->length] = '\0';
    ok = 1;
cleanup:
    WinHttpCloseHandle(request);
    return ok ? (int)status : 0;
}

static void CALLBACK socket_callback(HINTERNET handle, DWORD_PTR context, DWORD status,
                                      void *information, DWORD length) {
    WebSocket *socket = (WebSocket *)context;
    (void)length;
    if (!socket) return;
    switch (status) {
    case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
    case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
    case WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE:
        SetEvent(socket->ready);
        break;
    case WINHTTP_CALLBACK_STATUS_READ_COMPLETE: {
        const WINHTTP_WEB_SOCKET_STATUS *result = (const WINHTTP_WEB_SOCKET_STATUS *)information;
        socket->received = result->dwBytesTransferred;
        socket->type = result->eBufferType;
        SetEvent(socket->ready);
        break;
    }
    case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR:
        socket->error = ((const WINHTTP_ASYNC_RESULT *)information)->dwError;
        SetEvent(socket->ready);
        break;
    case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
        if (handle == socket->closing) SetEvent(socket->closed);
        break;
    default: break;
    }
}

static int socket_wait(WebSocket *socket) {
    HANDLE events[2] = {stop_event, socket->ready};
    return WaitForMultipleObjects(2, events, FALSE, bounded_wait(5000)) == WAIT_OBJECT_0 + 1 && !socket->error;
}

/* Async cancellation is followed by HANDLE_CLOSING before context is reused. */
static void socket_close_handle(WebSocket *socket, HINTERNET handle) {
    if (!handle) return;
    socket->closing = handle;
    ResetEvent(socket->closed);
    WinHttpCloseHandle(handle);
    if (WaitForSingleObject(socket->closed, 5000) != WAIT_OBJECT_0) {
        log_line("ERROR", "Timed out closing a WinHTTP handle; exiting.");
        ExitProcess(1);
    }
    socket->closing = NULL;
}

static void socket_close(WebSocket *socket) {
    if (socket->socket) socket_close_handle(socket, socket->socket);
    if (socket->request) {
        if (socket->request_callback_ready) socket_close_handle(socket, socket->request);
        else WinHttpCloseHandle(socket->request);
    }
    if (socket->connection) WinHttpCloseHandle(socket->connection);
    if (socket->session) WinHttpCloseHandle(socket->session);
    if (socket->ready) CloseHandle(socket->ready);
    if (socket->closed) CloseHandle(socket->closed);
    /* A pending async receive may still use this buffer until HANDLE_CLOSING. */
    free(socket->message.data);
    memset(socket, 0, sizeof(*socket));
}

static int socket_open(WebSocket *socket, const Credentials *credentials, const wchar_t *auth) {
    DWORD status = 0, size = sizeof(status), result;
    DWORD_PTR context = (DWORD_PTR)socket;
    static char subscribe[] = "[5,\"OnJsonApiEvent\"]";
    memset(socket, 0, sizeof(*socket));
    socket->ready = CreateEventW(NULL, FALSE, FALSE, NULL);
    socket->closed = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!socket->ready || !socket->closed) return 0;
    socket->session = WinHttpOpen(L"LCU-Auto-Pick/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
    if (!socket->session) return 0;
    WinHttpSetTimeouts(socket->session, 2000, 2000, 2000, 2000);
    socket->connection = WinHttpConnect(socket->session, L"127.0.0.1", (INTERNET_PORT)credentials->port, 0);
    if (!socket->connection) return 0;
    socket->request = WinHttpOpenRequest(socket->connection, L"GET", L"/", NULL,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!socket->request) return 0;
    if (!WinHttpSetOption(socket->request, WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context))) return 0;
    if (WinHttpSetStatusCallback(socket->request, socket_callback,
        WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES, 0) == WINHTTP_INVALID_STATUS_CALLBACK)
        return 0;
    socket->request_callback_ready = 1;
    if (!prepare_request(socket->request, auth) ||
        !WinHttpSetOption(socket->request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, NULL, 0)) return 0;
    if (!WinHttpSendRequest(socket->request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
        WINHTTP_NO_REQUEST_DATA, 0, 0, context) && GetLastError() != ERROR_IO_PENDING) return 0;
    if (!socket_wait(socket)) return 0;
    if (!WinHttpReceiveResponse(socket->request, NULL) && GetLastError() != ERROR_IO_PENDING) return 0;
    if (!socket_wait(socket) || !WinHttpQueryHeaders(socket->request,
        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
        &status, &size, WINHTTP_NO_HEADER_INDEX) || status != 101) return 0;
    socket->socket = WinHttpWebSocketCompleteUpgrade(socket->request, context);
    if (!socket->socket) return 0;
    socket_close_handle(socket, socket->request);
    socket->request = NULL;
    ResetEvent(socket->ready);
    result = WinHttpWebSocketSend(socket->socket, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
        subscribe, (DWORD)strlen(subscribe));
    if (result != NO_ERROR && result != ERROR_IO_PENDING) return 0;
    return socket_wait(socket);
}

static int socket_receive(WebSocket *socket, char *buffer, DWORD capacity) {
    DWORD result;
    socket->error = 0;
    socket->received = 0;
    ResetEvent(socket->ready);
    result = WinHttpWebSocketReceive(socket->socket, buffer, capacity, NULL, NULL);
    return result == NO_ERROR || result == ERROR_IO_PENDING;
}

static int socket_receive_more(WebSocket *socket) {
    if (!buffer_room(&socket->message, RECEIVE_CHUNK)) {
        log_line("ERROR", "Could not allocate memory for a WebSocket message.");
        return 0;
    }
    return socket_receive(socket, socket->message.data + socket->message.length, RECEIVE_CHUNK);
}

static void reset_pick_state(PickState *state) {
    memset(state, 0, sizeof(*state));
    state->best_rank = MAX_CHAMPIONS;
}

static int selection_has_champion(const Selection *selection, int champion_id) {
    int index;
    for (index = 0; index < selection->bench_count; ++index)
        if (selection->bench_ids[index] == champion_id) return 1;
    return 0;
}

static void publish_selection(const Selection *selection) {
    BenchUiSnapshot snapshot;
    if (!runtime.ui_started) return;
    memset(&snapshot, 0, sizeof(snapshot));
    snapshot.generation = runtime.generation;
    if (selection) {
        snapshot.active = selection->active;
        snapshot.bench_enabled = selection->bench_visible;
        snapshot.current_champion_id = selection->current;
        snapshot.count = selection->bench_count;
        memcpy(snapshot.champion_ids, selection->bench_ids,
            (size_t)snapshot.count * sizeof(snapshot.champion_ids[0]));
    }
    bench_ui_publish(&snapshot);
}

static void set_manual_target(int champion_id) {
    if (runtime.manual_target == champion_id) return;
    runtime.manual_target = champion_id;
    if (runtime.ui_started) bench_ui_set_target(champion_id);
}

static void publish_control(void) {
    if (runtime.ui_started)
        bench_ui_set_control(runtime.control.active, runtime.control.final_id,
            runtime.control.count, runtime.control.finishing);
}

static void clear_control(void) {
    memset(&runtime.control, 0, sizeof(runtime.control));
    publish_control();
}

static void invalidate_session(void) {
    if (++runtime.generation == 0) ++runtime.generation;
    set_manual_target(0);
    if (runtime.control.active) {
        clear_control();
        set_auto_mode(0);
        log_line("INFO", "Control stopped because the champion-selection session changed.");
    }
    publish_selection(NULL);
}

static int control_index(int champion_id) {
    int index;
    for (index = 0; index < runtime.control.count; ++index)
        if (runtime.control.ids[index] == champion_id) return index;
    return -1;
}

/* Only successful writes and fresh REST reads confirm ownership. Queued older
 * WebSocket snapshots must not restart a champion's bench clock. */
static void control_observe_current(int current_id, ULONGLONG released_at, ULONGLONG observed_at) {
    ControlState *control = &runtime.control;
    int previous, current;
    if (!control->active || current_id <= 0) return;
    if (current_id != control->current_id) {
        previous = control_index(control->current_id);
        current = control_index(current_id);
        if (previous >= 0) {
            control->released_at[previous] = released_at;
            control->release_known[previous] = 1;
            control->retry_after[previous] = 0;
            control->missed_logged[previous] = 0;
        }
        if (current >= 0) {
            control->release_known[current] = 0;
            control->retry_after[current] = 0;
            control->missed_logged[current] = 0;
        }
        control->current_id = current_id;
        control->target_id = 0;
        control->next_step_at = 0;
    }
    control->confirmed_at = observed_at;
}

static ULONGLONG control_member_due(const Config *config, int index) {
    const ControlState *control = &runtime.control;
    ULONGLONG margin = control->max_rtt_ms + 20;
    ULONGLONG period = config->control_champion_period_ms;
    ULONGLONG safe_period;
    if (margin < 50) margin = 50;
    safe_period = margin < 3000 ? 3000 - margin : 1;
    if (period > safe_period) period = safe_period;
    return control->released_at[index] + period;
}

static int control_next_target(void) {
    const ControlState *control = &runtime.control;
    return control->active && !control->held ? control->target_id : 0;
}

/* UI commands never perform HTTP calls; the main thread owns this state. */
static int desired_target(const PickState *state, const Config *config) {
    int rank = state->selection.candidate_rank;
    if (!state->selection.active || !state->selection.bench_enabled) return 0;
    if (runtime.control.active) {
        int target = control_next_target();
        if (monotonic_ms() < runtime.control.next_step_at) return 0;
        return target > 0 && target != runtime.control.current_id &&
            selection_has_champion(&state->selection, target) ? target : 0;
    }
    if (!runtime.auto_mode) {
        int target = runtime.manual_target;
        return target > 0 && target != state->selection.current &&
            selection_has_champion(&state->selection, target) ? target : 0;
    }
    if (!state->selection.allowed || rank >= config->champion_count || rank >= state->best_rank) return 0;
    return config->champion_ids[rank];
}

static void reset_attempts(PickState *state) {
    state->attempted_target = 0;
    state->attempts = 0;
    state->last_status = 0;
    state->next_attempt = state->rate_limit_until;
}

static void control_step_succeeded(int target, ULONGLONG sent_at, ULONGLONG now) {
    ControlState *control = &runtime.control;
    ULONGLONG rtt = now >= sent_at ? now - sent_at : 0;
    int index = control_index(target);
    if (index >= 0 && control->release_known[index]) {
        ULONGLONG elapsed = now >= control->released_at[index] ? now - control->released_at[index] : 0;
        log_line(elapsed < 3000 ? "INFO" : "WARN", "Control champion #%d reacquired after %llu ms on bench%s.",
            target, elapsed, elapsed < 3000 ? "" : "; the three-second window was exceeded");
    }
    if (rtt > control->max_rtt_ms) control->max_rtt_ms = rtt;
    /* The successful request's send time is an earlier bound on when the old
     * champion was dropped. Response time + period would add an entire RTT. */
    control_observe_current(target, sent_at, now);
    control->target_id = 0;
    control->next_step_at = 0;
    if (control->finishing) {
        control->held = 1;
        log_line("INFO", "Control final champion #%d is held; further swaps are disabled.", control->final_id);
    }
    publish_control();
}

static void control_update(PickState *state, const Config *config, ULONGLONG now) {
    ControlState *control = &runtime.control;
    const Selection *selection = &state->selection;
    if (!control->active || control->held || !selection->active) return;
    if (!control->finishing && (selection->game_starting ||
        (selection->finalization && selection->deadline_known &&
         (selection->phase_deadline <= now ||
          selection->phase_deadline - now <= config->control_finish_before_ms)))) {
        control->finishing = 1;
        control->target_id = control->final_id;
        control->next_step_at = now;
        log_line("INFO", "Control is returning to final champion #%d before champion selection ends.", control->final_id);
        publish_control();
    }
    if (control->finishing) {
        int final_index = control_index(control->final_id);
        if (control->current_id == control->final_id) {
            control->held = 1;
            control->target_id = 0;
            control->next_step_at = 0;
            publish_control();
        } else {
            control->target_id = control->final_id;
            control->next_step_at = final_index >= 0 ? control->retry_after[final_index] : 0;
        }
    } else {
        int index, known = -1, unknown = -1, unknown_count = 0;
        int previous_target = control->target_id;
        ULONGLONG previous_at = control->next_step_at;
        ULONGLONG known_at = ULLONG_MAX, unknown_at = ULLONG_MAX;
        for (index = 0; index < control->count; ++index) {
            ULONGLONG due;
            if (control->ids[index] == control->current_id) continue;
            if (control->release_known[index] && now >= control->released_at[index] + 3000 &&
                !control->missed_logged[index]) {
                control->missed_logged[index] = 1;
                log_line("WARN", "Control champion #%d was not confirmed reacquired before its three-second bench window.",
                    control->ids[index]);
            }
            if (!selection_has_champion(selection, control->ids[index])) continue;
            if (!control->release_known[index]) {
                ++unknown_count;
                if (unknown < 0 || control->retry_after[index] < control->retry_after[unknown]) unknown = index;
                continue;
            }
            due = control_member_due(config, index);
            if (due < control->retry_after[index]) due = control->retry_after[index];
            if (due < known_at) { known = index; known_at = due; }
        }
        if (unknown >= 0) {
            ULONGLONG reserve = control->max_rtt_ms * 2 + 20;
            unknown_at = now;
            if (known >= 0) {
                if (known_at <= now || known_at - now <= reserve) unknown = -1;
                else unknown_at = now + (known_at - now) / (ULONGLONG)(unknown_count + 1);
            }
            if (unknown >= 0) {
                /* Do not move an already scheduled bootstrap further away on
                 * each tick or when another member is added. */
                if (previous_target == control->ids[unknown] && previous_at && previous_at < unknown_at)
                    unknown_at = previous_at;
                if (unknown_at < control->retry_after[unknown]) unknown_at = control->retry_after[unknown];
            }
        }
        control->target_id = 0;
        control->next_step_at = 0;
        if (unknown >= 0 && (known < 0 || unknown_at < known_at)) {
            control->target_id = control->ids[unknown];
            control->next_step_at = unknown_at;
        } else if (known >= 0) {
            control->target_id = control->ids[known];
            control->next_step_at = known_at;
        }
    }
}

static void sync_attempt_target(PickState *state, const Config *config) {
    int target = desired_target(state, config);
    if (target != state->attempted_target) {
        reset_attempts(state);
        state->attempted_target = target;
    }
}

static int apply_ui_command(PickState *state, const Config *config, const BenchUiCommand *command) {
    if (command->type == BENCH_UI_CONTROL_STOP) {
        clear_control();
        set_auto_mode(0);
        set_manual_target(0);
        reset_attempts(state);
        state->best_rank = champion_rank(config, state->selection.current);
        log_line("INFO", "Control stopped; its champion list and final champion were cleared.");
        return 1;
    }
    if (command->type == BENCH_UI_CONTROL_START) {
        if (runtime.control.active || command->generation != runtime.generation ||
            !state->selection.active || state->selection.current <= 0) return 0;
        memset(&runtime.control, 0, sizeof(runtime.control));
        runtime.control.active = 1;
        runtime.control.final_id = state->selection.current;
        runtime.control.current_id = state->selection.current;
        runtime.control.confirmed_at = monotonic_ms();
        runtime.control.ids[0] = state->selection.current;
        runtime.control.count = 1;
        set_auto_mode(0);
        set_manual_target(0);
        reset_attempts(state);
        log_line("INFO", "Control started. Final champion #%d was captured from the current selection.", runtime.control.final_id);
        publish_control();
        control_update(state, config, monotonic_ms());
        return 1;
    }
    if (command->type == BENCH_UI_CONTROL_ADD || command->type == BENCH_UI_CONTROL_SET_FINAL) {
        ControlState *control = &runtime.control;
        int select_final = command->type == BENCH_UI_CONTROL_SET_FINAL;
        int index;
        if (!control->active || command->generation != runtime.generation ||
            !state->selection.active || !state->selection.bench_enabled || command->champion_id <= 0 ||
            (command->champion_id != control->current_id &&
             !selection_has_champion(&state->selection, command->champion_id))) return 0;
        index = control_index(command->champion_id);
        if (index >= 0 && (!select_final || control->final_id == command->champion_id)) return 0;
        if (index < 0) {
            if (control->count >= BENCH_UI_MAX_CHAMPIONS) {
                log_line("WARN", "Control list is full; champion #%d was not added.", command->champion_id);
                return 0;
            }
            control->ids[control->count++] = command->champion_id;
            log_line("INFO", "Control added champion #%d (list size %d).", command->champion_id, control->count);
        }
        if (select_final) {
            control->final_id = command->champion_id;
            control->held = 0;
            if (control->finishing) {
                control->target_id = 0;
                control->next_step_at = 0;
                reset_attempts(state);
            }
            log_line("INFO", "Control final champion changed to #%d.", control->final_id);
        }
        control_update(state, config, monotonic_ms());
        sync_attempt_target(state, config);
        publish_control();
        return 1;
    }
    if (command->type == BENCH_UI_TOGGLE_AUTO) {
        if (runtime.control.active) return 0;
        set_auto_mode(!runtime.auto_mode);
        set_manual_target(0);
        state->best_rank = champion_rank(config, state->selection.current);
        reset_attempts(state);
        sync_attempt_target(state, config);
        log_line("INFO", "Auto mode %s.", runtime.auto_mode ? "ON" : "OFF");
        return 1;
    }
    if (command->type != BENCH_UI_MANUAL_CLICK || runtime.control.active || runtime.auto_mode ||
        command->generation != runtime.generation || !state->selection.active ||
        !state->selection.bench_enabled || command->champion_id <= 0 ||
        (command->champion_id != state->selection.current &&
         !selection_has_champion(&state->selection, command->champion_id))) return 0;
    set_manual_target(command->champion_id == state->selection.current ? 0 : command->champion_id);
    reset_attempts(state);
    sync_attempt_target(state, config);
    if (runtime.manual_target)
        log_line("INFO", "Manual click reserved champion #%d.", runtime.manual_target);
    else log_line("INFO", "Clicked champion #%d is already selected.", command->champion_id);
    return 1;
}

static int refresh_selection(Rest *rest, PickState *state, const Config *config);

static int drain_ui_commands(PickState *state, const Config *config, Rest *rest) {
    BenchUiCommand command;
    int changed = 0;
    if (!runtime.ui_started) return 0;
    while (bench_ui_pop_command(&command)) {
        if (rest && command.type == BENCH_UI_CONTROL_START && !runtime.control.active &&
            command.generation == runtime.generation && state->selection.active &&
            !refresh_selection(rest, state, config)) return -1;
        if (apply_ui_command(state, config, &command)) changed = 1;
    }
    return changed;
}

static void update_selection(PickState *state, const Selection *selection, const Config *config) {
    int current_rank;
    if (!selection->active) {
        if (state->selection.active || runtime.manual_target || runtime.control.active) {
            log_line("INFO", "Champion selection ended.");
            invalidate_session();
        }
        reset_pick_state(state);
        publish_selection(NULL);
        return;
    }
    if (!state->selection.active) {
        invalidate_session();
        log_line("INFO", "Champion selection detected.");
    }
    current_rank = champion_rank(config, selection->current);
    if (runtime.auto_mode && current_rank < config->champion_count && current_rank < state->best_rank) {
        state->best_rank = current_rank;
        log_line("INFO", "Holding champion #%d (priority %d/%d).",
            selection->current, current_rank + 1, config->champion_count);
    }
    if (runtime.manual_target && selection->current == runtime.manual_target) {
        log_line("INFO", "Manual target champion #%d is selected.", runtime.manual_target);
        set_manual_target(0);
    }
    state->selection = *selection;
    control_update(state, config, monotonic_ms());
    sync_attempt_target(state, config);
    publish_selection(selection);
}

static int refresh_selection(Rest *rest, PickState *state, const Config *config) {
    Selection selection;
    int status = rest_request(rest, L"GET", L"/lol-champ-select/v1/session", &response_body);
    if (status == 404) {
        memset(&selection, 0, sizeof(selection));
        update_selection(state, &selection, config);
        return 1;
    }
    if (status != 200) {
        log_line("WARN", "Session read failed (HTTP %d); reconnecting.", status);
        return 0;
    }
    if (!json_parse(&document, response_body.data) ||
        !parse_selection(&document, 0, config, &selection)) {
        log_line("WARN", "Unrecognized selection data; reconnecting.");
        return 0;
    }
    if (selection.active && runtime.control.active) {
        ULONGLONG now = monotonic_ms();
        control_observe_current(selection.current, runtime.control.confirmed_at, now);
    }
    update_selection(state, &selection, config);
    return 1;
}

static int process_ui_commands(Rest *rest, PickState *state, const Config *config) {
    int changed = drain_ui_commands(state, config, rest);
    return changed >= 0 && (!changed || refresh_selection(rest, state, config));
}

static void attempt_pick(Rest *rest, PickState *state, const Config *config) {
    wchar_t path[160];
    int status, target;
    ULONGLONG now = monotonic_ms(), sent_at;
    control_update(state, config, now);
    sync_attempt_target(state, config);
    target = state->attempted_target;
    if (!target || now < state->next_attempt || now < state->rate_limit_until || stopping()) return;
    if (runtime.control.active) runtime.control.target_id = target;
    swprintf(path, sizeof(path) / sizeof(path[0]),
        L"/lol-champ-select/v1/session/bench/swap/%d", target);
    if (state->attempts < UINT_MAX) ++state->attempts;
    sent_at = monotonic_ms();
    status = rest_request(rest, L"POST", path, NULL);
    now = monotonic_ms();
    /* Integer milliseconds are floored; one extra millisecond guarantees at least two real seconds. */
    if (status == 429) state->rate_limit_until = now + 2001;
    state->next_attempt = now + config->retry_ms;
    if (state->next_attempt < state->rate_limit_until) state->next_attempt = state->rate_limit_until;
    if (status >= 200 && status < 300) {
        if (runtime.control.active) {
            log_line("SUCCESS", "Control selected champion #%d (HTTP %d, attempt %u).", target, status, state->attempts);
            state->selection.current = target;
            control_step_succeeded(target, sent_at, now);
            control_update(state, config, now);
        } else if (runtime.auto_mode) {
            int rank = champion_rank(config, target);
            state->best_rank = rank;
            log_line("SUCCESS", "Selected champion #%d (priority %d/%d, HTTP %d, attempt %u).",
                target, rank + 1, config->champion_count, status, state->attempts);
        } else {
            log_line("SUCCESS", "Selected manual champion #%d (HTTP %d, attempt %u).",
                target, status, state->attempts);
            set_manual_target(0);
        }
        state->selection.current = target;
        sync_attempt_target(state, config);
        publish_selection(&state->selection);
    } else {
        if (runtime.control.active) {
            int index = control_index(target);
            if (index >= 0) runtime.control.retry_after[index] = now + config->retry_ms;
        }
        if (state->attempts == 1 || state->last_status != status || state->attempts % 25 == 0)
            log_line("WARN", "Swap #%d rejected/failed (HTTP %d, attempt %u); retrying while the target is available.",
                target, status, state->attempts);
        state->last_status = status;
    }
}

static ULONGLONG next_wake_at(const PickState *state, const Config *config,
                              ULONGLONG now, ULONGLONG next_refresh) {
    ULONGLONG due = next_refresh;
    if (desired_target(state, config)) {
        ULONGLONG attempt_at = state->next_attempt > now ? state->next_attempt : now;
        if (attempt_at < state->rate_limit_until) attempt_at = state->rate_limit_until;
        if (attempt_at < due) due = attempt_at;
    }
    if (runtime.control.active && !runtime.control.held) {
        if (runtime.control.target_id && runtime.control.next_step_at > now) {
            ULONGLONG attempt_at = runtime.control.next_step_at;
            if (attempt_at < state->rate_limit_until) attempt_at = state->rate_limit_until;
            if (attempt_at < due) due = attempt_at;
        }
        if (!runtime.control.finishing && state->selection.finalization && state->selection.deadline_known) {
            ULONGLONG cutoff = state->selection.phase_deadline > config->control_finish_before_ms ?
                state->selection.phase_deadline - config->control_finish_before_ms : 0;
            if (cutoff > now && cutoff < due) due = cutoff;
        }
    }
    return due;
}

static int monitor(Rest *rest, WebSocket *socket, const Config *config) {
    Buffer *message = &socket->message;
    PickState state;
    HANDLE events[3] = {stop_event, bench_ui_command_event(), socket->ready};
    ULONGLONG next_refresh;
    reset_pick_state(&state);
    message->length = 0;
    if (!socket_receive_more(socket)) return 0;
    if (!refresh_selection(rest, &state, config)) return 0;
    if (!process_ui_commands(rest, &state, config)) return 0;
    attempt_pick(rest, &state, config);
    next_refresh = monotonic_ms() + 2000;
    while (!stopping()) {
        ULONGLONG now = monotonic_ms(), due;
        DWORD wait_result;
        control_update(&state, config, now);
        sync_attempt_target(&state, config);
        due = next_wake_at(&state, config, now, next_refresh);
        wait_result = WaitForMultipleObjects(3, events, FALSE,
            bounded_wait(now >= due ? 0 : (DWORD)(due - now)));
        if (wait_result == WAIT_OBJECT_0 || stopping()) break;
        if (wait_result == WAIT_OBJECT_0 + 1) {
            if (!process_ui_commands(rest, &state, config)) return 0;
            attempt_pick(rest, &state, config);
        } else if (wait_result == WAIT_OBJECT_0 + 2) {
            int root = -1, kind;
            Selection selection;
            if (socket->error) {
                log_line("WARN", "WebSocket receive failed (Windows %lu).", socket->error);
                return 0;
            }
            if (socket->type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) return 0;
            if (socket->type != WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE &&
                socket->type != WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE) return 0;
            message->length += socket->received;
            if (socket->type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
                message->data[message->length] = '\0';
                kind = decode_event(&document, message->data, &root);
                if (kind == 1 && parse_selection(&document, root, config, &selection))
                    update_selection(&state, &selection, config);
                else if (kind == 2) {
                    memset(&selection, 0, sizeof(selection));
                    update_selection(&state, &selection, config);
                } else if (kind < 0) log_line("WARN", "Ignored malformed WebSocket event (%zu bytes, parser error %d).",
                    message->length, document.parse_error);
                message->length = 0;
                if (!process_ui_commands(rest, &state, config)) return 0;
                attempt_pick(rest, &state, config);
            }
            if (!socket_receive_more(socket)) return 0;
        } else if (wait_result == WAIT_TIMEOUT) {
            /* A swap deadline/retry must not pay for an unrelated heartbeat
             * GET first. WebSocket events still update the snapshot promptly. */
            if (monotonic_ms() >= next_refresh) {
                if (!refresh_selection(rest, &state, config)) return 0;
                next_refresh = monotonic_ms() + 2000;
            }
            if (!process_ui_commands(rest, &state, config)) return 0;
            attempt_pick(rest, &state, config);
        } else return 0;
    }
    return 1;
}

static void wait_for_client(const Config *config) {
    HANDLE events[2] = {stop_event, bench_ui_command_event()};
    PickState inactive;
    ULONGLONG until = monotonic_ms() + config->reconnect_ms;
    reset_pick_state(&inactive);
    while (!stopping()) {
        ULONGLONG now = monotonic_ms();
        DWORD result;
        if (now >= until) break;
        result = WaitForMultipleObjects(2, events, FALSE, bounded_wait((DWORD)(until - now)));
        if (result != WAIT_OBJECT_0 + 1) break;
        drain_ui_commands(&inactive, config, NULL);
    }
}

static int self_test(void) {
    Selection selection;
    Config config = {0};
    int root = -1, failed = 0, tests = 0;
    static const char modern[] = "{\"localPlayerCellId\":2,\"myTeam\":[{\"cellId\":1,\"championId\":103},{\"cellId\":2,\"championId\":99}],\"benchEnabled\":true,\"benchChampions\":[{\"championId\":103,\"isPriority\":false}],\"timer\":{\"phase\":\"FINALIZATION\"}}";
    static const char legacy[] = "{\"localPlayerCellId\":0,\"myTeam\":[{\"cellId\":0,\"championId\":99}],\"benchEnabled\":true,\"benchChampionIds\":[103]}";
    static const char cards[] = "{\"localPlayerCellId\":0,\"myTeam\":[{\"cellId\":0,\"championId\":99}],\"benchEnabled\":true,\"benchChampions\":[{\"championId\":103}],\"allowSubsetChampionPicks\":true,\"timer\":{\"phase\":\"BAN_PICK\"}}";
#define CHECK(condition) do { ++tests; if (!(condition)) { ++failed; printf("FAIL line %d\n", __LINE__); } } while (0)
    config.champion_ids[0] = 103;
    config.champion_count = 1;
    CHECK(json_parse(&document, modern) && parse_selection(&document, 0, &config, &selection) &&
        selection.active && selection.candidate_rank == 0 && selection.allowed && selection.bench_visible && selection.current == 99);
    CHECK(json_parse(&document, legacy) && parse_selection(&document, 0, &config, &selection) && selection.candidate_rank == 0);
    CHECK(json_parse(&document, cards) && parse_selection(&document, 0, &config, &selection) &&
        !selection.allowed && selection.bench_enabled && selection.bench_visible);
    CHECK(json_parse(&document, "{\"localPlayerCellId\":0,\"myTeam\":[{\"cellId\":0,\"championId\":99}],\"benchEnabled\":true,\"benchChampions\":[{\"championId\":103},{\"championId\":0},{},{\"championId\":235}],\"timer\":{\"phase\":\"FINALIZATION\"}}") &&
        parse_selection(&document, 0, &config, &selection) && selection.bench_count == 4 &&
        selection.bench_ids[0] == 103 && selection.bench_ids[1] == 0 && selection.bench_ids[2] == 0 &&
        selection.bench_ids[3] == 235 && selection.candidate_rank == 0 && selection.bench_visible);
    CHECK(json_parse(&document, "{\"localPlayerCellId\":0,\"myTeam\":[{\"cellId\":0,\"championId\":99}],\"benchEnabled\":true,\"benchChampionIds\":[103,0,null,235],\"timer\":{\"phase\":\"FINALIZATION\"}}") &&
        parse_selection(&document, 0, &config, &selection) && selection.bench_count == 4 &&
        selection.bench_ids[0] == 103 && selection.bench_ids[1] == 0 && selection.bench_ids[2] == 0 &&
        selection.bench_ids[3] == 235 && selection.candidate_rank == 0 && selection.bench_visible);
    CHECK(json_parse(&document, "{\"localPlayerCellId\":0,\"myTeam\":[{\"cellId\":0,\"championId\":99}],\"benchEnabled\":true,\"benchChampions\":[{\"championId\":103}],\"allowSubsetChampionPicks\":true,\"timer\":{\"phase\":\"GAME_STARTING\"}}") &&
        parse_selection(&document, 0, &config, &selection) && selection.bench_enabled && !selection.bench_visible);
    CHECK(json_parse(&document, "{\"localPlayerCellId\":0,\"myTeam\":[{\"cellId\":0,\"championId\":99}],\"benchEnabled\":true,\"benchChampions\":[{\"championId\":103}],\"allowSubsetChampionPicks\":false,\"timer\":{\"phase\":\"BAN_PICK\"}}") &&
        parse_selection(&document, 0, &config, &selection) && selection.bench_enabled && !selection.bench_visible);
    config.champion_ids[0] = 157;
    CHECK(json_parse(&document, modern) && parse_selection(&document, 0, &config, &selection) && selection.candidate_rank == 1);
    {
        char list[] = "103, 99,81", duplicate[] = "103,99,103", empty[] = "103,", negative[] = "-1,103";
        char single[] = "103", old_multiple[] = "103,99";
        CHECK(parse_champions(list, 1, &config) && config.champion_count == 3 &&
            config.champion_ids[0] == 103 && config.champion_ids[1] == 99 && config.champion_ids[2] == 81);
        CHECK(champion_rank(&config, 103) == 0 && champion_rank(&config, 81) == 2 && champion_rank(&config, 157) == 3);
        CHECK(json_parse(&document, "{\"localPlayerCellId\":0,\"myTeam\":[{\"cellId\":0,\"championId\":157}],\"benchChampions\":[{\"championId\":81},{\"championId\":99},{\"championId\":103}]}") &&
            parse_selection(&document, 0, &config, &selection) && selection.candidate_rank == 0);
        CHECK(!parse_champions(duplicate, 1, &config));
        CHECK(!parse_champions(empty, 1, &config));
        CHECK(!parse_champions(negative, 1, &config));
        CHECK(parse_champions(single, 0, &config) && config.champion_count == 1);
        CHECK(!parse_champions(old_multiple, 0, &config));
    }
    CHECK(!json_parse(&document, "{\"benchChampions\":["));
    CHECK(!json_parse(&document, "{} {}"));
    CHECK(decode_event(&document, "[8,\"OnJsonApiEvent\",{\"uri\":\"/lol-champ-select/v1/session\",\"eventType\":\"Delete\",\"data\":null}]", &root) == 2);
    CHECK(decode_event(&document, "[8,\"OnJsonApiEvent\",{\"uri\":\"/other\",\"data\":{}}]", &root) == 0);
    CHECK(decode_event(&document, " \r\n", &root) == 0);
    {
        Credentials credentials = {12345, "secret"};
        wchar_t auth[512];
        auth_header(&credentials, auth, 512);
        CHECK(wcscmp(auth, L"Authorization: Basic cmlvdDpzZWNyZXQ=\r\n") == 0);
    }
    {
        PickState state;
        BenchUiCommand command;
        Selection inactive = {0};
        char list[] = "103,99,81";
        unsigned long generation;
        CHECK(parse_champions(list, 1, &config));
        reset_pick_state(&state);
        state.selection.active = 1;
        state.selection.allowed = 1;
        state.selection.bench_enabled = 1;
        state.selection.current = 157;
        state.selection.candidate_rank = 0;
        state.selection.bench_count = 2;
        state.selection.bench_ids[0] = 103;
        state.selection.bench_ids[1] = 235;
        memset(&runtime, 0, sizeof(runtime));
        runtime.auto_mode = 1;
        runtime.generation = 42;
        CHECK(desired_target(&state, &config) == 103);
        command.type = BENCH_UI_TOGGLE_AUTO;
        command.champion_id = 0;
        command.generation = runtime.generation;
        CHECK(apply_ui_command(&state, &config, &command) && !runtime.auto_mode && !desired_target(&state, &config));
        command.type = BENCH_UI_MANUAL_CLICK;
        command.champion_id = 235;
        CHECK(apply_ui_command(&state, &config, &command) && desired_target(&state, &config) == 235);
        state.selection.allowed = 0;
        state.selection.bench_visible = 0;
        state.attempts = 1000;
        CHECK(desired_target(&state, &config) == 235); /* UI visibility must not cancel an existing manual reservation. */
        command.generation = runtime.generation - 1;
        command.champion_id = 103;
        CHECK(!apply_ui_command(&state, &config, &command) && runtime.manual_target == 235);
        command.generation = runtime.generation;
        state.rate_limit_until = 12345;
        CHECK(apply_ui_command(&state, &config, &command) && runtime.manual_target == 103 &&
            state.next_attempt == state.rate_limit_until);
        state.selection.current = 103;
        CHECK(apply_ui_command(&state, &config, &command) && !runtime.manual_target && !desired_target(&state, &config));
        state.selection.current = 81;
        state.selection.allowed = 1;
        command.type = BENCH_UI_TOGGLE_AUTO;
        CHECK(apply_ui_command(&state, &config, &command) && runtime.auto_mode &&
            state.best_rank == 2 && desired_target(&state, &config) == 103);
        command.type = BENCH_UI_MANUAL_CLICK;
        command.champion_id = 235;
        CHECK(!apply_ui_command(&state, &config, &command) && !runtime.manual_target);
        runtime.auto_mode = 0;
        runtime.manual_target = 235;
        generation = runtime.generation;
        update_selection(&state, &inactive, &config);
        CHECK(runtime.generation != generation && !runtime.manual_target && !state.selection.active);
        CHECK(!apply_ui_command(&state, &config, &command));
        runtime.manual_target = 235;
        invalidate_session();
        CHECK(!runtime.manual_target && !runtime.auto_mode);
        memset(&runtime, 0, sizeof(runtime));
    }
    {
        char timed[512];
        ULONGLONG now = monotonic_ms();
        snprintf(timed, sizeof(timed), "{\"localPlayerCellId\":0,\"myTeam\":[{\"cellId\":0,\"championId\":157}],\"benchEnabled\":true,\"benchChampions\":[],\"timer\":{\"phase\":\"FINALIZATION\",\"adjustedTimeLeftInPhase\":9000,\"internalNowInEpochMs\":%.0f}}", epoch_milliseconds() - 2000.0);
        CHECK(json_parse(&document, timed) && parse_selection(&document, 0, &config, &selection) &&
            selection.deadline_known && selection.phase_deadline >= now + 6000 && selection.phase_deadline <= now + 7100);
        CHECK(json_parse(&document, modern) && parse_selection(&document, 0, &config, &selection) &&
            selection.finalization && !selection.deadline_known);
    }
    {
        PickState state;
        BenchUiCommand command = {BENCH_UI_CONTROL_START, 0, 700};
        ULONGLONG now;
        int count;
        config.control_champion_period_ms = 2950;
        config.control_finish_before_ms = 1000;
        memset(&runtime, 0, sizeof(runtime));
        runtime.auto_mode = 1;
        runtime.generation = 700;
        reset_pick_state(&state);
        state.selection.active = state.selection.bench_enabled = state.selection.allowed = 1;
        state.selection.current = 157;
        state.selection.bench_count = 4;
        state.selection.bench_ids[0] = 235;
        state.selection.bench_ids[1] = 8;
        state.selection.bench_ids[2] = 99;
        state.selection.bench_ids[3] = 157;
        CHECK(apply_ui_command(&state, &config, &command) && runtime.control.active &&
            runtime.control.final_id == 157 && runtime.control.count == 1 && runtime.control.ids[0] == 157 &&
            !runtime.auto_mode && !desired_target(&state, &config));
        state.selection.current = 235;
        CHECK(!apply_ui_command(&state, &config, &command) && runtime.control.final_id == 157);
        state.selection.current = 157;
        command.type = BENCH_UI_TOGGLE_AUTO;
        CHECK(!apply_ui_command(&state, &config, &command) && !runtime.auto_mode);
        command.type = BENCH_UI_MANUAL_CLICK;
        command.champion_id = 235;
        CHECK(!apply_ui_command(&state, &config, &command) && !runtime.manual_target);
        command.type = BENCH_UI_CONTROL_ADD;
        CHECK(apply_ui_command(&state, &config, &command) && runtime.control.count == 2 &&
            runtime.control.target_id == 235 && desired_target(&state, &config) == 235);
        CHECK(!apply_ui_command(&state, &config, &command) && runtime.control.count == 2);
        runtime.control.target_id = 235;
        state.attempts = 3;
        command.champion_id = 8;
        CHECK(apply_ui_command(&state, &config, &command) && runtime.control.count == 3 &&
            runtime.control.ids[2] == 8 && runtime.control.target_id == 235 && desired_target(&state, &config) == 235);
        state.selection.current = 235;
        now = monotonic_ms();
        control_step_succeeded(235, now, now);
        control_update(&state, &config, now);
        CHECK(runtime.control.current_id == 235 && runtime.control.release_known[0] &&
            runtime.control.released_at[0] == now && runtime.control.target_id == 8 &&
            runtime.control.next_step_at > now && runtime.control.next_step_at < now + 2950);
        {
            ULONGLONG original_due = control_member_due(&config, 0);
            Selection stale = state.selection;
            command.champion_id = 99;
            CHECK(apply_ui_command(&state, &config, &command) &&
                runtime.control.released_at[0] == now && control_member_due(&config, 0) == original_due);
            stale.current = 157;
            update_selection(&state, &stale, &config);
            CHECK(runtime.control.current_id == 235 && runtime.control.release_known[0] &&
                runtime.control.released_at[0] == now);
        }
        state.selection.current = 235;
        runtime.control.released_at[0] = now - 2950;
        runtime.control.retry_after[0] = now + 100;
        runtime.control.release_known[2] = 1;
        runtime.control.released_at[2] = now - 2950 + 20;
        control_update(&state, &config, now);
        CHECK(runtime.control.target_id == 8 && runtime.control.next_step_at < runtime.control.retry_after[0]);
        runtime.control.released_at[2] = now - 2951;
        state.selection.bench_count = 1;
        state.selection.bench_ids[0] = 8;
        control_update(&state, &config, monotonic_ms());
        CHECK(runtime.control.count == 4 && runtime.control.ids[1] == 235 && desired_target(&state, &config) == 8);
        state.rate_limit_until = 12345;
        command.type = BENCH_UI_CONTROL_STOP;
        CHECK(apply_ui_command(&state, &config, &command) && !runtime.control.active &&
            !runtime.control.count && !runtime.control.final_id && !runtime.control.target_id &&
            !runtime.manual_target && !runtime.auto_mode && !state.attempted_target && state.rate_limit_until == 12345);
        state.selection.current = 8;
        state.selection.bench_count = 4;
        state.selection.bench_ids[0] = 235;
        state.selection.bench_ids[1] = 8;
        state.selection.bench_ids[2] = 99;
        state.selection.bench_ids[3] = 157;
        command.type = BENCH_UI_CONTROL_START;
        CHECK(apply_ui_command(&state, &config, &command) && runtime.control.final_id == 8);
        command.type = BENCH_UI_CONTROL_ADD;
        command.champion_id = 235;
        CHECK(apply_ui_command(&state, &config, &command));
        command.generation = 699;
        command.champion_id = 99;
        CHECK(!apply_ui_command(&state, &config, &command) && runtime.control.count == 2);
        command.generation = 700;
        state.selection.finalization = 1;
        state.selection.deadline_known = 0;
        now = monotonic_ms();
        control_update(&state, &config, now);
        CHECK(!runtime.control.finishing && desired_target(&state, &config) == 235);
        state.selection.deadline_known = 1;
        state.selection.phase_deadline = now + 1001;
        control_update(&state, &config, now);
        CHECK(!runtime.control.finishing);
        control_update(&state, &config, now + 1);
        CHECK(runtime.control.active && runtime.control.finishing && runtime.control.held &&
            !desired_target(&state, &config));
        count = runtime.control.count;
        CHECK(apply_ui_command(&state, &config, &command) && runtime.control.count == count + 1 &&
            runtime.control.final_id == 8 && runtime.control.held && !desired_target(&state, &config));
        command.type = BENCH_UI_CONTROL_STOP;
        CHECK(apply_ui_command(&state, &config, &command));
        state.selection.current = 157;
        state.selection.deadline_known = 0;
        command.type = BENCH_UI_CONTROL_START;
        CHECK(apply_ui_command(&state, &config, &command));
        command.type = BENCH_UI_CONTROL_ADD;
        command.champion_id = 235;
        CHECK(apply_ui_command(&state, &config, &command));
        state.selection.current = 235;
        control_observe_current(235, monotonic_ms(), monotonic_ms());
        state.selection.bench_count = 2;
        state.selection.bench_ids[0] = 8;
        state.selection.bench_ids[1] = 99;
        state.selection.deadline_known = 1;
        state.selection.phase_deadline = monotonic_ms() + 1000;
        control_update(&state, &config, monotonic_ms());
        CHECK(runtime.control.finishing && !runtime.control.held && !desired_target(&state, &config));
        state.selection.bench_ids[state.selection.bench_count++] = 157;
        CHECK(desired_target(&state, &config) == 157);
        state.selection.current = 157;
        control_observe_current(157, monotonic_ms(), monotonic_ms());
        control_update(&state, &config, monotonic_ms());
        CHECK(runtime.control.active && runtime.control.held && !desired_target(&state, &config));
        invalidate_session();
        CHECK(!runtime.control.active && !runtime.control.count && !runtime.control.final_id && !runtime.auto_mode);
        command.generation = runtime.generation;
        command.type = BENCH_UI_CONTROL_START;
        state.selection.deadline_known = 0;
        CHECK(apply_ui_command(&state, &config, &command));
        state.selection.current = 235;
        control_observe_current(235, monotonic_ms(), monotonic_ms());
        state.selection.game_starting = 1;
        control_update(&state, &config, monotonic_ms());
        CHECK(runtime.control.finishing && !runtime.control.held && desired_target(&state, &config) == 157);
        invalidate_session();
        memset(&runtime, 0, sizeof(runtime));
    }
    {
        PickState state;
        BenchUiCommand command = {BENCH_UI_CONTROL_SET_FINAL, 235, 900};
        ULONGLONG now = monotonic_ms(), original_due;
        int index;
        reset_pick_state(&state);
        memset(&runtime, 0, sizeof(runtime));
        runtime.generation = 900;
        state.selection.active = state.selection.bench_enabled = 1;
        state.selection.current = 157;
        state.selection.bench_count = 2;
        state.selection.bench_ids[0] = 235;
        state.selection.bench_ids[1] = 8;
        CHECK(!apply_ui_command(&state, &config, &command));
        command.type = BENCH_UI_CONTROL_START;
        CHECK(apply_ui_command(&state, &config, &command));
        command.type = BENCH_UI_CONTROL_SET_FINAL;
        CHECK(apply_ui_command(&state, &config, &command) && runtime.control.final_id == 235 &&
            runtime.control.count == 2 && runtime.control.current_id == 157 && !runtime.control.finishing);
        CHECK(!apply_ui_command(&state, &config, &command) && runtime.control.count == 2);
        command.type = BENCH_UI_CONTROL_ADD;
        command.champion_id = 8;
        CHECK(apply_ui_command(&state, &config, &command) && runtime.control.final_id == 235 && runtime.control.count == 3);
        command.type = BENCH_UI_CONTROL_SET_FINAL;
        command.generation = 899;
        CHECK(!apply_ui_command(&state, &config, &command) && runtime.control.final_id == 235);
        command.generation = 900;
        command.champion_id = 999;
        CHECK(!apply_ui_command(&state, &config, &command) && runtime.control.final_id == 235);
        control_step_succeeded(235, now, now);
        control_update(&state, &config, now);
        original_due = control_member_due(&config, 0);
        command.champion_id = 8;
        CHECK(apply_ui_command(&state, &config, &command) && runtime.control.final_id == 8 &&
            runtime.control.count == 3 && control_member_due(&config, 0) == original_due);
        /* Ownership from an acknowledged swap takes precedence over old WS data. */
        state.selection.current = 999;
        state.selection.bench_count = 1;
        state.selection.bench_ids[0] = 8;
        command.champion_id = 235;
        CHECK(apply_ui_command(&state, &config, &command) && runtime.control.final_id == 235);
        command.champion_id = 999;
        CHECK(!apply_ui_command(&state, &config, &command) && runtime.control.final_id == 235);
        runtime.control.finishing = runtime.control.held = 1;
        runtime.control.target_id = 0;
        state.rate_limit_until = now + 2000;
        command.champion_id = 8;
        CHECK(apply_ui_command(&state, &config, &command) && !runtime.control.held &&
            runtime.control.finishing && runtime.control.final_id == 8 && desired_target(&state, &config) == 8 &&
            state.next_attempt == state.rate_limit_until && control_member_due(&config, 0) == original_due);
        control_step_succeeded(8, now, now);
        CHECK(runtime.control.held && runtime.control.current_id == 8 && !desired_target(&state, &config));
        command.champion_id = 235;
        CHECK(!apply_ui_command(&state, &config, &command) && runtime.control.held && runtime.control.final_id == 8);
        state.selection.bench_ids[0] = 235;
        CHECK(apply_ui_command(&state, &config, &command) && !runtime.control.held && desired_target(&state, &config) == 235);
        command.champion_id = 8;
        CHECK(apply_ui_command(&state, &config, &command) && runtime.control.held && !desired_target(&state, &config));
        command.type = BENCH_UI_CONTROL_STOP;
        CHECK(apply_ui_command(&state, &config, &command));
        command.type = BENCH_UI_CONTROL_SET_FINAL;
        CHECK(!apply_ui_command(&state, &config, &command));
        state.selection.current = 157;
        state.selection.bench_count = 2;
        state.selection.bench_ids[0] = 235;
        state.selection.bench_ids[1] = 8;
        command.type = BENCH_UI_CONTROL_START;
        CHECK(apply_ui_command(&state, &config, &command));
        for (index = 1; index < BENCH_UI_MAX_CHAMPIONS; ++index) runtime.control.ids[index] = 1000 + index;
        runtime.control.ids[1] = 235;
        runtime.control.count = BENCH_UI_MAX_CHAMPIONS;
        command.type = BENCH_UI_CONTROL_SET_FINAL;
        command.champion_id = 235;
        CHECK(apply_ui_command(&state, &config, &command) && runtime.control.final_id == 235 &&
            runtime.control.count == BENCH_UI_MAX_CHAMPIONS);
        command.champion_id = 8;
        CHECK(!apply_ui_command(&state, &config, &command) && runtime.control.final_id == 235 &&
            runtime.control.count == BENCH_UI_MAX_CHAMPIONS);
        invalidate_session();
        memset(&runtime, 0, sizeof(runtime));
    }
    {
        PickState state;
        ULONGLONG now = monotonic_ms();
        reset_pick_state(&state);
        memset(&runtime, 0, sizeof(runtime));
        runtime.control.active = 1;
        runtime.control.current_id = 157;
        runtime.control.target_id = 235;
        runtime.control.next_step_at = now + 300;
        state.selection.active = state.selection.bench_enabled = 1;
        state.selection.bench_count = 1;
        state.selection.bench_ids[0] = 235;
        CHECK(next_wake_at(&state, &config, now, now + 2000) == now + 300);
        runtime.control.finishing = 1;
        CHECK(next_wake_at(&state, &config, now, now + 2000) == now + 300);
        state.rate_limit_until = now + 1000;
        CHECK(next_wake_at(&state, &config, now, now + 2000) == now + 1000);
        runtime.control.held = 1;
        CHECK(next_wake_at(&state, &config, now, now + 2000) == now + 2000);
        memset(&runtime, 0, sizeof(runtime));
    }
    CHECK(bench_ui_self_test() == 0);
    printf("Self-test: %d/%d passed.\n", tests - failed, tests);
    return failed ? 1 : 0;
#undef CHECK
}

int wmain(int argc, wchar_t **argv) {
    Config config;
    char priorities[MAX_CHAMPIONS * 12];
    size_t priority_length = 0;
    wchar_t config_path[PATH_CAP], log_path[PATH_CAP], *slash;
    const wchar_t *config_argument = L"config.ini";
    int index, seconds = 0, waiting_logged = 0, headless = 0;
    DWORD length = GetModuleFileNameW(NULL, base_dir, PATH_CAP);
    if (!length || length >= PATH_CAP || !(slash = wcsrchr(base_dir, L'\\'))) return 1;
    *slash = L'\0';
    for (index = 1; index < argc; ++index) {
        if (wcscmp(argv[index], L"--self-test") == 0) {
            int result = self_test();
            free(document.tokens);
            return result;
        }
        if (wcscmp(argv[index], L"--headless") == 0) headless = 1;
        else if (wcscmp(argv[index], L"--config") == 0 && index + 1 < argc) config_argument = argv[++index];
        else if (wcscmp(argv[index], L"--seconds") == 0 && index + 1 < argc) {
            wchar_t *end;
            long value = wcstol(argv[++index], &end, 10);
            if (*end || value < 1 || value > 86400) { fprintf(stderr, "--seconds must be 1..86400\n"); return 1; }
            seconds = (int)value;
        } else {
            puts("Usage: lcu_auto_pick.exe [--config file.ini] [--seconds 1..86400] [--headless] [--self-test]");
            return wcscmp(argv[index], L"--help") == 0 ? 0 : 1;
        }
    }
    if (!make_path(config_argument, config_path) || !load_config(config_path, &config) ||
        !make_path(config.log_file, log_path)) return 1;
    log_stream = _wfopen(log_path, L"ab");
    if (!log_stream) { fprintf(stderr, "Cannot open log file. Check log_file and its parent directory.\n"); return 1; }
    stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!stop_event) { fclose(log_stream); return 1; }
    SetConsoleCtrlHandler(on_console, TRUE);
    runtime.auto_mode = config.auto_mode;
    wcscpy(runtime.config_path, config_path);
    runtime.generation = 1;
    if (!bench_ui_start(stop_event, runtime.auto_mode, headless)) {
        log_line("ERROR", "Could not initialize the bench interface.");
        SetConsoleCtrlHandler(on_console, FALSE);
        CloseHandle(stop_event);
        fclose(log_stream);
        return 1;
    }
    runtime.ui_started = 1;
    publish_selection(NULL);
    if (seconds) deadline = monotonic_ms() + (ULONGLONG)seconds * 1000;
    priorities[0] = '\0';
    for (index = 0; index < config.champion_count; ++index)
        priority_length += (size_t)snprintf(priorities + priority_length, sizeof(priorities) - priority_length,
            "%s%d", index ? "," : "", config.champion_ids[index]);
    log_line("INFO", "Started. Priority IDs [%s], retry %lu ms. Press Ctrl+C to stop.", priorities, config.retry_ms);
    log_line("INFO", "Auto mode %s. %s", runtime.auto_mode ? "ON" : "OFF",
        headless ? "Bench interface disabled (--headless)." : "Use the bench-side toggle to change mode.");
    log_line("INFO", "Dynamic message buffers enabled (no fixed message-size limit).");
    while (!stopping()) {
        Credentials credentials;
        Rest rest;
        WebSocket socket;
        memset(&credentials, 0, sizeof(credentials));
        memset(&rest, 0, sizeof(rest));
        memset(&socket, 0, sizeof(socket));
        if (!discover_credentials(&config, &credentials)) {
            if (!waiting_logged) log_line("INFO", "Waiting for League client / lockfile. Check config.ini if needed.");
            waiting_logged = 1;
            wait_for_client(&config);
            continue;
        }
        waiting_logged = 0;
        if (rest_open(&rest, &credentials) && socket_open(&socket, &credentials, rest.auth)) {
            SecureZeroMemory(&credentials, sizeof(credentials));
            log_line("INFO", "Connected to local LCU. Watching bench events.");
            monitor(&rest, &socket, &config);
        } else if (!stopping()) log_line("WARN", "Could not connect to LCU; retrying.");
        invalidate_session();
        socket_close(&socket);
        rest_close(&rest);
        SecureZeroMemory(&credentials, sizeof(credentials));
        if (!stopping()) {
            log_line("INFO", "Reconnecting to League client.");
            wait_for_client(&config);
        }
    }
    log_line("INFO", "Stopped.");
    SetEvent(stop_event);
    bench_ui_stop();
    runtime.ui_started = 0;
    SetConsoleCtrlHandler(on_console, FALSE);
    CloseHandle(stop_event);
    fclose(log_stream);
    free(response_body.data);
    free(document.tokens);
    return 0;
}
