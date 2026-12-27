// SPDX-License-Identifier: GPL-2.0-only
// The app's state and the jobs it runs through the engine (a port of the macOS app's
// ScannerModel.swift: same settings, file names and messages).
using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Input;
using System.Windows.Media.Imaging;
using System.Windows.Threading;

namespace FrameForty
{
    /// The Film setting (the names are the labels, matched by EqualsParameter).
    enum FilmChoice { Auto, Slide, Negative }

    /// One line of the log, at one of the engine's levels (Engine.LOG_*).
    sealed class LogLine
    {
        public int Level { get; set; }
        public string Text { get; set; }
    }

    /// An item of a fixed menu (Rotate, Exposure): the value it sets and its label.
    sealed class Choice
    {
        public int Value { get; set; }
        public string Label { get; set; }
    }

    /// A Resolution menu item: Value is the step (the scanner's maximum divided by it), and
    /// the label follows the scanner, so the items and the selection stay the same.
    sealed class ResolutionChoice : Observable
    {
        public int Value { get; set; }
        string label;
        public string Label { get { return label; } set { SetField(ref label, value); } }
    }

    /// A picture in the recent scans; its thumbnail is loaded in the background when shown.
    sealed class FileItem : Observable
    {
        public string Path { get; set; }
        public string Name { get { return System.IO.Path.GetFileNameWithoutExtension(Path); } }
        BitmapSource thumbnail;
        public BitmapSource Thumbnail { get { return thumbnail; } set { SetField(ref thumbnail, value); } }
    }

    /// The app's state and its jobs, bound to MainWindow.xaml. Properties are set on the UI
    /// thread; the engine calls block, so each job runs on a pool thread (Run) and hands its
    /// results back through `ui`. The folder, keepRaw, simulate and simulateStrip are kept
    /// between launches (Settings); the scan settings start afresh at each launch.
    sealed class ScannerModel : Observable
    {
        readonly Dispatcher ui = Dispatcher.CurrentDispatcher;  // the UI thread's, for results from jobs

        public ScannerModel()
        {
            string pictures = Environment.GetFolderPath(Environment.SpecialFolder.MyPictures);
            folder = Settings.Get("folder") ?? Path.Combine(pictures, "FrameForty");
            try { Directory.CreateDirectory(folder); } catch (Exception) { }
            simulate = Settings.GetBool("simulate");
            simulateStrip = Settings.GetBool("simulateStrip");
            keepRaw = Settings.GetBool("keepRaw");

            // the engine logs from any thread; lines are added on the UI thread
            Engine.SetLogCallback((level, text) => ui.BeginInvoke(new Action(() => Append(level, text))));

            CheckCommand = new Command(Check, () => !Busy);
            PreviewCommand = new Command(Preview, () => !Busy);
            ScanCommand = new Command(() => Scan(false), () => !Busy);
            LoadCommand = new Command(LoadFilm, () => !Busy);
            EjectCommand = new Command(EjectFilm, () => !Busy);
            CancelCommand = new Command(Cancel, () => Busy);
            BatchCommand = new Command(ToggleBatch, () => batch || (!Busy && BatchAvailable));
            ShowFolderCommand = new Command(ShowInExplorer);
            RefreshFiles();
        }

        // ------------------------------------------------------------------ settings

        string folder;
        public string Folder
        {
            get { return folder; }
            set
            {
                if (!SetField(ref folder, value)) return;
                Settings.Set("folder", value);
                RefreshFiles();
            }
        }

        string name = "";
        public string Name { get { return name; } set { SetField(ref name, value ?? ""); } }

        FilmChoice film = FilmChoice.Auto;
        public FilmChoice Film { get { return film; } set { SetField(ref film, value); } }

        /// The last scanner's full resolution (the LS-40's until one has been found): the
        /// Resolution menu offers it divided by 1 to 10, the steps the scanner can take.
        int maxDpi = 2900;
        // the items are made once; NoteScanner relabels them for the scanner found
        public List<ResolutionChoice> Resolutions { get; } = Enumerable.Range(1, 10)
            .Select(n => new ResolutionChoice { Value = n, Label = ResolutionLabel(2900, n) }).ToList();
        static string ResolutionLabel(int max, int n) { return n == 1 ? max + " dpi (full)" : max / n + " dpi"; }
        int step = 1;  // the Resolution setting: the scanner's maximum divided by this (1 = full)
        public int Step { get { return step; } set { SetField(ref step, value); } }

