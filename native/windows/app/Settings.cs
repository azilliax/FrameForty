// SPDX-License-Identifier: GPL-2.0-only
// Settings kept between launches: %APPDATA%\FrameForty\settings.txt, one key=value per line.
using System;
using System.Collections.Generic;
using System.IO;
using System.Text;

namespace FrameForty
{
    /// Read once at launch; every Set writes the whole file again. Used from the UI thread.
    static class Settings
    {
        static readonly string FilePath = Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData), "FrameForty", "settings.txt");
        static readonly Dictionary<string, string> values = Load();

        static Dictionary<string, string> Load()
        {
            var d = new Dictionary<string, string>();
            try
            {
                foreach (var line in File.ReadAllLines(FilePath, Encoding.UTF8))
                {
                    int eq = line.IndexOf('=');
                    if (eq > 0) d[line.Substring(0, eq)] = line.Substring(eq + 1);
                }
            }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
            return d;
        }

        static void Save()
        {
            try
            {
                Directory.CreateDirectory(Path.GetDirectoryName(FilePath));
                var sb = new StringBuilder();
                foreach (var kv in values) sb.Append(kv.Key).Append('=').Append(kv.Value).Append('\n');
                File.WriteAllText(FilePath, sb.ToString(), new UTF8Encoding(false));
            }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
        }

        /// The saved value, or `fallback` if there is none.
        public static string Get(string key, string fallback = null)
        {
            string v;
            return values.TryGetValue(key, out v) ? v : fallback;
        }

        // booleans are saved as "1" and "0"
        public static bool GetBool(string key) { return Get(key) == "1"; }

        public static void Set(string key, string value)
        {
            values[key] = value;
            Save();
        }

        public static void Set(string key, bool value) { Set(key, value ? "1" : "0"); }
    }
}
