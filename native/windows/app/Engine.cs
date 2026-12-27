// SPDX-License-Identifier: GPL-2.0-only
// The engine's C interface (native/engine/capi.h) from frameforty-engine.dll, which sits
// beside FrameForty.exe. Every call blocks: run them off the UI thread. Strings cross as
// UTF-8 (the engine opens files with _wfopen, so any path works).
using System;
using System.Runtime.InteropServices;
using System.Text;

namespace FrameForty
{
    /// The engine's calls and structs. The [StructLayout(Sequential)] structs below mirror
    /// capi.h's field for field, in the same order and with the same array sizes: a change
    /// to a struct in capi.h must be made here too, or the engine reads the wrong fields.
    static class Engine
    {
        const string Dll = "frameforty-engine.dll";

        // capi.h's CS_* return codes and log levels
        public const int OK = 0, ERROR = 1, CANCELLED = 2, NO_FILM = 3, NOT_FOUND = 4;
        public const int LOG_DEBUG = 0, LOG_INFO = 1, LOG_WARNING = 2, LOG_ERROR = 3;

        /// cs_log_fn: called on any thread, the engine's own included.
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        public delegate void LogFn(IntPtr ctx, int level, IntPtr message);

        /// cs_progress_fn: called on the job's thread; return 0 to cancel.
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        public delegate int ProgressFn(IntPtr ctx, IntPtr stage, double fraction);

        /// cs_connection: the scanner on USB, or the simulator.
        [StructLayout(LayoutKind.Sequential)]
        public struct Connection
        {
            public int simulate, sim_frames;
            public double sim_brightness;
            public int sim_strip;
            public int sim_slide_feed;   // simulator: slides come and go (batch scanning)
        }

        /// cs_status. The char arrays come as byte arrays of UTF-8, read with FromUtf8.
        [StructLayout(LayoutKind.Sequential)]
        struct NativeStatus
        {
            [MarshalAs(UnmanagedType.ByValArray, SizeConst = 96)] public byte[] scanner;
            [MarshalAs(UnmanagedType.ByValArray, SizeConst = 16)] public byte[] firmware;
            [MarshalAs(UnmanagedType.ByValArray, SizeConst = 96)] public byte[] adapter;
            [MarshalAs(UnmanagedType.ByValArray, SizeConst = 32)] public byte[] adapter_name;
            public int is_strip_adapter, film_loaded, focus, max_dpi, min_dpi, max_bits, frames;
            [MarshalAs(UnmanagedType.ByValArray, SizeConst = 512)] public byte[] error;
        }

        /// cs_scan_request; the strings are UTF-8 copies made with ToUtf8 and freed after the call.
        [StructLayout(LayoutKind.Sequential)]
        struct ScanRequest
        {
            public int preview, dpi, film, rotate, infrared, autofocus, color, dust, proof, frame, strip_preview;
            public IntPtr pictures;
            public int keep_raw;
            public double exposure_ev;   // 4 bytes of padding before it, as in C
            public IntPtr out_path;
            public int slides_only;
        }

        /// cs_media.
        [StructLayout(LayoutKind.Sequential)]
        struct NativeMedia
        {
            [MarshalAs(UnmanagedType.ByValArray, SizeConst = 32)] public byte[] adapter_name;
            public int film_loaded;
            [MarshalAs(UnmanagedType.ByValArray, SizeConst = 512)] public byte[] error;
        }

        /// cs_process_request.
        [StructLayout(LayoutKind.Sequential)]
        struct ProcessRequest
        {
            public IntPtr input;
            public int dust, color, film, proof;
        }

        /// cs_scan_result.
        [StructLayout(LayoutKind.Sequential)]
        struct NativeResult
        {
            [MarshalAs(UnmanagedType.ByValArray, SizeConst = 1024)] public byte[] show_path;
            [MarshalAs(UnmanagedType.ByValArray, SizeConst = 8192)] public byte[] files;
            public int width, height;
            [MarshalAs(UnmanagedType.ByValArray, SizeConst = 16)] public byte[] film;
            [MarshalAs(UnmanagedType.ByValArray, SizeConst = 512)] public byte[] error;
        }

        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        static extern void cs_set_log_callback(LogFn fn, IntPtr ctx);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        static extern void cs_set_verbose(int on);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        static extern int cs_check(ref Connection c, IntPtr status);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        static extern int cs_eject(ref Connection c, byte[] error, int errorLen);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        static extern int cs_load(ref Connection c, byte[] error, int errorLen);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        static extern int cs_media_check(ref Connection c, IntPtr media);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        static extern void cs_keep_awake(int on);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        static extern int cs_scan(ref Connection c, ref ScanRequest r, ProgressFn progress, IntPtr ctx, IntPtr result);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        static extern int cs_process(ref ProcessRequest r, ProgressFn progress, IntPtr ctx, IntPtr result);