        /// The last scanner's slide mount adapter: MA-20 on the LS-40, MA-21 on the LS-50 and LS-5000.
        string mountAdapter = "MA-20";
        // the slide mount adapter's name for a scanner name; "" (none found yet) counts as the LS-40
        static string MountAdapter(string scanner)
        {
            return string.IsNullOrEmpty(scanner) || scanner.Contains("LS-40") ? "MA-20" : "MA-21";
        }

        /// After a check found the scanner: its resolutions and its slide mount adapter (kept
        /// after it goes, so the menus don't change under the user).
        void NoteScanner(Engine.Status s)
        {
            mountAdapter = MountAdapter(s.Scanner);
            if (s.MaxDpi <= 0 || s.MaxDpi == maxDpi) return;
            maxDpi = s.MaxDpi;
            foreach (var r in Resolutions) r.Label = ResolutionLabel(maxDpi, r.Value);
        }

        public List<Choice> Rotations { get; } = new List<Choice>
        {
            new Choice { Value = 0, Label = "None" }, new Choice { Value = 90, Label = "90° right" },
            new Choice { Value = 180, Label = "180°" }, new Choice { Value = 270, Label = "90° left" },
        };
        int rotate;  // degrees clockwise: 0, 90, 180, 270
        public int Rotate { get { return rotate; } set { SetField(ref rotate, value); } }

        bool dust = true;  // infrared dust removal (B&W: from the picture)
        public bool Dust { get { return dust; } set { SetField(ref dust, value); } }

        bool color = true;
        public bool Color { get { return color; } set { SetField(ref color, value); } }

        /// Exposure in half stops on top of the metered exposure (0 = Auto). Not saved: each
        /// launch starts at Auto, like the other scan settings.
        public List<Choice> Exposures { get; } = new List<Choice>
        {
            new Choice { Value = -4, Label = "−2 stops (darker)" }, new Choice { Value = -3, Label = "−1½ stops" },
            new Choice { Value = -2, Label = "−1 stop" }, new Choice { Value = -1, Label = "−½ stop" },
            new Choice { Value = 0, Label = "Auto (metered)" },
            new Choice { Value = 1, Label = "+½ stop" }, new Choice { Value = 2, Label = "+1 stop" },
            new Choice { Value = 3, Label = "+1½ stops" }, new Choice { Value = 4, Label = "+2 stops (brighter)" },
        };
        int exposureHalfStops;
        public int ExposureHalfStops { get { return exposureHalfStops; } set { SetField(ref exposureHalfStops, value); } }

        bool simulate;
        public bool Simulate
        {
            get { return simulate; }
            set
            {
                if (!SetField(ref simulate, value)) return;
                Settings.Set("simulate", value);
                Raise("CanChangeSimulateStrip");
            }
        }
        // the strip setting applies only to the simulator, and not during a batch
        public bool CanChangeSimulateStrip { get { return simulate && !batch; } }

        bool simulateStrip;
        public bool SimulateStrip
        {
            get { return simulateStrip; }
            set { if (SetField(ref simulateStrip, value)) Settings.Set("simulateStrip", value); }
        }

        /// Off: a scan saves only the finished picture (NAME.tif). On: also the raw scan and
        /// infrared, so it can be processed again later (NAME.tif raw, NAME_final.tif finished).
        bool keepRaw;
        public bool KeepRaw
        {
            get { return keepRaw; }
            set { if (SetField(ref keepRaw, value)) Settings.Set("keepRaw", value); }
        }

        // ------------------------------------------------------------------ state

        bool busy;  // a job is running: one at a time
        public bool Busy
        {
            get { return busy; }
            private set
            {
                if (!SetField(ref busy, value)) return;
                Raise("NotBusy");
                CommandManager.InvalidateRequerySuggested();
            }
        }
        public bool NotBusy { get { return !busy; } }

        /// Batch scanning (Scanner > Batch Scan Slides): each slide put in the slide mount adapter is scanned
        /// with the settings as they were when it started, which stay locked until it stops.
        bool batch;
        public bool Batch
        {
            get { return batch; }
            private set
            {
                if (!SetField(ref batch, value)) return;
                Raise("NotBatch");
                Raise("CancelText");
                Raise("CanChangeSimulateStrip");
                CommandManager.InvalidateRequerySuggested();
            }
        }
        public bool NotBatch { get { return !batch; } }
        public string CancelText { get { return batch ? "Stop Batch" : "Cancel"; } }

