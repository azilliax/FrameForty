// SPDX-License-Identifier: GPL-2.0-only
// Installing or removing the scanner's WinUSB driver needs administrator rights, and the
// app runs as a normal user. So the app starts a second copy of itself through Windows'
// administrator prompt (UAC): FrameForty.exe --driver install|remove --result FILE. That
// copy opens no window; it calls the engine, writes the engine's message to FILE and exits
// with its code.
using System;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Text;

namespace FrameForty
{
    /// Both halves of the driver change: Run in the app, RunElevated in the elevated copy.
    static class DriverHelper
    {
        /// Returned by Run when the person said No at the administrator prompt.
        public const int DECLINED = -2;

        /// In the app: runs `action` ("install" or "remove") elevated and waits for it.
        /// Blocks: call it off the UI thread.
        public static int Run(string action, out string message)
        {
            string result = Path.GetTempFileName();
            try
            {
                var psi = new ProcessStartInfo
                {
                    FileName = Process.GetCurrentProcess().MainModule.FileName,
                    Arguments = "--driver " + action + " --result \"" + result + "\"",
                    UseShellExecute = true,
                    Verb = "runas",
                    WindowStyle = ProcessWindowStyle.Hidden,
                };
                int rc;
                using (var p = Process.Start(psi))
                {
                    p.WaitForExit();
                    rc = p.ExitCode;
                }
                message = "";
                try { message = File.ReadAllText(result, Encoding.UTF8).Trim(); } catch (IOException) { }
                if (message.Length == 0)
                    message = rc == Engine.OK ? "Done." : "The driver change didn't work (code " + rc + ").";
                return rc;
            }
            catch (Win32Exception e) when (e.NativeErrorCode == 1223)  // ERROR_CANCELLED: No at the prompt
            {
                message = "Cancelled at the administrator prompt: nothing was changed.";
                return DECLINED;
            }
            finally
            {
                try { File.Delete(result); } catch (IOException) { } catch (UnauthorizedAccessException) { }
            }
        }

        /// In the elevated copy: args are --driver ACTION [--result FILE].
        public static int RunElevated(string[] args)
        {
            string action = args[1], result = null;
            for (int i = 2; i + 1 < args.Length; i++)
                if (args[i] == "--result") result = args[i + 1];
            int rc;
            string message;
            if (action == "install") rc = Engine.DriverInstall(out message);
            else if (action == "remove") rc = Engine.DriverRemove(out message);
            else
            {
                rc = Engine.ERROR;
                message = "Unknown driver action: " + action;
            }
            if (result != null)
            {
                try { File.WriteAllText(result, message, new UTF8Encoding(false)); }
                catch (IOException) { }
                catch (UnauthorizedAccessException) { }
            }
            return rc;
        }
    }
}
