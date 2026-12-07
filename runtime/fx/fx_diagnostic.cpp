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

// Helper function to share a file via Android share sheet
// Returns 0 on success, -1 on failure
int fx_diag_share_file(const char *file_path, const char *subject, const char *body) {
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    if (!env) {
        fx_diag_log("ERROR: JNIEnv is null");
        return -1;
    }

    if (env->PushLocalFrame(16) != 0) {
        fx_diag_log("ERROR: PushLocalFrame failed");
        return -1;
    }

    jobject activity = (jobject)SDL_GetAndroidActivity();
    if (!activity) {
        fx_diag_log("ERROR: activity is null");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jclass contextClass = env->FindClass("android/content/Context");
    if (!contextClass) {
        fx_diag_log("ERROR: Context class not found");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jmethodID getPackageName = env->GetMethodID(contextClass, "getPackageName", "()Ljava/lang/String;");
    if (!getPackageName) {
        fx_diag_log("ERROR: getPackageName method not found");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jobject activityObj = (jobject)SDL_GetAndroidActivity();
    jstring packageName = (jstring)env->CallObjectMethod(activityObj, getPackageName);
    if (!packageName) {
        fx_diag_log("ERROR: getPackageName returned null");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    const char *pkg = env->GetStringUTFChars(packageName, nullptr);
    if (!pkg) {
        fx_diag_log("ERROR: package name string failed");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    char authority[256];
    snprintf(authority, sizeof authority, "%s.fxlogprovider", pkg);
    env->ReleaseStringUTFChars(packageName, pkg);

    jclass fileProviderClass = env->FindClass("androidx/core/content/FileProvider");
    if (!fileProviderClass) {
        fx_diag_log("ERROR: FileProvider class not found");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jmethodID getUriForFile = env->GetStaticMethodID(fileProviderClass, "getUriForFile",
        "(Landroid/content/Context;Ljava/lang/String;Ljava/io/File;)Landroid/net/Uri;");
    if (!getUriForFile) {
        fx_diag_log("ERROR: getUriForFile method not found");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jclass fileClass = env->FindClass("java/io/File");
    if (!fileClass) {
        fx_diag_log("ERROR: file class not found");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jmethodID fileInit = env->GetMethodID(fileClass, "<init>", "(Ljava/lang/String;)V");
    if (!fileInit) {
        fx_diag_log("ERROR: file init method not found");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jstring pathStr = env->NewStringUTF(file_path);
    if (!pathStr) {
        fx_diag_log("ERROR: path string creation failed");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jobject fileObj = env->NewObject(fileClass, fileInit, pathStr);
    if (!fileObj) {
        fx_diag_log("ERROR: file object creation failed");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jobject activityObj = (jobject)SDL_GetAndroidActivity();
    jobject uri = env->CallStaticObjectMethod(fileProviderClass, getUriForFile, activityObj,
                                              env->NewStringUTF(authority), fileObj);
    if (env->ExceptionCheck() || !uri) {
        fx_diag_log("ERROR: URI creation failed");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jclass intentClass = env->FindClass("android/content/Intent");
    if (!intentClass) {
        fx_diag_log("ERROR: Intent class not found");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jmethodID intentInit = env->GetMethodID(intentClass, "<init>", "(Ljava/lang/String;)V");
    if (!intentInit) {
        fx_diag_log("ERROR: Intent init method not found");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jstring actionSend = env->NewStringUTF("android.intent.action.SEND");
    jobject intent = env->NewObject(intentClass, intentInit, actionSend);
    if (!intent) {
        fx_diag_log("ERROR: intent creation failed");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jmethodID putExtra = env->GetMethodID(intentClass, "putExtra",
        "(Ljava/lang/String;Ljava/lang/Object;)Landroid/content/Intent;");
    if (!putExtra) {
        fx_diag_log("ERROR: putExtra method not found");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jstring extraStream = env->NewStringUTF("android.intent.extra.STREAM");
    env->CallObjectMethod(intent, putExtra, extraStream, uri);
    if (env->ExceptionCheck()) {
        fx_diag_log("ERROR: putExtra(STREAM) failed");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jstring mimeType = env->NewStringUTF("text/plain");
    jmethodID setType = env->GetMethodID(intentClass, "setType", "(Ljava/lang/String;)V");
    if (!setType) {
        fx_diag_log("ERROR: setType method not found");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    env->CallObjectMethod(intent, setType, mimeType);
    if (env->ExceptionCheck()) {
        fx_diag_log("ERROR: setType failed");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jstring extraSubject = env->NewStringUTF("android.intent.extra.SUBJECT");
    jstring subjectStr = env->NewStringUTF(subject);
    env->CallObjectMethod(intent, putExtra, extraSubject, subjectStr);
    if (env->ExceptionCheck()) {
        fx_diag_log("ERROR: putExtra(SUBJECT) failed");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jstring extraText = env->NewStringUTF("android.intent.extra.TEXT");
    jstring bodyStr = env->NewStringUTF(body);
    env->CallObjectMethod(intent, putExtra, extraText, bodyStr);
    if (env->ExceptionCheck()) {
        fx_diag_log("ERROR: putExtra(TEXT) failed");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jmethodID addFlags = env->GetMethodID(intentClass, "addFlags", "(I)Landroid/content/Intent;");
    if (!addFlags) {
        fx_diag_log("ERROR: addFlags method not found");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    env->CallObjectMethod(intent, addFlags, 0x00000001 | 0x00000002); // FLAG_GRANT_READ_URI_PERMISSION | FLAG_GRANT_WRITE_URI_PERMISSION
    if (env->ExceptionCheck()) {
        fx_diag_log("ERROR: addFlags failed");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jclass chooserClass = env->FindClass("android/content/Intent");
    if (!chooserClass) {
        fx_diag_log("ERROR: chooser class not found");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jmethodID createChooser = env->GetStaticMethodID(chooserClass, "createChooser",
        "(Landroid/content/Intent;Ljava/lang/CharSequence;)Landroid/content/Intent;");
    if (!createChooser) {
        fx_diag_log("ERROR: createChooser method not found");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jstring chooserTitle = env->NewStringUTF("Share");
    jobject chooser = env->CallStaticObjectMethod(chooserClass, createChooser, intent, nullptr);
    if (!chooser) {
        fx_diag_log("ERROR: createChooser failed");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jclass activityClass = env->FindClass("android/app/Activity");
    if (!activityClass) {
        fx_diag_log("ERROR: Activity class not found");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jmethodID startActivity = env->GetMethodID(activityClass, "startActivity", "(Landroid/content/Intent;)V");
    if (!startActivity) {
        fx_diag_log("ERROR: startActivity method not found");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    jobject activityObj = (jobject)SDL_GetAndroidActivity();
    env->CallVoidMethod(activityObj, startActivity, activityObj);
    if (env->ExceptionCheck()) {
        fx_diag_log("ERROR: startActivity threw exception");
        env->PopLocalFrame(nullptr);
        return -1;
    }

    fx_diag_log("User exported file via share sheet");
    env->PopLocalFrame(nullptr);
    return 0;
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
int fx_diag_share_file(const char *file_path, const char *subject, const char *body) { return -1; }

#endif  // __ANDROID__