        long batchCount;  // shown in full: the status bar fits a 10-digit count (MinWidth)
        public long BatchCount { get { return batchCount; } private set { if (SetField(ref batchCount, value)) Raise("BatchText"); } }
        public string BatchText { get { return "Batch · " + batchCount.ToString("N0", CultureInfo.CurrentCulture) + " scanned"; } }

        /// The adapter the last check found ("Mount" = the slide mount adapter), null if none.
        string adapterName;
        void SetAdapter(string name)
        {
            adapterName = name;
            Raise("BatchAvailable");
            CommandManager.InvalidateRequerySuggested();
        }

        /// Batch scanning is offered only when the last check found the slide mount
        /// adapter (it's checked again when it starts, on every poll and in every scan).
        public bool BatchAvailable { get { return adapterName == "Mount"; } }

        // the job's stage and progress (0..1; < 0 unknown) for the status bar
        string stage = "";
        public string Stage { get { return stage; } private set { if (SetField(ref stage, value)) Raise("StageText"); } }

        double fraction = -1;
        public double Fraction
        {
            get { return fraction; }
            private set
            {
                if (!SetField(ref fraction, value)) return;
                Raise("Indeterminate");
                Raise("Percent");
                Raise("StageText");
            }
        }
        public bool Indeterminate { get { return fraction < 0; } }
        public double Percent { get { return Math.Max(0, fraction) * 100; } }
        public string StageText
        {
            get { return fraction >= 0 ? string.Format(CultureInfo.CurrentCulture, "{0} {1}%", stage, (int)(fraction * 100)) : stage; }
        }

        string statusText = "Press Check to find the scanner.";
        public string StatusText { get { return statusText; } private set { SetField(ref statusText, value); } }

        public ObservableCollection<LogLine> Log { get; } = new ObservableCollection<LogLine>();
        public ObservableCollection<FileItem> Files { get; } = new ObservableCollection<FileItem>();

        /// The picture in the viewer; setting it selects it in the recent scans and loads it.
        string shown;
        public string Shown
        {
            get { return shown; }
            set
            {
                if (!SetField(ref shown, value)) return;
                Raise("ShownName");
                SelectedFile = Files.FirstOrDefault(f => string.Equals(f.Path, value, StringComparison.OrdinalIgnoreCase));
                LoadShownImage();
            }
        }
        public string ShownName { get { return shown == null ? "" : Path.GetFileName(shown); } }

        BitmapSource shownImage;
        public BitmapSource ShownImage { get { return shownImage; } private set { SetField(ref shownImage, value); } }

        /// The recent scan picked; picking one shows it.
        FileItem selectedFile;
        public FileItem SelectedFile
        {
            get { return selectedFile; }
            set
            {
                if (!SetField(ref selectedFile, value)) return;
                if (value != null) Shown = value.Path;
            }
        }

        bool showLog;  // hidden at launch
        public bool ShowLog { get { return showLog; } set { SetField(ref showLog, value); } }

        bool showThumbnails;  // the strip of recent scans, hidden at launch
        public bool ShowThumbnails
        {
            get { return showThumbnails; }
            set { if (SetField(ref showThumbnails, value) && value) LoadThumbnails(); }
        }

        /// (title, message) for an alert.
        public event Action<string, string> ErrorRaised;

        public ICommand CheckCommand { get; }
        public ICommand PreviewCommand { get; }
        public ICommand ScanCommand { get; }
        public ICommand LoadCommand { get; }
        public ICommand EjectCommand { get; }
        public ICommand CancelCommand { get; }
        public ICommand BatchCommand { get; }
        public ICommand ShowFolderCommand { get; }

        // ------------------------------------------------------------------ engine plumbing

        /// Adds a line to the log, keeping the last 2000.
        void Append(int level, string text)
        {
            Log.Add(new LogLine { Level = level, Text = text });
            while (Log.Count > 2000) Log.RemoveAt(0);
        }

        /// The whole log, for Copy All.
        public string LogText()
        {
            var sb = new StringBuilder();
            foreach (var l in Log) sb.AppendLine(l.Text);
            return sb.ToString();
        }

        /// The scanner to use: USB, or the simulator (a slide, or a strip in the SA-21). The
        /// simulator is an LS-40 unless COOLSCAN_SIM_MODEL (read by the engine) says LS-50 or LS-5000.
        Engine.Connection Connection
        {
            get
            {
                return new Engine.Connection
                {
                    simulate = simulate ? 1 : 0, sim_frames = 1, sim_brightness = 1.6, sim_strip = simulateStrip ? 1 : 0,
                };
            }
        }

