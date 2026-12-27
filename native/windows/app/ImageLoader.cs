// SPDX-License-Identifier: GPL-2.0-only
// Pictures for the viewer and the recent-scans strip, scaled down and cached by file and
// modification time (a 2900 dpi scan is a 70 MB 16-bit TIFF).
//
// 16-bit files are reduced to 8 bits by taking the high byte, not through WPF's pixel-format
// conversion: WPF treats 48-bit RGB as linear (gamma 1.0) and would brighten the finished
// sRGB pictures. The scans' samples are already gamma-encoded (finished) or meant to be
// shown as stored (raw), the same as the macOS app draws them.
using System;
using System.Collections.Generic;
using System.IO;
using System.Windows.Media;
using System.Windows.Media.Imaging;

namespace FrameForty
{
    static class ImageLoader
    {
        // the cache: at most CacheEntries pictures, the oldest dropped first; `gate` guards both
        static readonly object gate = new object();
        static readonly Dictionary<string, BitmapSource> cache = new Dictionary<string, BitmapSource>();
        static readonly LinkedList<string> order = new LinkedList<string>();
        const int CacheEntries = 80;

        /// The picture at `path`, at most `maxPixels` on its long side; null if it can't be read.
        /// Safe to call from any thread (the result is frozen).
        public static BitmapSource Load(string path, int maxPixels)
        {
            string key;
            try { key = path + "|" + File.GetLastWriteTimeUtc(path).Ticks + "|" + maxPixels; }
            catch (Exception) { return null; }
            lock (gate)
            {
                BitmapSource hit;
                if (cache.TryGetValue(key, out hit)) return hit;
            }
            BitmapSource img;
            try { img = Decode(path, maxPixels); }
            catch (Exception) { return null; }
            lock (gate)
            {
                cache[key] = img;
                order.AddLast(key);
                while (order.Count > CacheEntries)
                {
                    cache.Remove(order.First.Value);
                    order.RemoveFirst();
                }
            }
            return img;
        }

        /// Reads the file (shared, so a file being written or deleted doesn't fail) and scales it down.
        static BitmapSource Decode(string path, int maxPixels)
        {
            BitmapFrame frame;
            using (var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
            {
                var dec = BitmapDecoder.Create(fs, BitmapCreateOptions.PreservePixelFormat | BitmapCreateOptions.IgnoreColorProfile,
                                               BitmapCacheOption.OnLoad);
                frame = dec.Frames[0];
            }
            int w = frame.PixelWidth, h = frame.PixelHeight;
            byte[] bgr = ToBgr24(frame, w, h);
            double scale = Math.Min(1.0, (double)maxPixels / Math.Max(w, h));
            int tw = Math.Max(1, (int)Math.Round(w * scale)), th = Math.Max(1, (int)Math.Round(h * scale));
            byte[] small = tw == w && th == h ? bgr : BoxDownsample(bgr, w, h, tw, th);
            var bmp = BitmapSource.Create(tw, th, 96, 96, PixelFormats.Bgr24, null, small, tw * 3);
            bmp.Freeze();
            return bmp;
        }

        /// The pixels as 8-bit BGR: 16-bit formats by their high byte (see the top of the file),
        /// any other through WPF's conversion.
        static byte[] ToBgr24(BitmapSource src, int w, int h)
        {
            var f = src.Format;
            int channels = f == PixelFormats.Rgb48 ? 3 : f == PixelFormats.Gray16 ? 1
                         : f == PixelFormats.Rgba64 || f == PixelFormats.Prgba64 ? 4 : 0;
            var outp = new byte[w * h * 3];
            if (channels > 0)
            {
                var px = new ushort[w * h * channels];
                src.CopyPixels(px, w * channels * 2, 0);
                for (int i = 0, o = 0; i < px.Length; i += channels, o += 3)
                {
                    if (channels == 1)
                    {
                        byte g = (byte)(px[i] >> 8);
                        outp[o] = g; outp[o + 1] = g; outp[o + 2] = g;
                    }
                    else
                    {
                        outp[o] = (byte)(px[i + 2] >> 8);
                        outp[o + 1] = (byte)(px[i + 1] >> 8);
                        outp[o + 2] = (byte)(px[i] >> 8);
                    }
                }
                return outp;
            }
            var conv = new FormatConvertedBitmap(src, PixelFormats.Bgr24, null, 0);
            conv.CopyPixels(outp, w * 3, 0);
            return outp;
        }

        /// Each output pixel is the mean of the source pixels it covers.
        static byte[] BoxDownsample(byte[] src, int w, int h, int tw, int th)
        {
            var colOf = new int[w];
            var colCount = new int[tw];
            for (int x = 0; x < w; x++)
            {
                int tx = Math.Min(tw - 1, (int)((long)x * tw / w));
                colOf[x] = tx;
                colCount[tx]++;
            }
            var dst = new byte[tw * th * 3];
            var sums = new int[tw * 3];
            int y = 0;
            for (int ty = 0; ty < th; ty++)
            {
                Array.Clear(sums, 0, sums.Length);
                int yEnd = (int)((long)(ty + 1) * h / th), rows = 0;
                for (; y < yEnd; y++, rows++)
                {
                    int row = y * w * 3;
                    for (int x = 0; x < w; x++)
                    {
                        int s = row + x * 3, t = colOf[x] * 3;
                        sums[t] += src[s];
                        sums[t + 1] += src[s + 1];
                        sums[t + 2] += src[s + 2];
                    }
                }
                rows = Math.Max(rows, 1);
                int drow = ty * tw * 3;
                for (int tx = 0; tx < tw; tx++)
                {
                    int n = rows * Math.Max(colCount[tx], 1), t = tx * 3;
                    dst[drow + t] = (byte)((sums[t] + n / 2) / n);
                    dst[drow + t + 1] = (byte)((sums[t + 1] + n / 2) / n);
                    dst[drow + t + 2] = (byte)((sums[t + 2] + n / 2) / n);
                }
            }
            return dst;
        }
    }
}