        // capi.h's CS_DRIVER_*: what driver the scanner has
        public const int DRIVER_NO_DEVICE = 0, DRIVER_NONE = 1, DRIVER_WINUSB = 2, DRIVER_OTHER = 3, DRIVER_NOT_NEEDED = 4;

        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        static extern int cs_driver_status(byte[] text, int textLen);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        static extern int cs_is_elevated();
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        static extern int cs_driver_install(byte[] message, int messageLen);
        [DllImport(Dll, CallingConvention = CallingConvention.Cdecl)]
        static extern int cs_driver_remove(byte[] message, int messageLen);

        /// One of DRIVER_*, or < 0 if USB couldn't be queried; `text` is one line for people.
        public static int DriverStatus(out string text)
        {
            var b = new byte[512];
            int rc = cs_driver_status(b, b.Length);
            text = FromUtf8(b);
            return rc;
        }

        /// True when this process has administrator rights.
        public static bool IsElevated() { return cs_is_elevated() != 0; }

        /// OK, NOT_FOUND or ERROR; `message` says what was done or what went wrong.
        public static int DriverInstall(out string message)
        {
            var b = new byte[1024];
            int rc = cs_driver_install(b, b.Length);
            message = FromUtf8(b);
            return rc;
        }

        /// As DriverInstall, taking the driver off.
        public static int DriverRemove(out string message)
        {
            var b = new byte[1024];
            int rc = cs_driver_remove(b, b.Length);
            message = FromUtf8(b);
            return rc;
        }

        // ------------------------------------------------------------------ results

        /// cs_status in .NET terms (see capi.h for the fields).
        public sealed class Status
        {
            public string Scanner, Firmware, Adapter, AdapterName, Error;
            public bool IsStripAdapter, FilmLoaded;
            public int Focus, MaxDpi, MinDpi, MaxBits, Frames;
        }

        /// cs_scan_result in .NET terms: the picture to show, the files written (one per line), the film found.
        public sealed class ScanResult
        {
            public string ShowPath, Files, Film, Error;
            public int Width, Height;
        }

        // ------------------------------------------------------------------ calls

        static LogFn logFn;  // kept here: the engine holds on to it for the whole run

        /// Sends the engine's log to `onMessage`, on whatever thread the engine logs from.
        public static void SetLogCallback(Action<int, string> onMessage)
        {
            logFn = (ctx, level, message) => onMessage(level, FromUtf8(message));
            cs_set_log_callback(logFn, IntPtr.Zero);
        }

        /// Also logs the engine's debug messages.
        public static void SetVerbose(bool on) { cs_set_verbose(on ? 1 : 0); }

        /// Asks the scanner what it is and what's in it. The engine fills a zeroed native
        /// buffer, which is then copied out (as with the media check and the results below).
        public static int Check(Connection c, out Status status)
        {
            IntPtr buf = AllocZeroed(Marshal.SizeOf(typeof(NativeStatus)));
            try
            {
                int rc = cs_check(ref c, buf);
                var s = (NativeStatus)Marshal.PtrToStructure(buf, typeof(NativeStatus));
                status = new Status
                {
                    Scanner = FromUtf8(s.scanner), Firmware = FromUtf8(s.firmware), Adapter = FromUtf8(s.adapter),
                    AdapterName = FromUtf8(s.adapter_name), Error = FromUtf8(s.error),
                    IsStripAdapter = s.is_strip_adapter != 0, FilmLoaded = s.film_loaded != 0, Focus = s.focus,
                    MaxDpi = s.max_dpi, MinDpi = s.min_dpi, MaxBits = s.max_bits, Frames = s.frames,
                };
                return rc;
            }
            finally { Marshal.FreeHGlobal(buf); }
        }

        /// What's in the scanner, asked quickly (for batch scanning): the adapter's firmware
        /// name ("Mount" = slide mount adapter, "6Strip" = SA-21, "" unknown) and whether film is in.
        public static int MediaCheck(Connection c, out string adapterName, out bool filmLoaded, out string error)
        {
            IntPtr buf = AllocZeroed(Marshal.SizeOf(typeof(NativeMedia)));
            try
            {
                int rc = cs_media_check(ref c, buf);
                var m = (NativeMedia)Marshal.PtrToStructure(buf, typeof(NativeMedia));
                adapterName = FromUtf8(m.adapter_name);
                filmLoaded = m.film_loaded != 0;
                error = FromUtf8(m.error);
                return rc;
            }
            finally { Marshal.FreeHGlobal(buf); }
        }

        /// Keeps the PC from idle-sleeping (a whole batch of slides, between scans too).
        public static void KeepAwake(bool on) { cs_keep_awake(on ? 1 : 0); }

        /// Eject Film; `error` says why not.
        public static int Eject(Connection c, out string error)
        {
            var err = new byte[512];
            int rc = cs_eject(ref c, err, err.Length);
            error = FromUtf8(err);
            return rc;
        }

        /// Load Film; `error` says why not.
        public static int Load(Connection c, out string error)
        {
            var err = new byte[512];
            int rc = cs_load(ref c, err, err.Length);
            error = FromUtf8(err);
            return rc;
        }