        /// A running job's cancel flag: set on the UI thread, read on the job's thread.
        sealed class Job
        {
            public volatile bool Cancelled;
        }

        Job job;  // the running job, for Cancel

        /// Runs `work` off the UI thread with the UI marked busy. Does nothing while another job
        /// runs. Afterwards the files are listed again.
        void Run(string title, Action<Job> work)
        {
            if (Busy) return;
            Busy = true;
            Stage = title;
            Fraction = -1;
            var j = new Job();
            job = j;
            Append(Engine.LOG_INFO, "— " + title + " —");
            Task.Run(() =>
            {
                try { work(j); }
                catch (Exception e)  // e.g. the engine DLL missing beside the app
                {
                    ui.BeginInvoke(new Action(() => ShowError(e.Message)));
                }
                finally
                {
                    ui.BeginInvoke(new Action(() =>
                    {
                        Busy = false;
                        Stage = "";
                        Fraction = -1;
                        job = null;
                        RefreshFiles();
                    }));
                }
            });
        }

        /// The progress callback for a job: shows the stage on the UI thread (not once cancelled,
        /// so "Stopping…" stays) and answers false to cancel.
        Func<string, double, bool> Progress(Job j)
        {
            return (s, f) =>
            {
                if (!j.Cancelled)
                    ui.BeginInvoke(new Action(() =>
                    {
                        if (j.Cancelled) return;
                        Stage = s;
                        Fraction = f;
                    }));
                return !j.Cancelled;
            };
        }

        /// Asks the running job to stop: the engine sees it at its next progress call, a batch
        /// also between polls.
        public void Cancel()
        {
            if (job == null) return;
            job.Cancelled = true;
            Stage = "Stopping…";
            Fraction = -1;
        }

        // ------------------------------------------------------------------ actions

        bool launched;  // CheckOnLaunch has run

        /// Look for the scanner once when the window first appears.
        public void CheckOnLaunch()
        {
            if (launched) return;
            launched = true;
            Check();
        }

        /// Asks the scanner what it is and what's in it, for Device Status and the menus.
        public void Check() { Check(true); }

        /// `alertDriver`: say so in an alert when the scanner needs its driver (not right after
        /// removing it on purpose).
        void Check(bool alertDriver)
        {
            var conn = Connection;
            Run("Check", j =>
            {
                Engine.Status st;
                int rc = Engine.Check(conn, out st);
                // Couldn't open it: is it there but without WinUSB?
                string driverText = "";
                int driver = rc != Engine.OK && conn.simulate == 0 ? Engine.DriverStatus(out driverText) : -1;
                ui.BeginInvoke(new Action(() =>
                {
                    DriverNeeded = driver == Engine.DRIVER_NONE || driver == Engine.DRIVER_OTHER;
                    SetAdapter(rc == Engine.OK ? st.AdapterName : null);
                    if (rc == Engine.OK) StatusText = Describe(st);
                    else if (DriverNeeded)
                    {
                        StatusText = "Scanner found, but it needs its driver.";
                        Append(Engine.LOG_WARNING, driverText);
                        if (alertDriver)
                            ShowError("Windows needs its own WinUSB driver attached to the scanner, once. Press Install "
                                      + "Driver… and confirm the administrator prompt.", "Scanner Driver Needed");
                    }
                    else
                    {
                        StatusText = rc == Engine.NOT_FOUND ? "Scanner not found." : "Couldn't connect to the scanner.";
                        Failed(rc, st.Error);
                    }
                }));
            });
        }

        bool driverNeeded;
        /// The scanner is on USB but has no WinUSB driver: the sidebar offers Install Driver….
        public bool DriverNeeded { get { return driverNeeded; } private set { SetField(ref driverNeeded, value); } }

        /// (title, message) for an information alert.
        public event Action<string, string> NoticeRaised;

