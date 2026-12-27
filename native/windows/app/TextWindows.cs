// SPDX-License-Identifier: GPL-2.0-only
// The Help window and the About box. Their text is Resources\Help.txt and About.txt
// (embedded), so the wording can change without touching the code.
using System;
using System.IO;
using System.Reflection;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Documents;
using System.Windows.Media;

namespace FrameForty
{
    static class TextWindows
    {
        static Window help;  // the open Help window, if any: there's only ever one

        /// The text of an embedded Resources\NAME.txt, or a line saying it's missing.
        public static string Load(string name)
        {
            using (var s = Assembly.GetExecutingAssembly().GetManifestResourceStream("FrameForty." + name + ".txt"))
            {
                if (s == null) return name + ".txt is missing from the app.";
                using (var r = new StreamReader(s)) return r.ReadToEnd().Trim();
            }
        }

        /// Short lines standing alone after a blank line (no final full stop) are headings: bold.
        static FlowDocument Styled(string text)
        {
            var doc = new FlowDocument
            {
                FontFamily = SystemFonts.MessageFontFamily,
                FontSize = 14,
                PagePadding = new Thickness(24),
                TextAlignment = TextAlignment.Left,
                Background = SystemColors.WindowBrush,
                Foreground = SystemColors.WindowTextBrush,
            };
            string[] lines = text.Replace("\r\n", "\n").Split('\n');
            for (int i = 0; i < lines.Length; i++)
            {
                string line = lines[i];
                if (line.Length == 0) continue;
                bool heading = (i == 0 || lines[i - 1].Length == 0) && line.Length < 40 && !line.StartsWith("-")
                               && ".:;".IndexOf(line[line.Length - 1]) < 0;
                var p = new Paragraph(new Run(line)) { Margin = new Thickness(0, heading && i > 0 ? 14 : 0, 0, 4) };
                if (heading)
                {
                    p.FontWeight = FontWeights.Bold;
                    p.FontSize = i == 0 ? 20 : 15;
                }
                doc.Blocks.Add(p);
            }
            return doc;
        }

        /// Opens the Help window, or brings it forward if it's open.
        public static void ShowHelp(Window owner)
        {
            if (help != null)
            {
                help.Activate();
                return;
            }
            help = new Window
            {
                Title = "FrameForty Help",
                Width = 640,
                Height = 700,
                Owner = owner,
                WindowStartupLocation = WindowStartupLocation.CenterOwner,
                ShowInTaskbar = false,
                Content = new FlowDocumentScrollViewer
                {
                    Document = Styled(Load("Help")),
                    VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
                    IsToolBarVisible = false,
                },
            };
            help.Closed += (s, e) => help = null;
            help.Show();
        }

        // the app icon's largest size, for the About box
        static ImageSource LargestIcon()
        {
            var dec = System.Windows.Media.Imaging.BitmapDecoder.Create(new Uri("pack://application:,,,/Resources/FrameForty.ico"),
                System.Windows.Media.Imaging.BitmapCreateOptions.None, System.Windows.Media.Imaging.BitmapCacheOption.OnLoad);
            System.Windows.Media.Imaging.BitmapFrame best = null;
            foreach (var f in dec.Frames)
                if (best == null || f.PixelWidth > best.PixelWidth) best = f;
            return best;
        }

        public static void ShowAbout(Window owner) { CreateAbout(owner).ShowDialog(); }

        /// The About box: icon, name, version (AssemblyInformationalVersion) and About.txt.
        public static Window CreateAbout(Window owner)
        {
            var version = Assembly.GetExecutingAssembly().GetCustomAttribute<AssemblyInformationalVersionAttribute>();
            var panel = new StackPanel { Margin = new Thickness(28, 20, 28, 20) };
            panel.Children.Add(new Image
            {
                Source = LargestIcon(),
                Width = 96, Height = 96, Margin = new Thickness(0, 0, 0, 8),
            });
            panel.Children.Add(new TextBlock
            {
                Text = "FrameForty", FontSize = 20, FontWeight = FontWeights.Bold, HorizontalAlignment = HorizontalAlignment.Center,
            });
            panel.Children.Add(new TextBlock
            {
                Text = "Version " + (version != null ? version.InformationalVersion : "?"),
                HorizontalAlignment = HorizontalAlignment.Center, Margin = new Thickness(0, 2, 0, 14),
                Foreground = SystemColors.GrayTextBrush,
            });
            panel.Children.Add(new TextBlock
            {
                Text = Load("About").Replace("\r\n", "\n"),
                TextWrapping = TextWrapping.Wrap, TextAlignment = TextAlignment.Center, FontSize = 12,
            });
            var ok = new Button { Content = "OK", IsDefault = true, IsCancel = true, MinWidth = 80, Padding = new Thickness(10, 3, 10, 3),
                                  HorizontalAlignment = HorizontalAlignment.Center, Margin = new Thickness(0, 18, 0, 0) };
            panel.Children.Add(ok);
            var w = new Window
            {
                Title = "About FrameForty",
                Width = 440,
                SizeToContent = SizeToContent.Height,
                ResizeMode = ResizeMode.NoResize,
                Owner = owner,
                WindowStartupLocation = WindowStartupLocation.CenterOwner,
                ShowInTaskbar = false,
                Content = panel,
            };
            ok.Click += (s, e) => w.Close();
            return w;
        }

        /// For the snapshot hook.
        public static Window HelpWindow { get { return help; } }
    }
}
