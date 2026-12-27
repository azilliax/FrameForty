/* SPDX-License-Identifier: GPL-2.0-only
 * The engine's C interface, used by the SwiftUI app on macOS and, from the engine DLL
 * (frameforty-engine.dll), by the WPF app on Windows.
 * Every call opens the scanner, does its job and closes it again. Calls block: run them
 * off the UI thread. Strings in results are UTF-8 and NUL-terminated.
 */
#ifndef COOLSCAN_CAPI_H
#define COOLSCAN_CAPI_H

/* Windows: exported from the engine DLL (built with CS_BUILD_DLL). */
#if defined(_WIN32) && defined(CS_BUILD_DLL)
#define CS_API __declspec(dllexport)
#else
#define CS_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

enum { CS_OK = 0, CS_ERROR = 1, CS_CANCELLED = 2, CS_NO_FILM = 3, CS_NOT_FOUND = 4 /* no scanner on USB */ };
enum { CS_DEBUG = 0, CS_INFO = 1, CS_WARNING = 2, CS_ERROR_LEVEL = 3 };

/* Log messages from the engine (any thread). */
typedef void (*cs_log_fn)(void* ctx, int level, const char* message);
CS_API void cs_set_log_callback(cs_log_fn fn, void* ctx);
CS_API void cs_set_verbose(int on);

/* Progress of a job: stage ("Metering", "Scanning") and fraction 0..1 (< 0 unknown).
 * Return 0 to cancel: a scan then stops cleanly between reads. */
typedef int (*cs_progress_fn)(void* ctx, const char* stage, double fraction);

typedef struct {
    int simulate;        /* 1: the built-in simulated LS-40 instead of USB */
    int sim_frames;      /* simulator: frames (> 1 = strip adapter) */
    double sim_brightness;
    int sim_strip;       /* simulator: a strip of 4 negatives in an SA-21 (sets 6 frames) */
    int sim_slide_feed;  /* simulator: slides come and go, for batch scanning: after each scan the
                            slide stays for 2 cs_media_check calls, the scanner is empty for 3,
                            then the next slide is in */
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

CS_API int cs_list_devices(char* out, int out_len);  /* one line per scanner; returns the count, < 0 on error */
CS_API int cs_check(const cs_connection* c, cs_status* out);
CS_API int cs_eject(const cs_connection* c, char* error, int error_len);
CS_API int cs_load(const cs_connection* c, char* error, int error_len);

/* What's in the scanner, asked quickly: no reservation, nothing logged unless verbose.
 * For batch scanning, which calls it every second or so to see a slide put in. */
typedef struct {
    char adapter_name[32];  /* firmware name: "Mount" (slide mount adapter: MA-20, or MA-21 on the LS-50 / LS-5000), "6Strip" (SA-21); "" unknown */
    int film_loaded;
    char error[512];
} cs_media;

CS_API int cs_media_check(const cs_connection* c, cs_media* out);

/* 1: keep the computer from idle-sleeping (e.g. for a whole batch of slides, between
 * scans too); 0: let it sleep again. */
CS_API void cs_keep_awake(int on);

typedef struct {
    int preview;          /* 1: quick 8-bit preview written as PNG */
    int dpi;              /* 0: default (preview: max/10, scan: max) */
    int film;             /* -1 detect, 0 slide (positive), 1 negative */
    int rotate;           /* clockwise: 0, 90, 180, 270 */
    int infrared;         /* scan: also capture infrared (NAME_ir.tif) */
    int autofocus;        /* -1 default (on for scans), 0 off, 1 on */
    int color;            /* colour correction into NAME_final.tif (meters each channel on its own) */
    int dust;             /* dust removal into NAME_final.tif (captures infrared) */
    int proof;            /* scan: also write NAME_proof.png */
    int frame;            /* 0 default; strip window number */
    int strip_preview;    /* preview with the SA-21 and no frame: survey the whole strip (NAME_survey.png) */
    const char* pictures; /* strips: "1,3" = only these pictures; NULL or "" = all */
    int keep_raw;         /* scans: 1 also keeps the raw scan (NAME.tif, NAME_ir.tif) beside NAME_final.tif;
                             0 saves only the finished picture, as NAME.tif */
    double exposure_ev;   /* exposure adjustment in stops on top of the metered exposure (0 = as metered;
                             -3 ... +3); not used by a strip's survey */
    const char* out_path; /* .png for previews, .tif for scans */
    int slides_only;      /* scans: 1 = refuse unless the slide mount adapter ("Mount") is in (batch scanning) */
} cs_scan_request;

typedef struct {
    char show_path[1024]; /* the picture to show (preview or proof), "" if none */
    char files[8192];     /* files written, one per line */
    int width, height;
    char film[16];        /* scans: "positive", "colour" or "bw" */
    char error[512];
} cs_scan_result;

CS_API int cs_scan(const cs_connection* c, const cs_scan_request* r, cs_progress_fn progress, void* ctx,
            cs_scan_result* out);

/* Process a saved raw scan (NAME.tif, with NAME_ir.tif if present) into NAME_final.tif:
 * dust removal, negative conversion and colour correction, as in `coolscan process`. */
typedef struct {
    const char* input;
    int dust, color;      /* 1 = on */
    int film;             /* -1 from the description / detected, 0 slide, 1 negative */
    int proof;
} cs_process_request;

CS_API int cs_process(const cs_process_request* r, cs_progress_fn progress, void* ctx, cs_scan_result* out);

/* Windows: the scanner's driver (Windows' own WinUSB, see driver.hpp). macOS and Linux need none:
 * there status is CS_DRIVER_NOT_NEEDED and install / remove do nothing. */
enum { CS_DRIVER_NO_DEVICE = 0, CS_DRIVER_NONE = 1, CS_DRIVER_WINUSB = 2, CS_DRIVER_OTHER = 3, CS_DRIVER_NOT_NEEDED = 4 };
/* One of CS_DRIVER_*; `text` gets one line for people. < 0 on error (text: the error). */
CS_API int cs_driver_status(char* text, int text_len);
/* 1 when this process runs with administrator rights (install / remove need them). */
CS_API int cs_is_elevated(void);
/* CS_OK (message: what was done, or that nothing needed doing), CS_NOT_FOUND or CS_ERROR
 * (message: the error). Administrator rights needed. */
CS_API int cs_driver_install(char* message, int message_len);
CS_API int cs_driver_remove(char* message, int message_len);

#ifdef __cplusplus
}
#endif
#endif