        /// What to scan (cs_scan_request, less what the app doesn't use).
        public sealed class ScanOptions
        {
            public bool Preview;
            public int Dpi;          // 0: default
            public int Film = -1;    // -1 detect, 0 slide, 1 negative
            public int Rotate;       // degrees clockwise: 0, 90, 180, 270
            public bool Infrared, Color, Dust, KeepRaw;
            public bool SlidesOnly;  // refuse unless the slide mount adapter ("Mount") is in (batch scanning)
            public bool StripPreview = true;  // a preview with the SA-21 surveys the whole strip
            public double ExposureEv;  // stops on top of the metered exposure
            public string OutPath;
        }

        /// Scans or previews. progress(stage, fraction) returns false to cancel; it's called on
        /// this (the job's) thread. `fn` is kept alive until cs_scan returns, so the GC can't
        /// collect the delegate the engine is calling.
        public static int Scan(Connection c, ScanOptions o, Func<string, double, bool> progress, out ScanResult result)
        {
            IntPtr outPath = ToUtf8(o.OutPath);
            IntPtr buf = AllocZeroed(Marshal.SizeOf(typeof(NativeResult)));
            ProgressFn fn = (ctx, stage, fraction) => progress(FromUtf8(stage), fraction) ? 1 : 0;
            try
            {
                var r = new ScanRequest
                {
                    preview = o.Preview ? 1 : 0, dpi = o.Dpi, film = o.Film, rotate = o.Rotate,
                    infrared = o.Infrared ? 1 : 0, autofocus = -1, color = o.Color ? 1 : 0, dust = o.Dust ? 1 : 0,
                    proof = 0, frame = 0, strip_preview = o.StripPreview ? 1 : 0, pictures = IntPtr.Zero,
                    keep_raw = o.KeepRaw ? 1 : 0, exposure_ev = o.ExposureEv, out_path = outPath,
                    slides_only = o.SlidesOnly ? 1 : 0,
                };
                int rc = cs_scan(ref c, ref r, fn, IntPtr.Zero, buf);
                result = ReadResult(buf);
                return rc;
            }
            finally
            {
                GC.KeepAlive(fn);
                Marshal.FreeHGlobal(buf);
                Marshal.FreeHGlobal(outPath);
            }
        }

        /// Processes a saved raw scan into NAME_final.tif, as Scan does with progress.
        public static int Process(string input, bool dust, bool color, int film, Func<string, double, bool> progress,
                                  out ScanResult result)
        {
            IntPtr inPath = ToUtf8(input);
            IntPtr buf = AllocZeroed(Marshal.SizeOf(typeof(NativeResult)));
            ProgressFn fn = (ctx, stage, fraction) => progress(FromUtf8(stage), fraction) ? 1 : 0;
            try
            {
                var r = new ProcessRequest { input = inPath, dust = dust ? 1 : 0, color = color ? 1 : 0, film = film, proof = 0 };
                int rc = cs_process(ref r, fn, IntPtr.Zero, buf);
                result = ReadResult(buf);
                return rc;
            }
            finally
            {
                GC.KeepAlive(fn);
                Marshal.FreeHGlobal(buf);
                Marshal.FreeHGlobal(inPath);
            }
        }

        // ------------------------------------------------------------------ helpers

        static ScanResult ReadResult(IntPtr buf)
        {
            var n = (NativeResult)Marshal.PtrToStructure(buf, typeof(NativeResult));
            return new ScanResult
            {
                ShowPath = FromUtf8(n.show_path), Files = FromUtf8(n.files), Film = FromUtf8(n.film),
                Error = FromUtf8(n.error), Width = n.width, Height = n.height,
            };
        }

        // native memory, zeroed: free it with Marshal.FreeHGlobal
        static IntPtr AllocZeroed(int size)
        {
            IntPtr p = Marshal.AllocHGlobal(size);
            var zero = new byte[size];
            Marshal.Copy(zero, 0, p, size);
            return p;
        }

        // a NUL-terminated UTF-8 copy in native memory: free it with Marshal.FreeHGlobal
        static IntPtr ToUtf8(string s)
        {
            byte[] b = Encoding.UTF8.GetBytes(s ?? "");
            IntPtr p = Marshal.AllocHGlobal(b.Length + 1);
            Marshal.Copy(b, 0, p, b.Length);
            Marshal.WriteByte(p, b.Length, 0);
            return p;
        }

        // a NUL-terminated UTF-8 string from the engine
        static string FromUtf8(IntPtr p)
        {
            if (p == IntPtr.Zero) return "";
            int n = 0;
            while (Marshal.ReadByte(p, n) != 0) n++;
            var b = new byte[n];
            Marshal.Copy(p, b, 0, n);
            return Encoding.UTF8.GetString(b);
        }

        // a C char array: UTF-8 up to the first NUL
        static string FromUtf8(byte[] b)
        {
            if (b == null) return "";
            int n = Array.IndexOf(b, (byte)0);
            return Encoding.UTF8.GetString(b, 0, n < 0 ? b.Length : n);
        }
    }
}
