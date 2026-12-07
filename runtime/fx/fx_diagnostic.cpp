// FX Diagnostic Logging System Implementation
//
// Persistent logs stored in app's private data directory.
// Survives crashes via immediate flush + recovery at next startup.

#ifdef __ANDROID__

#include "fx_diagnostic.h"

#include "../rt.h"
#include "../paths.h"
#include "../platform.h"
#include <SDL3/SDL.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>

namespace {

static char g_diag_buffer[64 * 1024];  // 64 KB circular buffer
static size_t g_diag_pos = 0;
static bool g_diag_init = false;
static FILE *g_diag_file = nullptr;
static char g_diag_path[512] = "";
static char g_crash_operation[256] = "";
static bool g_has_crash_report = false;

// Get the app's private data directory path
static const char *get_diag_dir(void) {
    static char path[512];
    if (!path[0]) {
        const char *data = SDL_GetAndroidInternalStoragePath();
        if (data) {
            snprintf(path, sizeof path, "%s/fx_logs", data);
        } else {
            snprintf(path, sizeof path, "/data/data/com.botwrecomp.android.test/files/fx_logs");
        }
    }
    return path;
}

static void ensure_dir(void) {
    const char *dir = get_diag_dir();
    mkdir(dir, 0700);
}

static void open_log_file(void) {
    if (g_diag_file) return;
    ensure_dir();
    snprintf(g_diag_path, sizeof g_diag_path, "%s/fx_diagnostic.log", get_diag_dir());
    g_diag_file = fopen(g_diag_path, "a");
    if (!g_diag_file) {
        LOG("[fx-diag] failed to open log file: %s\n", g_diag_path);
    }
}

static void write_to_file(const char *msg) {
    if (g_diag_file) {
        fwrite(msg, 1, strlen(msg), g_diag_file);
        fflush(g_diag_file);
    }
}

static void rotate_if_needed(void) {
    if (g_diag_file) {
        long size = ftell(g_diag_file);
        if (size > 256 * 1024) {  // 256 KB max
            fclose(g_diag_file);
            g_diag_file = nullptr;
            char old_path[512];
            snprintf(old_path, sizeof old_path, "%s/fx_diagnostic.log.old", get_diag_dir());
            rename(g_diag_path, old_path);
            open_log_file();
        }
    }
}

static void timestamp(char *buf, size_t sz) {
    time_t t = time(nullptr);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(buf, sz, "%H:%M:%S", &tm);
}

} // namespace

void fx_diag_init(void) {
    if (g_diag_init) return;
    g_diag_init = true;

    ensure_dir();
    open_log_file();

    // Check for crash report from previous run
    char crash_path[512];
    snprintf(crash_path, sizeof crash_path, "%s/fx_crash.txt", get_diag_dir());
    FILE *f = fopen(crash_path, "r");
    if (f) {
        if (fgets(g_crash_operation, sizeof g_crash_operation, f)) {
            g_crash_operation[strcspn(g_crash_operation, "\n")] = 0;
            g_has_crash_report = true;
            char msg[512];
            snprintf(msg, sizeof msg,
                     "[fx-diag] RECOVERED CRASH REPORT from previous run:\n"
                     "  Last operation: %s\n"
                     "  If this was a SIGSEGV in the Mali driver, check the logs.\n",
                     g_crash_operation);
            write_to_file(msg);
        }
        fclose(f);
        remove(crash_path);  // consume the crash report
    }

    // Start new session marker
    char msg[1024];
    time_t now = time(nullptr);
    struct tm tm;
    localtime_r(&now, &tm);
    char date_buf[64];
    strftime(date_buf, sizeof date_buf, "%Y-%m-%d %H:%M:%S", &tm);

    snprintf(msg, sizeof msg,
             "\n========== FX Diagnostic Session Start ==========\n"
             "Date: %s\n"
             "App: BOTWRecompAndroid\n"
             "===================================================\n",
             date_buf);
    write_to_file(msg);

    // Log hardware info
    fx_diag_log_hw_info();
}

void fx_diag_log(const char *fmt, ...) {
    if (!g_diag_init) fx_diag_init();

    va_list ap;
    va_start(ap, fmt);

    char ts[16];
    timestamp(ts, sizeof ts);

    char msg[1024];
    int n = snprintf(msg, sizeof msg, "[%s] ", ts);
    if (n > 0 && n < (int)sizeof msg) {
        vsnprintf(msg + n, sizeof msg - n, fmt, ap);
    }
    va_end(ap);

    // Write to circular buffer
    size_t len = strlen(msg);
    if (g_diag_pos + len >= sizeof g_diag_buffer) {
        g_diag_pos = 0;  // wrap
    }
    memcpy(g_diag_buffer + g_diag_pos, msg, len);
    g_diag_pos += len;

    // Write to file
    write_to_file(msg);
    rotate_if_needed();
}

void fx_diag_log_hw_info(void) {
    // This will be called from fx_vk_init_internal after device is available
    // Just log a placeholder; actual info logged from fx_vk.cpp
    fx_diag_log("FX Diagnostic system initialized\n");
}

void fx_diag_mark_operation(const char *operation) {
    if (!operation) return;
    strncpy(g_crash_operation, operation, sizeof g_crash_operation - 1);
    g_crash_operation[sizeof g_crash_operation - 1] = 0;

    // Immediately persist for crash recovery
    ensure_dir();
    char crash_path[512];
    snprintf(crash_path, sizeof crash_path, "%s/fx_crash.txt", get_diag_dir());
    FILE *f = fopen(crash_path, "w");
    if (f) {
        fprintf(f, "%s\n", g_crash_operation);
        fclose(f);
    }
}

void fx_diag_flush(void) {
    if (g_diag_file) {
        fflush(g_diag_file);
    }
}

const char *fx_diag_get_log_path(void) {
    if (!g_diag_path[0]) {
        ensure_dir();
        snprintf(g_diag_path, sizeof g_diag_path, "%s/fx_diagnostic.log", get_diag_dir());
    }
    return g_diag_path;
}

bool fx_diag_has_crash_report(void) {
    return g_has_crash_report;
}

const char *fx_diag_get_crash_report(void) {
    return g_has_crash_report ? g_crash_operation : nullptr;
}

void fx_diag_clear_crash_report(void) {
    g_has_crash_report = false;
    g_crash_operation[0] = 0;
}

#else  // !__ANDROID__

#include "fx_diagnostic.h"

void fx_diag_init(void) {}
void fx_diag_log(const char *fmt, ...) {}
void fx_diag_log_hw_info(void) {}
void fx_diag_mark_operation(const char *operation) {}
void fx_diag_flush(void) {}
const char *fx_diag_get_log_path(void) { return nullptr; }
bool fx_diag_has_crash_report(void) { return false; }
const char *fx_diag_get_crash_report(void) { return nullptr; }
void fx_diag_clear_crash_report(void) {}

#endif  // __ANDROID__