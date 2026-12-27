// SPDX-License-Identifier: GPL-2.0-only
// The main window's code: alerts, the log's scrolling, keyboard shortcuts the XAML can't bind,
// quitting during a job, and the dialogs. The rest is bound to ScannerModel in MainWindow.xaml.
using System;
using System.Collections.Specialized;
using System.ComponentModel;
using System.Linq;
using System.Windows;
using System.Windows.Input;
using Microsoft.Win32;

namespace FrameForty
{
    /// The main window, laid out in MainWindow.xaml; its DataContext is the ScannerModel.
    public partial class MainWindow : Window
    {
        readonly ScannerModel model = new ScannerModel();

        public MainWindow()
        {
            InitializeComponent();
            DataContext = model;
            model.ErrorRaised += (title, message) =>
            {
                if (Snapshot.Requested) model.LogError(title + ": " + message);  // no alert to block the run
                else MessageBox.Show(this, message, title, MessageBoxButton.OK,
                                     title == "Scanner Not Found" ? MessageBoxImage.Information : MessageBoxImage.Warning);
            };
            // Keep the newest log line in view. Not from inside CollectionChanged: this handler
            // can run before the ListBox has seen the new line, and scrolling then makes WPF
            // throw "An ItemsControl is inconsistent with its items source". So scroll once
            // the change is through, and once per burst of lines.
            ((INotifyCollectionChanged)model.Log).CollectionChanged += (s, e) => ScrollLogSoon();
            LogList.IsVisibleChanged += (s, e) => ScrollLogSoon();
            model.NoticeRaised += (title, message) =>
            {
                if (Snapshot.Requested) model.LogError(title + ": " + message);
                else MessageBox.Show(this, message, title, MessageBoxButton.OK, MessageBoxImage.Information);
            };
            if (Snapshot.Requested) Snapshot.Prepare(this, model);
            ContentRendered += (s, e) =>
            {
                model.CheckOnLaunch();
                if (Snapshot.Requested) Snapshot.Run(this, model);
            };
            Closing += OnClosing;

            // shortcuts for menu items handled here rather than by a model command
            InputBindings.Add(new KeyBinding(new Command(OpenProcessDialog, () => !model.Busy), Key.O, ModifierKeys.Control));
            InputBindings.Add(new KeyBinding(new Command(ShowHelp), Key.F1, ModifierKeys.None));
            InputBindings.Add(new KeyBinding(new Command(() => model.ShowThumbnails = !model.ShowThumbnails),
                                             Key.R, ModifierKeys.Control | ModifierKeys.Alt));
            InputBindings.Add(new KeyBinding(new Command(() => model.ShowLog = !model.ShowLog),
                                             Key.L, ModifierKeys.Control | ModifierKeys.Alt));
            LogList.InputBindings.Add(new KeyBinding(new Command(CopySelectedLog), Key.C, ModifierKeys.Control));
        }

        bool logScrollPending;  // a scroll to the newest log line is queued

        void ScrollLogSoon()
        {
            if (logScrollPending) return;
            logScrollPending = true;
            Dispatcher.BeginInvoke(new Action(() =>
            {
                logScrollPending = false;
                if (LogList.IsVisible && model.Log.Count > 0) LogList.ScrollIntoView(model.Log[model.Log.Count - 1]);
            }), System.Windows.Threading.DispatcherPriority.Background);
        }

        bool closeWhenIdle;  // the person chose to quit: close once the job has stopped

        /// Killing a scan mid-transfer hangs the scanner (it needs a power cycle then), so
        /// quitting during a job stops it cleanly between reads first, then closes.
        void OnClosing(object sender, CancelEventArgs e)
        {
            if (!model.Busy) return;
            e.Cancel = true;
            if (closeWhenIdle) return;
            var answer = MessageBox.Show(this,
                "A job is still running. Stop it and quit?\n\nFrameForty stops the scanner cleanly first, which can take a few seconds.",
                "FrameForty", MessageBoxButton.YesNo, MessageBoxImage.Question, MessageBoxResult.No);
            if (answer != MessageBoxResult.Yes) return;
            closeWhenIdle = true;
            model.PropertyChanged += (s, a) =>
            {
                if (a.PropertyName == "Busy" && !model.Busy) Dispatcher.BeginInvoke(new Action(Close));
            };
            model.Cancel();
        }

        /// File > Process a Saved Scan…: picks a raw scan and has the model process it.
        void OpenProcessDialog()
        {
            var dialog = new OpenFileDialog
            {
                Title = "Choose a raw scan (not a _final, _ir or proof file)",
                Filter = "TIFF scans (*.tif;*.tiff)|*.tif;*.tiff",
                InitialDirectory = model.Folder,
            };
            if (dialog.ShowDialog(this) == true) model.ProcessFile(dialog.FileName);
        }

        void ProcessFile_Click(object sender, RoutedEventArgs e) { OpenProcessDialog(); }

        void Exit_Click(object sender, RoutedEventArgs e) { Close(); }

        void ChooseFolder_Click(object sender, RoutedEventArgs e)
        {
            string picked = FolderPicker.Pick(this, "Choose the folder for scans", model.Folder);
            if (picked != null) model.Folder = picked;
        }

        // Install: Windows' administrator prompt is the confirmation. Remove asks first, as the
        // scanner can't be used without the driver.
        void InstallDriver_Click(object sender, RoutedEventArgs e) { model.ChangeDriver(true); }

        void RemoveDriver_Click(object sender, RoutedEventArgs e)
        {
            var answer = MessageBox.Show(this,
                "Remove the WinUSB driver from the scanner?\n\n" +
                "FrameForty can't use the scanner without it. Windows will list the scanner under Other devices, " +
                "without a driver, as it was before the driver was installed. You can install it again at any time " +
                "(Scanner > Install Scanner Driver…).\n\nWindows will ask for administrator permission.",
                "Remove Scanner Driver", MessageBoxButton.YesNo, MessageBoxImage.Question, MessageBoxResult.No);
            if (answer == MessageBoxResult.Yes) model.ChangeDriver(false);
        }

        void ShowHelp() { TextWindows.ShowHelp(this); }

        void Help_Click(object sender, RoutedEventArgs e) { ShowHelp(); }

        void About_Click(object sender, RoutedEventArgs e) { TextWindows.ShowAbout(this); }

        /// Copies the selected log lines, in log order rather than the order they were selected.
        void CopySelectedLog()
        {
            var lines = LogList.SelectedItems.Cast<LogLine>().OrderBy(l => model.Log.IndexOf(l)).Select(l => l.Text);
            string text = string.Join(Environment.NewLine, lines);
            if (text.Length > 0) Clipboard.SetText(text);
        }

        void CopyLog_Click(object sender, RoutedEventArgs e) { CopySelectedLog(); }

        void CopyAllLog_Click(object sender, RoutedEventArgs e)
        {
            string text = model.LogText();
            if (text.Length > 0) Clipboard.SetText(text);
        }
    }
}