        /// Installs or removes the scanner's WinUSB driver through an administrator prompt
        /// (DriverHelper), then checks the scanner again.
        public void ChangeDriver(bool install)
        {
            Run(install ? "Install Driver" : "Remove Driver", j =>
            {
                string message;
                int rc = DriverHelper.Run(install ? "install" : "remove", out message);
                ui.BeginInvoke(new Action(() =>
                {
                    Append(rc == Engine.OK ? Engine.LOG_INFO : rc == DriverHelper.DECLINED ? Engine.LOG_WARNING : Engine.LOG_ERROR,
                           message);
                    if (rc == Engine.OK)
                    {
                        var h = NoticeRaised;
                        if (h != null) h(install ? "Scanner Driver Installed" : "Scanner Driver Removed", message);
                    }
                    else if (rc == Engine.NOT_FOUND)
                        ShowError("Connect the scanner, switch it on and wait about 30 seconds, then try again.",
                                  "Scanner Not Found");
                    else if (rc != DriverHelper.DECLINED)
                        ShowError(message, install ? "Couldn't Install the Driver" : "Couldn't Remove the Driver");
                    // after the job ends, look again (at Background priority, so after Run has
                    // cleared Busy; Check does nothing while busy)
                    ui.BeginInvoke(new Action(() => Check(install)), DispatcherPriority.Background);
                }));
            });
        }

        void LoadFilm() { Simple("Load", (Engine.Connection c, out string e) => Engine.Load(c, out e)); }
        void EjectFilm() { Simple("Eject", (Engine.Connection c, out string e) => Engine.Eject(c, out e)); }

        /// An engine call that takes only the connection and gives an error (eject, load).
        delegate int SimpleCall(Engine.Connection c, out string error);

        void Simple(string title, SimpleCall call)
        {
            var conn = Connection;
            Run(title, j =>
            {
                string err;
                int rc = call(conn, out err);
                ui.BeginInvoke(new Action(() =>
                {
                    if (rc != Engine.OK) Failed(rc, err);
                    // after the job ends, look again (film loaded or not; at Background priority,
                    // so after Run has cleared Busy)
                    ui.BeginInvoke(new Action(Check), DispatcherPriority.Background);
                }));
            });
        }

        void Preview() { Scan(true); }

        /// Previews (and a strip's survey) are only for looking at, so they don't go in the
        /// scans folder, which holds only finished pictures (user's choice, 2026-12-13): they
        /// go here, and each preview replaces the last.
        static readonly string PreviewFolder = Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "FrameForty", "Previews");

        /// The path for the next preview, with the earlier previews deleted.
        static string FreshPreviewPath()
        {
            Directory.CreateDirectory(PreviewFolder);
            foreach (var f in Directory.GetFiles(PreviewFolder, "preview*.png"))
            {
                try { File.Delete(f); } catch (IOException) { } catch (UnauthorizedAccessException) { }
            }
            return Path.Combine(PreviewFolder, "preview.png");
        }

        /// Scans (or previews) what's in the scanner with the current settings. A scan goes in the
        /// folder under the Name, or a dated name, made unique.
        void Scan(bool preview)
        {
            string outPath;
            try { outPath = preview ? FreshPreviewPath() : Path.Combine(folder, UniqueName(CleanName.Length == 0 ? DefaultName() : CleanName) + ".tif"); }
            catch (Exception e)
            {
                ShowError(e.Message);
                return;
            }
            var o = ScanOptionsFor(preview, outPath);
            var conn = Connection;
            Run(preview ? "Preview" : "Scan", j =>
            {
                Engine.ScanResult result;
                int rc = Engine.Scan(conn, o, Progress(j), out result);
                Finish(rc, result);
            });
        }

        /// The settings of a scan or preview, taken on the UI thread for a job to use.
        Engine.ScanOptions ScanOptionsFor(bool preview, string outPath)
        {
            int filmCode = film == FilmChoice.Auto ? -1 : film == FilmChoice.Negative ? 1 : 0;
            return new Engine.ScanOptions
            {
                Preview = preview,
                Dpi = preview || step <= 1 ? 0 : maxDpi / step,
                Film = preview && film == FilmChoice.Auto ? 0 : filmCode,
                Rotate = rotate,
                Infrared = dust && !preview,
                Dust = dust && !preview,
                Color = color && !preview,
                KeepRaw = keepRaw,
                ExposureEv = exposureHalfStops / 2.0,  // previews too, to see its effect
                StripPreview = true,
                OutPath = outPath,
            };
        }

        // ------------------------------------------------------------------ batch scanning

        /// Scanner > Batch Scan Slides: on starts watching for slides, off stops.
        void ToggleBatch()
        {
            if (batch) Cancel();
            else StartBatch();
        }

