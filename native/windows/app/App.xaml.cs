// SPDX-License-Identifier: GPL-2.0-only
// FrameForty for Windows: a WPF front end for the C++ engine (frameforty-engine.dll).
using System;
using System.IO;
using System.Windows;
using System.Windows.Threading;

namespace FrameForty
{
    /// The application: checks the engine DLL is there, then opens the main window, or runs
    /// as the administrator helper for the driver.
    public partial class App : Application
    {
        protected override void OnStartup(StartupEventArgs e)
        {
            // Without the engine beside the app nothing works: say so plainly.
            string dll = Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "frameforty-engine.dll");
            if (!File.Exists(dll))
            {
                MessageBox.Show("frameforty-engine.dll is missing. It must be in the same folder as FrameForty.exe.",
                                "FrameForty", MessageBoxButton.OK, MessageBoxImage.Error);
                Shutdown(1);
                return;
            }
            DispatcherUnhandledException += OnUnhandled;
            base.OnStartup(e);

            // FrameForty.exe --driver install|remove --result FILE: the administrator helper
            // (DriverHelper.Run starts it elevated). No window: do the job, write the message
            // to FILE, exit with the engine's code.
            if (e.Args.Length >= 2 && e.Args[0] == "--driver")
            {
                ShutdownMode = ShutdownMode.OnExplicitShutdown;
                Shutdown(DriverHelper.RunElevated(e.Args));
                return;
            }
            var main = new MainWindow();
            MainWindow = main;
            main.Show();
        }

        /// The whole exception goes to %LOCALAPPDATA%\FrameForty\error.log (inner exceptions
        /// and stack included); the alert says where. Under the snapshot hook there's no
        /// alert, so an unattended run can't stall.
        void OnUnhandled(object sender, DispatcherUnhandledExceptionEventArgs e)
        {
            string log = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
                                      "FrameForty", "error.log");
            try
            {
                Directory.CreateDirectory(Path.GetDirectoryName(log));
                File.AppendAllText(log, DateTime.Now.ToString("u") + " " + e.Exception + Environment.NewLine + Environment.NewLine);
            }
            catch (Exception) { }
            e.Handled = true;
            if (Snapshot.Requested) return;
            MessageBox.Show(e.Exception.Message + "\n\nDetails were saved in " + log, "FrameForty",
                            MessageBoxButton.OK, MessageBoxImage.Error);
        }
    }
}
