/* SPDX-License-Identifier: GPL-2.0-only
 * The engine's C interface, used by the SwiftUI app on macOS and the GTK app on Linux
 * (both linked with the engine) and, from the engine DLL (frameforty-engine.dll), by the
 * WPF app on Windows.
 * Every call opens the scanner, does its job and closes it again. Calls block: run them
 * off the UI thread. Strings in results are UTF-8 and NUL-terminated.
 * Buffers belong to the caller: the engine writes into them only during the call and cuts
 * text that doesn't fit (`*_len` and the char arrays' sizes count the NUL). Strings passed
 * in are only read during the call. A cs_connection* may be NULL: the scanner on USB.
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

/* Return codes. On anything but CS_OK the call's error text says what happened
 * (CS_CANCELLED: "Cancelled.", CS_NO_FILM: "No film: ..."). */
enum { CS_OK = 0, CS_ERROR = 1, CS_CANCELLED = 2, CS_NO_FILM = 3, CS_NOT_FOUND = 4 /* no scanner on USB */ };
/* Log message levels. */
enum { CS_DEBUG = 0, CS_INFO = 1, CS_WARNING = 2, CS_ERROR_LEVEL = 3 };

/* Log messages from the engine (any thread). `message` is valid only during the call,
 * which is made with the engine's log lock held: don't call the engine from it.
 * NULL: messages go to stderr again. */
typedef void (*cs_log_fn)(void* ctx, int level, const char* message);
CS_API void cs_set_log_callback(cs_log_fn fn, void* ctx);
/* 1: CS_DEBUG messages too; 0: CS_INFO and above (the default). */
CS_API void cs_set_verbose(int on);

/* Progress of a job: stage ("Metering", "Scanning") and fraction 0..1 (< 0 unknown).
 * Called on the thread that runs the job. Return 0 to cancel: a scan then stops cleanly
 * between reads and the job returns CS_CANCELLED. */
typedef int (*cs_progress_fn)(void* ctx, const char* stage, double fraction);

/* Which scanner to use: the one on USB, or the simulated one. */
typedef struct {
    int simulate;        /* 1: the built-in simulated scanner instead of USB: an LS-40, or the model
                            named by the environment variable COOLSCAN_SIM_MODEL ("LS-50",
                            "LS-5000"; slides only) */
    int sim_frames;      /* simulator: frames (> 1 = strip adapter); <= 0: 1 */
    double sim_brightness; /* simulator: the slide's brightness; <= 0: 1.6 */
    int sim_strip;       /* simulator: a strip of 4 negatives in an SA-21 (sets 6 frames) */
    int sim_slide_feed;  /* simulator: slides come and go, for batch scanning: after each scan the
                            slide stays for 2 cs_media_check calls, the scanner is empty for 3,
                            then the next slide is in */
} cs_connection;

/* The scanner as cs_check found it. */
typedef struct {
    char scanner[96];       /* vendor and product, e.g. "Nikon LS-40 ED" */
    char firmware[16];      /* firmware revision, e.g. "1.05" */
    char adapter[96];       /* description, e.g. "SA-21 strip film adapter" */
    char adapter_name[32];  /* firmware name, e.g. "6Strip" */
    int is_strip_adapter;   /* 1: the SA-21 */
    int film_loaded;        /* 1: film (or a slide) in */
    int focus;              /* lens position; -1 unknown (not read without film) */
    int max_dpi, min_dpi, max_bits;  /* as the scanner reports them */
    int frames;             /* frames the adapter holds (6 on the SA-21) */
    char error[512];        /* when the call doesn't return CS_OK */
} cs_status;

/* Coolscans on USB, without opening them: one line per scanner in `out` ("name: USB
 * 04b0:pid, location"). Returns the count; < 0 on error, with the error in `out`. */
CS_API int cs_list_devices(char* out, int out_len);
/* Opens the scanner and fills `out` (not NULL). Returns CS_OK or an error code. */
CS_API int cs_check(const cs_connection* c, cs_status* out);
/* Eject or load the film. Return CS_OK or an error code, with the error
 * in `error`. */
CS_API int cs_eject(const cs_connection* c, char* error, int error_len);
CS_API int cs_load(const cs_connection* c, char* error, int error_len);

/* What's in the scanner, asked quickly: no reservation, nothing logged unless verbose.
 * For batch scanning, which calls it every second or so to see a slide put in. */
typedef struct {
    char adapter_name[32];  /* firmware name: "Mount" (slide mount adapter: MA-20, or MA-21 on the LS-50 / LS-5000), "6Strip" (SA-21); "" unknown */
    int film_loaded;        /* 1: film (or a slide) in */
    char error[512];
} cs_media;

/* Fills `out` (not NULL). Returns CS_OK or an error code. */
CS_API int cs_media_check(const cs_connection* c, cs_media* out);

/* 1: keep the computer from idle-sleeping (e.g. for a whole batch of slides, between
 * scans too); 0: let it sleep again. Any thread; calling it twice with 1 holds it once.
 * Scans with the real scanner, and processing, hold it by themselves while they run. */
CS_API void cs_keep_awake(int on);

/* What cs_scan is to do. */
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

/* What cs_scan or cs_process did. */
typedef struct {
    char show_path[1024]; /* the picture to show (preview or proof), "" if none */
    char files[8192];     /* files written, one per line */
    int width, height;    /* pixels (cs_scan) */
    char film[16];        /* scans: "positive", "colour" or "bw" */
    char error[512];      /* when the call doesn't return CS_OK */
} cs_scan_result;

/* A preview or a scan, as `r` says. `progress` may be NULL; `ctx` is passed to it. `r` and
 * `out` not NULL. Returns CS_OK or an error code, the error in out->error. */
CS_API int cs_scan(const cs_connection* c, const cs_scan_request* r, cs_progress_fn progress, void* ctx,
            cs_scan_result* out);

/* Process a saved raw scan (NAME.tif, with NAME_ir.tif if present) into NAME_final.tif:
 * dust removal, negative conversion and colour correction, as in `coolscan process`. */
typedef struct {
    const char* input;    /* path of the raw scan, NAME.tif */
    int dust, color;      /* 1 = on */
    int film;             /* -1 from the description / detected, 0 slide, 1 negative */
    int proof;            /* 1: also write NAME_proof.png */
} cs_process_request;

/* Fills out->show_path and out->files. Returns CS_OK or an error code. */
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
