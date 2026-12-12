/* SPDX-License-Identifier: GPL-2.0-only
 * The engine's C interface, used by the SwiftUI app on macOS (and later the Windows app).
 * Every call opens the scanner, does its job and closes it again. Calls block: run them
 * off the UI thread. Strings in results are UTF-8 and NUL-terminated.
 */
#ifndef COOLSCAN_CAPI_H
#define COOLSCAN_CAPI_H

#ifdef __cplusplus
extern "C" {
#endif

enum { CS_OK = 0, CS_ERROR = 1, CS_CANCELLED = 2, CS_NO_FILM = 3 };
enum { CS_DEBUG = 0, CS_INFO = 1, CS_WARNING = 2, CS_ERROR_LEVEL = 3 };

/* Log messages from the engine (any thread). */
typedef void (*cs_log_fn)(void* ctx, int level, const char* message);
void cs_set_log_callback(cs_log_fn fn, void* ctx);
void cs_set_verbose(int on);

/* Progress of a job: stage ("Metering", "Scanning") and fraction 0..1 (< 0 unknown).
 * Return 0 to cancel: a scan then stops cleanly between reads. */
typedef int (*cs_progress_fn)(void* ctx, const char* stage, double fraction);

typedef struct {
    int simulate;        /* 1: the built-in simulated LS-40 instead of USB */
    int sim_frames;      /* simulator: frames (> 1 = strip adapter) */
    double sim_brightness;
} cs_connection;

typedef struct {
    char scanner[96];       /* "Nikon LS-40 ED" */
    char firmware[16];
    char adapter[96];       /* description, e.g. "SA-21 strip film adapter" */
    char adapter_name[32];  /* firmware name, e.g. "6Strip" */
    int is_strip_adapter;
    int film_loaded;
    int focus;              /* -1 unknown */
    int max_dpi, min_dpi, max_bits;
    int frames;
    char error[512];
} cs_status;

int cs_list_devices(char* out, int out_len);  /* one line per scanner; returns the count, < 0 on error */
int cs_check(const cs_connection* c, cs_status* out);
int cs_eject(const cs_connection* c, char* error, int error_len);
int cs_load(const cs_connection* c, char* error, int error_len);

typedef struct {
    int preview;          /* 1: quick 8-bit preview written as PNG */
    int dpi;              /* 0: default (preview: max/10, scan: max) */
    int negative;         /* preview: let the scanner invert */
    int rotate;           /* clockwise: 0, 90, 180, 270 */
    int infrared;         /* scan: also capture infrared (NAME_ir.tif) */
    int autofocus;        /* -1 default (on for scans), 0 off, 1 on */
    int color;            /* colour correction wanted: meter each channel on its own */
    int proof;            /* scan: also write NAME_proof.png */
    int frame;            /* 0 default; strip window number */
    const char* out_path; /* .png for previews, .tif for scans */
} cs_scan_request;

typedef struct {
    char show_path[1024]; /* the picture to show (preview or proof), "" if none */
    char files[4096];     /* files written, one per line */
    int width, height;
    char error[512];
} cs_scan_result;

int cs_scan(const cs_connection* c, const cs_scan_request* r, cs_progress_fn progress, void* ctx,
            cs_scan_result* out);

#ifdef __cplusplus
}
#endif
#endif