        /// Watches the scanner and scans each slide put in, with the settings as they are now,
        /// until stopped (Cancel or the menu item). Only with the slide mount adapter: it
        /// checks that before starting, on every poll and in every scan (the engine refuses a
        /// scan with any other adapter). A slide already in is scanned at once; after each scan
        /// the slide must be taken out before the next one counts, so none is scanned twice.
        public void StartBatch()
        {
            if (Busy || batch || !BatchAvailable) return;
            var conn = Connection;
            conn.sim_slide_feed = 1;  // the simulator takes each slide out and puts the next one in
            var o = ScanOptionsFor(false, null);
            o.SlidesOnly = true;
            string n = CleanName;
            Batch = true;
            BatchCount = 0;
            Run("Batch Scan", j =>
            {
                try { BatchLoop(j, conn, o, n); }
                finally
                {
                    ui.BeginInvoke(new Action(() =>
                    {
                        Append(Engine.LOG_INFO, "Batch scanning stopped: " + batchCount + " slide(s) scanned.");
                        Batch = false;
                    }));
                }
            });
        }

        /// The batch's job thread: checks the adapter, then polls the scanner about once a second
        /// (MediaCheck) and scans each slide put in, until cancelled or something fails.
        void BatchLoop(Job j, Engine.Connection conn, Engine.ScanOptions o, string n)
        {
            Action<Action> onUi = a => ui.BeginInvoke(a);
            Action<string> say = text => onUi(() =>
            {
                if (j.Cancelled) return;
                Stage = text;
                Fraction = -1;
            });
            Action<double> pause = seconds =>
            {
                var end = DateTime.UtcNow.AddSeconds(seconds);
                while (!j.Cancelled && DateTime.UtcNow < end) System.Threading.Thread.Sleep(100);
            };

            // The slide mount adapter, and nothing else, before anything is scanned.
            say("Checking the scanner");
            Engine.Status st;
            int rc = Engine.Check(conn, out st);
            if (rc != Engine.OK)
            {
                onUi(() =>
                {
                    SetAdapter(null);
                    Failed(rc, st.Error);
                });
                return;
            }
            onUi(() =>
            {
                SetAdapter(st.AdapterName);
                StatusText = Describe(st);
            });
            if (st.AdapterName != "Mount")
            {
                string has = st.AdapterName.Length == 0 ? "no adapter" : "the " + st.Adapter;
                string mount = MountAdapter(st.Scanner);
                onUi(() => ShowError("Batch scanning works only with the " + mount + " slide mount adapter, and the scanner has "
                                     + has + ". Put in the " + mount + ", press Check, then turn on batch scanning again.",
                                     "Batch Scanning Needs the Slide Adapter"));
                return;
            }

            Engine.KeepAwake(true);  // between scans too: a batch can wait a long time for the next slide
            try
            {
                bool waitForEmpty = false;  // after a scan: the slide must come out before the next one
                bool settled = true;        // a slide already in is scanned at once; one put in, after a second
                while (!j.Cancelled)
                {
                    string adapter, error;
                    bool filmIn;
                    int mrc = Engine.MediaCheck(conn, out adapter, out filmIn, out error);
                    if (j.Cancelled) break;
                    if (mrc != Engine.OK)
                    {
                        onUi(() => Failed(mrc, error));
                        return;
                    }
                    if (!filmIn)
                    {
                        waitForEmpty = false;
                        settled = false;
                        say("Waiting for a slide");
                        pause(1);
                        continue;
                    }
                    if (waitForEmpty)
                    {
                        say("Take out the slide");
                        pause(1);
                        continue;
                    }
                    if (!settled)  // just put in: let it settle, and look again before scanning
                    {
                        settled = true;
                        say("Slide in");
                        pause(1);
                        continue;
                    }
                    // The poll's adapter name is a quick look; "" (unread) is left to the scan's own check.
                    if (adapter.Length > 0 && adapter != "Mount")
                    {
                        onUi(() => ShowError("The slide mount adapter (" + mountAdapter + ") was taken out, so batch scanning stopped.",
                                             "Batch Scanning Stopped"));
                        return;
                    }
                    o.OutPath = Path.Combine(folder, UniqueName(n.Length == 0 ? DefaultName() : n) + ".tif");
                    say("Scanning");
                    Engine.ScanResult result;
                    int src = Engine.Scan(conn, o, Progress(j), out result);
                    if (src == Engine.OK)
                    {
                        waitForEmpty = true;
                        onUi(() => BatchCount++);
                        Finish(src, result);
                    }
                    else if (src == Engine.CANCELLED) return;
                    else if (src == Engine.NO_FILM)  // taken out before the scan began: wait for it, or the next one
                        onUi(() => Append(Engine.LOG_WARNING, "The slide was taken out before it was scanned."));
                    else
                    {
                        Finish(src, result);  // shows the error
                        return;
                    }
                }
            }
            finally { Engine.KeepAwake(false); }
        }

