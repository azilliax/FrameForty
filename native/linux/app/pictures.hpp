// SPDX-License-Identifier: GPL-2.0-only
// Loading pictures for the viewer and the recent scans, off the main thread.
#pragma once

#include <gtk/gtk.h>

#include <functional>
#include <string>

// Loads `path`, scaled down to at most `max_pixels` on its long side, and calls `done` on the
// main thread with it (nullptr if it can't be read; the caller doesn't own it). One picture is
// loaded at a time: a full scan is 70 MB. Small ones are kept, so asking again is quick.
void load_picture(const std::string& path, int max_pixels, std::function<void(GdkTexture*)> done);
