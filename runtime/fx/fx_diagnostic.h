// FX Diagnostic Logging System
//
// Persistent, exportable logs for the ReShade FX engine on Android.
// No root, no ADB required. Uses app's private storage and Android sharing.

#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Initialize the diagnostic system. Call once at startup.
void fx_diag_init(void);

// Log an FX event (compilation, resource creation, execution, etc.)
void fx_diag_log(const char *fmt, ...);

// Log Vulkan/hardware capabilities (called once during init)
void fx_diag_log_hw_info(void);

// Mark the current FX operation for crash recovery
// If the process crashes, this will be available at next startup
void fx_diag_mark_operation(const char *operation);

// Save diagnostic buffer to persistent file (fx_diagnostic.log)
void fx_diag_flush(void);

// Get the path of the diagnostic log file (for sharing)
const char *fx_diag_get_log_path(void);

// Check if there's a recovered crash report from previous run
bool fx_diag_has_crash_report(void);

// Get the recovered crash report (operation that was in progress)
const char *fx_diag_get_crash_report(void);

// Clear the crash report after it's been read
void fx_diag_clear_crash_report(void);

// Get the path of the native crash report file (for sharing)
const char *fx_diag_get_native_crash_path(void);

// Check if there's a native crash report from previous run
bool fx_diag_has_native_crash_report(void);

// Get the native crash report content
const char *fx_diag_get_native_crash_report(void);

// Clear the native crash report after it's been read
void fx_diag_clear_native_crash_report(void);

// Share a file via Android share sheet
// Returns 0 on success, -1 on failure
int fx_diag_share_file(const char *file_path, const char *subject, const char *body);

#ifdef __cplusplus
}
#endif