        /// Re-process a saved raw scan into NAME_final.tif (dust removal, negative conversion,
        /// colour correction), as `coolscan process` does.
        public void ProcessFile(string path)
        {
            string stem = Path.GetFileNameWithoutExtension(path);
            if (new[] { "_final", "_ir", "_proof", "_mask" }.Any(s => stem.EndsWith(s, StringComparison.OrdinalIgnoreCase)))
            {
                ShowError(Path.GetFileName(path) + " isn't a raw scan. Choose the scan itself (NAME.tif).");
                return;
            }
            int filmCode = film == FilmChoice.Auto ? -1 : film == FilmChoice.Negative ? 1 : 0;
            bool d = dust, c = color;
            Run("Process " + Path.GetFileName(path), j =>
            {
                Engine.ScanResult result;
                int rc = Engine.Process(path, d, c, filmCode, Progress(j), out result);
                Finish(rc, result);
            });
        }

        /// A job's end (from any thread): shows the picture it made, or the error (none when cancelled).
        void Finish(int rc, Engine.ScanResult result)
        {
            ui.BeginInvoke(new Action(() =>
            {
                if (rc == Engine.OK)
                {
                    if (!string.IsNullOrEmpty(result.ShowPath))
                    {
                        RefreshFiles();
                        if (string.Equals(shown, result.ShowPath, StringComparison.OrdinalIgnoreCase))
                            LoadShownImage();  // a new preview in the same file
                        else Shown = result.ShowPath;
                    }
                }
                else if (rc != Engine.CANCELLED) Failed(rc, result.Error);
            }));
        }

        // ------------------------------------------------------------------ files

        /// The Name setting with anything but letters, digits, - _ and . taken out.
        public string CleanName
        {
            get
            {
                var sb = new StringBuilder();
                foreach (char ch in name.Trim())
                    if (char.IsLetterOrDigit(ch) || ch == '-' || ch == '_' || ch == '.') sb.Append(ch);
                return sb.ToString();
            }
        }

        // the name when none is given: scan_YYYYMMDD_HHMMSS
        static string DefaultName() { return "scan_" + DateTime.Now.ToString("yyyyMMdd_HHmmss", CultureInfo.InvariantCulture); }

        /// `name`, or name-2, name-3 … so no earlier scan is overwritten (a scan's files are
        /// NAME.tif / .png, NAME_<n>.tif and NAME[_n]_final / _ir / _proof / _survey / _mask).
        public string UniqueName(string n)
        {
            string[] existing;
            try { existing = Directory.GetFiles(folder).Select(Path.GetFileName).ToArray(); }
            catch (Exception) { existing = new string[0]; }
            Func<string, bool> taken = candidate =>
            {
                var re = new Regex("^" + Regex.Escape(candidate) + @"(\.|_(\d+|final|ir|proof|survey|mask)\b)",
                                   RegexOptions.IgnoreCase | RegexOptions.CultureInvariant);
                return existing.Any(e => re.IsMatch(e));
            };
            if (!taken(n)) return n;
            int k = 2;
            while (taken(n + "-" + k)) k++;
            return n + "-" + k;
        }

        /// Lists the folder's pictures again for the recent scans (newest first, at most 60),
        /// keeping the items, and their thumbnails, of files already listed.
        public void RefreshFiles()
        {
            FileInfo[] infos;
            try { infos = new DirectoryInfo(folder).GetFiles(); }
            catch (Exception) { infos = new FileInfo[0]; }
            // Pictures worth showing: finished scans, previews and surveys; not the infrared or
            // mask files, and not a raw scan whose finished picture (NAME_final) is there too.
            var stems = new HashSet<string>(infos.Select(f => Path.GetFileNameWithoutExtension(f.Name)),
                                            StringComparer.OrdinalIgnoreCase);
            var keep = infos.Where(f =>
            {
                string ext = f.Extension.ToLowerInvariant(), stem = Path.GetFileNameWithoutExtension(f.Name);
                if (!(ext == ".png" || ext == ".jpg" || ext == ".tif" || ext == ".tiff")) return false;
                if (new[] { "_ir", "_mask", "_proof" }.Any(s => stem.EndsWith(s, StringComparison.OrdinalIgnoreCase))) return false;
                return !stems.Contains(stem + "_final");
            }).OrderByDescending(f => f.LastWriteTimeUtc).Take(60).Select(f => f.FullName).ToList();

            if (keep.SequenceEqual(Files.Select(f => f.Path))) return;
            var old = Files.ToDictionary(f => f.Path, StringComparer.OrdinalIgnoreCase);
            Files.Clear();
            foreach (var p in keep)
            {
                FileItem item;
                Files.Add(old.TryGetValue(p, out item) ? item : new FileItem { Path = p });
            }
            selectedFile = Files.FirstOrDefault(f => string.Equals(f.Path, shown, StringComparison.OrdinalIgnoreCase));
            Raise("SelectedFile");
            if (showThumbnails) LoadThumbnails();
        }

