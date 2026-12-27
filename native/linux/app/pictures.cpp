// SPDX-License-Identifier: GPL-2.0-only
// Loading pictures on one worker thread: TIFFs through the engine's reader, everything else
// (and TIFFs it can't read) through GTK.
#include "pictures.hpp"

#include <glib/gstdio.h>

#include <algorithm>
#include <map>
#include <vector>

#include "../../engine/fileio.hpp"
#include "model.hpp"

namespace {

// One picture asked for; deleted once `done` has run.
struct Request {
    std::string path;
    int max_pixels;
    std::function<void(GdkTexture*)> done;
};

// An engine image as 8-bit RGB, each output pixel the average of the ones it covers. 16-bit
// samples are reduced by their high byte, as the other apps do, without colour conversion.
GdkTexture* texture_from(const cs::Image& img, int max_pixels) {
    double scale = std::max(1.0, double(std::max(img.w, img.h)) / max_pixels);
    int w = std::max(1, int(img.w / scale)), h = std::max(1, int(img.h / scale));
    int shift = img.bits == 16 ? 8 : 0, c = img.c;
    std::vector<int> x0(size_t(w) + 1);
    for (int x = 0; x <= w; x++) x0[size_t(x)] = int(int64_t(x) * img.w / w);
    size_t stride = size_t(w) * 3;
    auto* data = static_cast<guint8*>(g_malloc(stride * size_t(h)));
    for (int y = 0; y < h; y++) {
        int y0 = int(int64_t(y) * img.h / h), y1 = int(int64_t(y + 1) * img.h / h);
        for (int x = 0; x < w; x++) {
            uint64_t sum[3] = {0, 0, 0};
            int a = x0[size_t(x)], b = x0[size_t(x) + 1];
            for (int v = y0; v < y1; v++) {
                const uint16_t* p = &img.px[(size_t(v) * size_t(img.w) + size_t(a)) * size_t(c)];
                for (int u = a; u < b; u++, p += c)
                    for (int k = 0; k < 3; k++) sum[k] += p[c >= 3 ? k : 0];
            }
            uint64_t n = uint64_t(y1 - y0) * uint64_t(b - a);
            for (int k = 0; k < 3; k++) data[size_t(y) * stride + size_t(x) * 3 + size_t(k)] = guint8((sum[k] / n) >> shift);
        }
    }
    GBytes* bytes = g_bytes_new_take(data, stride * size_t(h));
    GdkTexture* t = gdk_memory_texture_new(w, h, GDK_MEMORY_R8G8B8, bytes, stride);
    g_bytes_unref(bytes);
    return t;
}

// A texture of the file at `path`, or nullptr.
GdkTexture* read_picture(const std::string& path, int max_pixels) {
    std::string low = path;
    std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) { return char(g_ascii_tolower(char(c))); });
    if (g_str_has_suffix(low.c_str(), ".tif") || g_str_has_suffix(low.c_str(), ".tiff")) {
        try {
            return texture_from(cs::read_tiff(path), max_pixels);
        } catch (const std::exception&) {
            // compressed, say: not one of ours. GTK may read it.
        }
    }
    return gdk_texture_new_from_filename(path.c_str(), nullptr);  // PNG, JPEG, other TIFFs
}

// Hands the texture to the request's `done` on the main thread, then lets go of both.
void deliver(Request* r, GdkTexture* t) {
    on_main([r, t] {
        r->done(t);
        if (t) g_object_unref(t);
        delete r;
    });
}

// The pool's worker. Thumbnails (256 pixels or less) are kept by path, time and size, up to
// 300; then all are dropped.
void work(gpointer data, gpointer) {
    static std::map<std::string, GdkTexture*> kept;  // this function runs on one thread at a time
    auto* r = static_cast<Request*>(data);
    GStatBuf st{};
    bool there = g_stat(r->path.c_str(), &st) == 0;
    bool small = r->max_pixels <= 256;
    std::string key = r->path + "|" + std::to_string(st.st_mtim.tv_sec) + "." + std::to_string(st.st_mtim.tv_nsec) + "|" +
                      std::to_string(st.st_size);
    auto it = small ? kept.find(key) : kept.end();
    if (it != kept.end()) return deliver(r, GDK_TEXTURE(g_object_ref(it->second)));
    GdkTexture* t = there ? read_picture(r->path, r->max_pixels) : nullptr;
    if (small && t) {
        if (kept.size() > 300) {
            for (auto& k : kept) g_object_unref(k.second);
            kept.clear();
        }
        kept[key] = GDK_TEXTURE(g_object_ref(t));
    }
    deliver(r, t);
}

}  // namespace

void load_picture(const std::string& path, int max_pixels, std::function<void(GdkTexture*)> done) {
    static GThreadPool* pool = [] {
        GThreadPool* p = g_thread_pool_new(work, nullptr, 1, FALSE, nullptr);
        // the picture in the viewer goes before thumbnails
        g_thread_pool_set_sort_function(p, [](gconstpointer a, gconstpointer b, gpointer) -> gint {
            return static_cast<const Request*>(b)->max_pixels - static_cast<const Request*>(a)->max_pixels;
        }, nullptr);
        return p;
    }();
    g_thread_pool_push(pool, new Request{path, max_pixels, std::move(done)}, nullptr);
}
