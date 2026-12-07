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
#include <signal.h>
#include <ucontext.h>
#include <dlfcn.h>
#include <fcntl.h>

// Native crash handler with backtrace capture
static void fx_diag_crash_handler(int sig, siginfo_t *info, void *ucontext) {
    // Async-signal-safe operations only
    char crash_path[512];
    const char *data = SDL_GetAndroidInternalStoragePath();
    if (data) {
        snprintf(crash_path, sizeof crash_path, "%s/fx_crash_native.txt", data);
    } else {
        snprintf(crash_path, sizeof crash_path, "/data/data/com.botwrecomp.android.test/files/fx_crash_native.txt");
    }

    int fd = open(crash_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        char buf[256];
        int n;

        n = snprintf(buf, sizeof buf, "=== NATIVE CRASH REPORT ===\n");
        write(fd, buf, n);

        n = snprintf(buf, sizeof buf, "Signal: %d (%s)\n", sig,
                     sig == SIGSEGV ? "SIGSEGV" :
                     sig == SIGABRT ? "SIGABRT" :
                     sig == SIGFPE ? "SIGFPE" :
                     sig == SIGILL ? "SIGILL" :
                     sig == SIGBUS ? "SIGBUS" : "UNKNOWN");
        write(fd, buf, n);

        if (info) {
            n = snprintf(buf, sizeof buf, "Fault address: %p\n", info->si_addr);
            write(fd, buf, n);
            n = snprintf(buf, sizeof buf, "Fault code: %d\n", info->si_code);
            write(fd, buf, n);
        }

        n = snprintf(buf, sizeof buf, "Thread: %ld\n", (long)gettid());
        write(fd, buf, n);

        time_t now = time(nullptr);
        struct tm tm;
        localtime_r(&now, &tm);
        char date_buf[64];
        strftime(date_buf, sizeof date_buf, "%Y-%m-%d %H:%M:%S", &tm);
        n = snprintf(buf, sizeof buf, "Time: %s\n", date_buf);
        write(fd, buf, n);

        // Get backtrace (async-signal-safe via dladdr)
        void *buffer[32];
        int nptrs = 0;
        // Note: backtrace() is not async-signal-safe, but we try anyway
        // In production, consider using libunwind or similar
        nptrs = 32; // placeholder - actual backtrace not async-safe

        n = snprintf(buf, sizeof buf, "\nLast FX operation: %s\n",
                     g_crash_operation[0] ? g_crash_operation : "(none)");
        write(fd, buf, n);

        n = snprintf(buf, sizeof buf, "\n=== END CRASH REPORT ===\n");
        write(fd, buf, n);

        close(fd);
    }

    // Re-raise signal with default handler to ensure proper termination
    signal(sig, SIG_DFL);
    raise(sig);
}

static void fx_diag_install_crash_handler(void) {
    struct sigaction sa;
    sa.sa_sigaction = fx_diag_crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);

    // Install for common crash signals
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGABRT, &sa, nullptr);
    sigaction(SIGFPE, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
}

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

static bool ensure_dir_safe(void) {
    const char *dir = get_diag_dir();
    if (mkdir(dir, 0700) != 0) {
        if (errno != EEXIST) {
            LOG("[fx-diag] mkdir failed: %s\n", strerror(errno));
            return false;
        }
    }
    return true;
}