        /// Loads the missing thumbnails on a pool thread.
        void LoadThumbnails()
        {
            var todo = Files.Where(f => f.Thumbnail == null).ToList();
            if (todo.Count == 0) return;
            Task.Run(() =>
            {
                foreach (var f in todo)
                {
                    var img = ImageLoader.Load(f.Path, 160);
                    ui.BeginInvoke(new Action(() => f.Thumbnail = img));
                }
            });
        }

        int shownVersion;  // so a slow load can't replace a picture chosen after it

        void LoadShownImage()
        {
            int v = ++shownVersion;
            string path = shown;
            if (path == null)
            {
                ShownImage = null;
                return;
            }
            Task.Run(() =>
            {
                var img = ImageLoader.Load(path, 2400);
                ui.BeginInvoke(new Action(() => { if (v == shownVersion) ShownImage = img; }));
            });
        }

        /// Explorer with the shown picture selected if it's one of the scans (a preview lives
        /// elsewhere), or the scans folder.
        public void ShowInExplorer()
        {
            try
            {
                bool inFolder = shown != null && string.Equals(Path.GetFullPath(Path.GetDirectoryName(shown)).TrimEnd('\\'),
                                                               Path.GetFullPath(folder).TrimEnd('\\'), StringComparison.OrdinalIgnoreCase);
                if (inFolder && File.Exists(shown)) Process.Start("explorer.exe", "/select,\"" + shown + "\"");
                else Process.Start("explorer.exe", "\"" + folder + "\"");
            }
            catch (Exception e) { ShowError(e.Message); }
        }

        // ------------------------------------------------------------------ development aid

        /// For the snapshot hook: the simulator and a folder for this run only (not saved).
        public void UseForSession(bool sim, bool strip, string scanFolder)
        {
            simulate = sim;
            simulateStrip = strip;
            Raise("Simulate");
            Raise("SimulateStrip");
            if (scanFolder != null)
            {
                Directory.CreateDirectory(scanFolder);
                folder = scanFolder;
                Raise("Folder");
                RefreshFiles();
            }
        }

        /// Puts an alert's text in the log instead (the snapshot hook shows no alerts).
        public void LogError(string text) { Append(Engine.LOG_ERROR, text); }

        // ------------------------------------------------------------------ helpers

        /// Shows an alert (through ErrorRaised, which MainWindow handles).
        public void ShowError(string message, string title = "Something went wrong")
        {
            var h = ErrorRaised;
            if (h != null) h(title, message);
        }

        /// An engine call failed: a short message when there's simply no scanner on USB (the
        /// engine's full text is in the log), the engine's own message otherwise.
        void Failed(int rc, string message)
        {
            if (rc == Engine.NOT_FOUND)
            {
                StatusText = "Scanner not found.";
                SetAdapter(null);
                ShowError("Connect the scanner, switch it on and wait about 30 seconds, then press Check.",
                          "Scanner Not Found");
            }
            else ShowError(string.IsNullOrEmpty(message) ? "The scanner reported an error. The log has details." : message);
        }

        /// One short line, e.g. "LS-40 ED · SA-21 strip · film loaded"; firmware and focus go
        /// to the log.
        string Describe(Engine.Status s)
        {
            NoteScanner(s);
            string scanner = s.Scanner.Replace("Nikon ", "");
            Append(Engine.LOG_INFO, s.Scanner + ", firmware " + s.Firmware + "; " + s.Adapter
                   + (s.Focus >= 0 ? "; focus " + s.Focus : ""));
            string adapter;
            switch (s.AdapterName)
            {
                case "Mount": adapter = MountAdapter(s.Scanner) + " slides"; break;
                case "6Strip": adapter = "SA-21 strip"; break;
                case "": adapter = "no adapter"; break;
                default: adapter = s.Adapter; break;
            }
            return string.Join(" · ", scanner, adapter, s.FilmLoaded ? "film loaded" : "no film");
        }
    }
}
