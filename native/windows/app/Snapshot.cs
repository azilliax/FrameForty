// SPDX-License-Identifier: GPL-2.0-only
// Development aid, as in the macOS app: with COOLSCAN_SNAPSHOT=C:\path\file.png in the
// environment, the app draws a window into that PNG and quits, to check the layout and the
// flows without anyone at the screen.
//   COOLSCAN_SNAPSHOT_WINDOW   main (default), help or about
//   COOLSCAN_SNAPSHOT_HEIGHT   the main window's height (default 760; the minimum is 630)
//   COOLSCAN_SNAPSHOT_SHOW     log,recent: open those panes
//   COOLSCAN_SNAPSHOT_SIMULATE 1: the simulated scanner; "strip": with the SA-21 strip
//   COOLSCAN_SNAPSHOT_FOLDER   scans go here instead of the saved folder
//   COOLSCAN_SNAPSHOT_EXPOSURE the Exposure setting in half stops (-4 ... 4; 0 = Auto)
//   COOLSCAN_SNAPSHOT_RUN      preview, scan, batch, driver-install or driver-remove: run it
//                              (after Check) before the snapshot (the driver ones change the
//                              real scanner's driver, through the administrator prompt; batch
//                              scans slides for COOLSCAN_SNAPSHOT_BATCH_SECONDS, default 20)
// None of these change the saved settings. Alerts go to the log instead. A trace of the run
// (timings, state and the log) is written beside the PNG as FILE.png.txt.
using System;
using System.IO;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Media;
using System.Windows.Media.Imaging;

namespace FrameForty
{
    /// The snapshot hook: Prepare before the window shows, Run once it has rendered.
    static class Snapshot
    {
        static string Env(string name) { return Environment.GetEnvironmentVariable("COOLSCAN_SNAPSHOT" + name); }

        /// COOLSCAN_SNAPSHOT is set: this is an unattended run.
        public static bool Requested { get { return !string.IsNullOrEmpty(Env("")); } }

        /// Applies the settings above and sizes the window.
        public static void Prepare(Window main, ScannerModel model)
        {
            string sim = Env("_SIMULATE");
            if (!string.IsNullOrEmpty(sim) || Env("_FOLDER") != null)
                model.UseForSession(!string.IsNullOrEmpty(sim) ? true : model.Simulate, sim == "strip", Env("_FOLDER"));
            int halfStops;
            if (int.TryParse(Env("_EXPOSURE"), out halfStops)) model.ExposureHalfStops = halfStops;
            string show = Env("_SHOW") ?? "";
            model.ShowLog = show.Contains("log");
            model.ShowThumbnails = show.Contains("recent");
            main.Width = 1100;
            double h;
            main.Height = double.TryParse(Env("_HEIGHT"), out h) ? h : 760;
        }

        static readonly System.Diagnostics.Stopwatch clock = System.Diagnostics.Stopwatch.StartNew();
        static readonly System.Text.StringBuilder trace = new System.Text.StringBuilder();

        // adds a line about the model's state to the trace
        static void Note(ScannerModel m, string what)
        {
            trace.AppendFormat("{0,7:F2}s {1}: busy={2} stage='{3}' log={4} files={5} shown={6} image={7}\n",
                clock.Elapsed.TotalSeconds, what, m.Busy, m.Stage, m.Log.Count, m.Files.Count, m.ShownName,
                m.ShownImage == null ? "none" : m.ShownImage.PixelWidth + "x" + m.ShownImage.PixelHeight);
        }

        /// Waits for the launch check, runs the job asked for, then saves the picture and quits.
        public static async void Run(Window main, ScannerModel model)
        {
            Note(model, "rendered");
            await Idle(model);
            Note(model, "checked");
            string run = Env("_RUN");
            if (run == "preview" || run == "scan")
            {
                (run == "preview" ? model.PreviewCommand : model.ScanCommand).Execute(null);
                Note(model, run + " started");
                await Task.Delay(300);
                await Idle(model);
                Note(model, run + " done");
            }
            else if (run == "batch")
            {
                model.BatchCommand.Execute(null);
                Note(model, "batch started");
                int seconds;
                if (!int.TryParse(Env("_BATCH_SECONDS"), out seconds)) seconds = 20;
                await Task.Delay(seconds * 1000);
                Note(model, "batch: " + model.BatchCount + " scanned");
            }
            else if (run == "driver-install" || run == "driver-remove")
            {
                model.ChangeDriver(run == "driver-install");  // the check after it runs too
                Note(model, run + " started");
                await Task.Delay(300);
                await Idle(model);
                await Task.Delay(500);
                await Idle(model);
                Note(model, run + " done");
            }
            await Task.Delay(2500);  // pictures load in the background
            Note(model, "snapshot");
            foreach (var l in model.Log) trace.Append("    log: ").Append(l.Text).Append('\n');
            File.WriteAllText(Env("") + ".txt", trace.ToString());
            Window target = main;
            string which = Env("_WINDOW") ?? "main";
            if (which == "help")
            {
                TextWindows.ShowHelp(main);
                target = TextWindows.HelpWindow;
            }
            else if (which == "about")
            {
                target = TextWindows.CreateAbout(main);
                target.Show();
            }
            await Task.Delay(800);
            // the window's root visual: the whole client area, content margins included
            Save((FrameworkElement)VisualTreeHelper.GetChild(target, 0), Env(""));
            Application.Current.Shutdown();
        }

        // until the running job has ended
        static async Task Idle(ScannerModel model)
        {
            while (model.Busy) await Task.Delay(200);
        }

        // draws `e` into a PNG at the screen's DPI
        static void Save(FrameworkElement e, string path)
        {
            var dpi = VisualTreeHelper.GetDpi(e);
            int w = (int)Math.Ceiling(e.ActualWidth * dpi.DpiScaleX), h = (int)Math.Ceiling(e.ActualHeight * dpi.DpiScaleY);
            var bmp = new RenderTargetBitmap(w, h, dpi.PixelsPerInchX, dpi.PixelsPerInchY, PixelFormats.Pbgra32);
            // the window background first (the content is transparent where it shows through)
            var dv = new DrawingVisual();
            using (var dc = dv.RenderOpen())
                dc.DrawRectangle(SystemColors.ControlBrush, null, new Rect(0, 0, e.ActualWidth, e.ActualHeight));
            bmp.Render(dv);
            e.UpdateLayout();
            bmp.Render(e);
            var enc = new PngBitmapEncoder();
            enc.Frames.Add(BitmapFrame.Create(bmp));
            using (var fs = File.Create(path)) enc.Save(fs);
        }
    }
}