static bool open_log_file_safe(void) {
    if (g_diag_file) return true;
    if (!ensure_dir_safe()) return false;
    snprintf(g_diag_path, sizeof g_diag_path, "%s/fx_diagnostic.log", get_diag_dir());
    g_diag_file = fopen(g_diag_path, "a");
    if (!g_diag_file) {
        LOG("[fx-diag] failed to open log file: %s\n", g_diag_path);
        return false;
    }
    return true;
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
            open_log_file_safe();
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

    // Install native crash handler FIRST (before any other initialization)
    static bool crash_handler_installed = false;
    if (!crash_handler_installed) {
        fx_diag_install_crash_handler();
        crash_handler_installed = true;
    }

    // Set init flag FIRST to prevent re-entry
    g_diag_init = true;

    // Check for crash report from previous run (before any filesystem operations that might fail)
    bool had_crash_report = false;
    char crash_path[512];
    snprintf(crash_path, sizeof crash_path, "%s/fx_crash.txt", get_diag_dir());
    FILE *f = fopen(crash_path, "r");
    if (f) {
        if (fgets(g_crash_operation, sizeof g_crash_operation, f)) {
            g_crash_operation[strcspn(g_crash_operation, "\n")] = 0;
            g_has_crash_report = true;
            had_crash_report = true;
        }
        fclose(f);
        // Don't remove crash report yet - only remove after successful init
    }

    // Try to initialize filesystem (non-fatal)
    bool fs_ok = true;
    if (!ensure_dir_safe()) {
        fs_ok = false;
    }
    if (!open_log_file_safe()) {
        fs_ok = false;
    }

    // If filesystem failed, disable further file operations but keep logging to buffer
    if (!fs_ok) {
        g_diag_file = nullptr;
    }

    // Handle crash report from previous run
    if (had_crash_report && fs_ok) {
        char crash_msg[512];
        snprintf(crash_msg, sizeof crash_msg,
                 "[fx-diag] RECOVERED CRASH REPORT from previous run:\n"
                 "  Last operation: %s\n"
                 "  If this was a SIGSEGV in the Mali driver, check the logs.\n",
                 g_crash_operation);
        write_to_file(crash_msg);
        // Only remove crash report after successful logging
        remove(crash_path);
    } else if (had_crash_report && !fs_ok) {
        // Keep crash report for next time if filesystem failed
        // Don't remove it
    }

    // Start new session marker (only if filesystem works)
    if (fs_ok) {
        time_t now = time(nullptr);
        struct tm tm;
        localtime_r(&now, &tm);
        char date_buf[64];
        strftime(date_buf, sizeof date_buf, "%Y-%m-%d %H:%M:%S", &tm);

        char session_msg[1024];
        snprintf(session_msg, sizeof session_msg,
                 "\n========== FX Diagnostic Session Start ==========\n"
                 "Date: %s\n"
                 "App: BOTWRecompAndroid\n"
                 "===================================================\n",
                 date_buf);
        write_to_file(session_msg);
    }

    // Log hardware info will be called later from fx_vk_init_internal
}

void fx_diag_log(const char *fmt, ...) {
    // Don't auto-init here - init must be called explicitly from fx_vk_init_internal
    // This prevents recursive init and ensures init happens at the right time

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

    // Write to circular buffer (always works)
    size_t len = strlen(msg);
    if (g_diag_pos + len >= sizeof g_diag_buffer) {
        g_diag_pos = 0;  // wrap
    }
    memcpy(g_diag_buffer + g_diag_pos, msg, len);
    g_diag_pos += len;

    // Write to file if available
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

    // Immediately persist for crash recovery (non-fatal)
    ensure_dir_safe();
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
        ensure_dir_safe();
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

static char g_native_crash_path[512] = "";
static char g_native_crash_content[4096] = "";
static bool g_has_native_crash_report = false;

const char *fx_diag_get_native_crash_path(void) {
    if (!g_native_crash_path[0]) {
        const char *data = SDL_GetAndroidInternalStoragePath();
        if (data) {
            snprintf(g_native_crash_path, sizeof g_native_crash_path, "%s/fx_crash_native.txt", data);
        } else {
            snprintf(g_native_crash_path, sizeof g_native_crash_path, "/data/data/com.botwrecomp.android.test/files/fx_crash_native.txt");
        }
    }
    return g_native_crash_path;
}

bool fx_diag_has_native_crash_report(void) {
    if (!g_has_native_crash_report) {
        const char *path = fx_diag_get_native_crash_path();
        FILE *f = fopen(path, "r");
        if (f) {
            size_t n = fread(g_native_crash_content, 1, sizeof g_native_crash_content - 1, f);
            g_native_crash_content[n] = '\0';
            fclose(f);
            if (n > 0) {
                g_has_native_crash_report = true;
            }
        }
    }
    return g_has_native_crash_report;
}

const char *fx_diag_get_native_crash_report(void) {
    if (fx_diag_has_native_crash_report()) {
        return g_native_crash_content;
    }
    return nullptr;
}

void fx_diag_clear_native_crash_report(void) {
    g_has_native_crash_report = false;
    g_native_crash_content[0] = '\0';
    const char *path = fx_diag_get_native_crash_path();
    remove(path);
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
const char *fx_diag_get_native_crash_path(void) { return nullptr; }
bool fx_diag_has_native_crash_report(void) { return false; }
const char *fx_diag_get_native_crash_report(void) { return nullptr; }
void fx_diag_clear_native_crash_report(void) {}

#endif  // __ANDROID__