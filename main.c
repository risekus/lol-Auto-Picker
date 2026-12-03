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
    wchar_t lockfile[PATH_CAP], log_file[PATH_CAP];
} Config;
typedef struct { int port; char password[256]; } Credentials;
typedef struct { char *data; size_t length, capacity; } Buffer;
typedef struct { const char *text; jsmntok_t *tokens; size_t capacity; int count, parse_error; } Json;
typedef struct {
    int active, candidate_rank, current, allowed, bench_enabled, bench_visible;
    int bench_count, bench_ids[BENCH_UI_MAX_CHAMPIONS];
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
    int auto_mode, manual_target, ui_started;
    unsigned long generation;
} Runtime;

static HANDLE stop_event;
static FILE *log_stream;
static ULONGLONG deadline;
static wchar_t base_dir[PATH_CAP];
static Json document;
static Buffer response_body;
static Runtime runtime;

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
        (deadline && GetTickCount64() >= deadline);
}

static DWORD bounded_wait(DWORD milliseconds) {
    if (deadline) {
        ULONGLONG now = GetTickCount64();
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

static void invalidate_session(void) {
    if (++runtime.generation == 0) ++runtime.generation;
    set_manual_target(0);
    publish_selection(NULL);
}

/* UI commands never perform HTTP calls; the main thread owns this state. */
static int desired_target(const PickState *state, const Config *config) {
    int rank = state->selection.candidate_rank;
    if (!state->selection.active || !state->selection.bench_enabled) return 0;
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

static void sync_attempt_target(PickState *state, const Config *config) {
    int target = desired_target(state, config);
    if (target != state->attempted_target) {
        reset_attempts(state);
        state->attempted_target = target;
    }
}

static int apply_ui_command(PickState *state, const Config *config, const BenchUiCommand *command) {
    if (command->type == BENCH_UI_TOGGLE_AUTO) {
        runtime.auto_mode = !runtime.auto_mode;
        set_manual_target(0);
        state->best_rank = champion_rank(config, state->selection.current);
        reset_attempts(state);
        sync_attempt_target(state, config);
        if (runtime.ui_started) bench_ui_set_mode(runtime.auto_mode);
        log_line("INFO", "Auto mode %s.", runtime.auto_mode ? "ON" : "OFF");
        return 1;
    }
    if (command->type != BENCH_UI_MANUAL_CLICK || runtime.auto_mode ||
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

static int drain_ui_commands(PickState *state, const Config *config) {
    BenchUiCommand command;
    int changed = 0;
    if (!runtime.ui_started) return 0;
    while (bench_ui_pop_command(&command))
        if (apply_ui_command(state, config, &command)) changed = 1;
    return changed;
}

static void update_selection(PickState *state, const Selection *selection, const Config *config) {
    int current_rank;
    if (!selection->active) {
        if (state->selection.active || runtime.manual_target) {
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
    update_selection(state, &selection, config);
    return 1;
}

static void attempt_pick(Rest *rest, PickState *state, const Config *config) {
    wchar_t path[160];
    int status, target;
    ULONGLONG now = GetTickCount64();
    sync_attempt_target(state, config);
    target = state->attempted_target;
    if (!target || now < state->next_attempt || now < state->rate_limit_until || stopping()) return;
    swprintf(path, sizeof(path) / sizeof(path[0]),
        L"/lol-champ-select/v1/session/bench/swap/%d", target);
    if (state->attempts < UINT_MAX) ++state->attempts;
    status = rest_request(rest, L"POST", path, NULL);
    now = GetTickCount64();
    if (status == 429) state->rate_limit_until = now + 2000;
    state->next_attempt = now + config->retry_ms;
    if (state->next_attempt < state->rate_limit_until) state->next_attempt = state->rate_limit_until;
    if (status >= 200 && status < 300) {
        if (runtime.auto_mode) {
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
        if (state->attempts == 1 || state->last_status != status || state->attempts % 25 == 0)
            log_line("WARN", "Swap #%d rejected/failed (HTTP %d, attempt %u); retrying while the target is available.",
                target, status, state->attempts);
        state->last_status = status;
    }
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
    if (drain_ui_commands(&state, config) && !refresh_selection(rest, &state, config)) return 0;
    attempt_pick(rest, &state, config);
    next_refresh = GetTickCount64() + 2000;
    while (!stopping()) {
        ULONGLONG now = GetTickCount64(), due = next_refresh;
        DWORD wait_result;
        int needs_retry = desired_target(&state, config) && (state.attempts > 0 || state.next_attempt > 0);
        if (needs_retry && state.next_attempt < due) due = state.next_attempt;
        wait_result = WaitForMultipleObjects(3, events, FALSE,
            bounded_wait(now >= due ? 0 : (DWORD)(due - now)));
        if (wait_result == WAIT_OBJECT_0 || stopping()) break;
        if (wait_result == WAIT_OBJECT_0 + 1) {
            if (drain_ui_commands(&state, config) && !refresh_selection(rest, &state, config)) return 0;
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
                if (drain_ui_commands(&state, config) && !refresh_selection(rest, &state, config)) return 0;
                attempt_pick(rest, &state, config);
            }
            if (!socket_receive_more(socket)) return 0;
        } else if (wait_result == WAIT_TIMEOUT) {
            if (!refresh_selection(rest, &state, config)) return 0;
            attempt_pick(rest, &state, config);
            next_refresh = GetTickCount64() + 2000;
        } else return 0;
    }
    return 1;
}

static void wait_for_client(const Config *config) {
    HANDLE events[2] = {stop_event, bench_ui_command_event()};
    PickState inactive;
    ULONGLONG until = GetTickCount64() + config->reconnect_ms;
    reset_pick_state(&inactive);
    while (!stopping()) {
        ULONGLONG now = GetTickCount64();
        DWORD result;
        if (now >= until) break;
        result = WaitForMultipleObjects(2, events, FALSE, bounded_wait((DWORD)(until - now)));
        if (result != WAIT_OBJECT_0 + 1) break;
        drain_ui_commands(&inactive, config);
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
    if (seconds) deadline = GetTickCount64() + (ULONGLONG)seconds * 1000;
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
