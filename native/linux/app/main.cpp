// SPDX-License-Identifier: GPL-2.0-only
// FrameForty for Linux: a GTK 4 front end for the C++ engine, laid out like the macOS and
// Windows apps. Plain GTK (4.10 or newer) and nothing else: no libadwaita, no gtkmm.
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <gtk/gtk.h>

#include <algorithm>
#include <clocale>
#include <csignal>
#include <cstdlib>
#include <string>
#include <vector>

#include "model.hpp"
#include "pictures.hpp"

#ifndef FRAMEFORTY_VERSION
#define FRAMEFORTY_VERSION "development"
#endif

// Text files built into the program (app/Resources), so their wording can be changed without
// touching the code. Paths are relative to native/, where make runs.
#define EMBED(symbol, file)                                                                \
    __asm__(".section .rodata\n.global " #symbol "\n.global " #symbol "_end\n" #symbol ":\n"  \
            ".incbin \"" file "\"\n" #symbol "_end:\n.byte 0\n.previous\n");                  \
    extern "C" const char symbol[], symbol##_end[]
EMBED(frameforty_help_txt, "linux/app/Resources/Help.txt");
EMBED(frameforty_about_txt, "linux/app/Resources/About.txt");
EMBED(frameforty_icon_png, "linux/icon-128.png");

namespace {

const char* APP_ID = "local.frameforty.app";
const int ROTATIONS[] = {0, 90, 180, 270};
const char* EXPOSURES[] = {"−2 stops (darker)", "−1½ stops", "−1 stop", "−½ stop", "Auto (metered)",
                           "+½ stop", "+1 stop", "+1½ stops", "+2 stops (brighter)", nullptr};

const char* CSS =
    ".viewer { background: alpha(currentColor, 0.08); }\n"
    ".caption { padding: 3px 8px; border-radius: 5px; font-size: smaller; }\n"
    ".thumb { padding: 3px; }\n"
    ".thumb label { font-size: x-small; }\n"
    ".thumb.current { outline: 2px solid @theme_selected_bg_color; outline-offset: -2px; }\n"
    ".simulated { color: #d46a00; }\n"
    ".log { font-size: smaller; }\n";

// The snapshot hook's settings (see "development aid" below): env("_RUN") is COOLSCAN_SNAPSHOT_RUN.
const char* env(const char* name) { return g_getenv((std::string("COOLSCAN_SNAPSHOT") + name).c_str()); }
bool snapshotting() { return env("") != nullptr; }

// The window's widgets and what it shows. One window; used on the main thread only.
struct Ui {
    GtkApplication* app = nullptr;
    Model* model = nullptr;
    GtkWidget *window = nullptr, *help = nullptr;
    GtkWidget *status, *simulated, *load, *eject, *check, *settings, *preview, *scan;
    GtkWidget *folder, *change_folder, *picture, *caption, *empty;
    GtkWidget *recent, *recent_box;
    GtkWidget *batch, *progress, *spinner, *stage, *cancel;
    GtkWidget* resolution;
    int resolution_max = 0;  // the maximum the Resolution labels were made for
    GtkWidget *log_view, *log_scroll;
    bool show_recent = false, show_log = false;
    std::string picture_key;  // path and time of the picture in the viewer
    int picture_request = 0;  // the latest viewer load: an older one arriving late is dropped
    bool scroll_pending = false, close_when_idle = false;  // close_when_idle: quitting, once the job has stopped
} ui;

// ------------------------------------------------------------------ small helpers

GtkWidget* box(GtkOrientation o, int spacing) { return gtk_box_new(o, spacing); }
void add(GtkWidget* b, GtkWidget* child) { gtk_box_append(GTK_BOX(b), child); }

GtkWidget* label(const char* text, const char* css = nullptr) {
    GtkWidget* l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    if (css) gtk_widget_add_css_class(l, css);
    return l;
}

void margins(GtkWidget* w, int across, int down) {
    gtk_widget_set_margin_start(w, across);
    gtk_widget_set_margin_end(w, across);
    gtk_widget_set_margin_top(w, down);
    gtk_widget_set_margin_bottom(w, down);
}

void name_for_screen_readers(GtkWidget* w, const char* name) {
    gtk_accessible_update_property(GTK_ACCESSIBLE(w), GTK_ACCESSIBLE_PROPERTY_LABEL, name, -1);
}

// A button that does what a menu item does (and is disabled with it).
GtkWidget* action_button(const char* text, const char* action) {
    GtkWidget* b = gtk_button_new_with_label(text);
    gtk_actionable_set_action_name(GTK_ACTIONABLE(b), action);
    return b;
}

GAction* action(const char* name) { return g_action_map_lookup_action(G_ACTION_MAP(ui.window), name); }
void enable(const char* name, bool on) { g_simple_action_set_enabled(G_SIMPLE_ACTION(action(name)), on); }
void set_state(const char* name, bool on) {
    g_simple_action_set_state(G_SIMPLE_ACTION(action(name)), g_variant_new_boolean(on));
}

// The model's errors, as an alert over the window.
void show_alert(const std::string& title, const std::string& message) {
    if (snapshotting()) return ui.model->append(CS_ERROR_LEVEL, title + ": " + message);  // none to block the run
    GtkAlertDialog* d = gtk_alert_dialog_new("%s", title.c_str());
    gtk_alert_dialog_set_detail(d, message.c_str());
    gtk_alert_dialog_show(d, GTK_WINDOW(ui.window));
    g_object_unref(d);
}

// The path and modification time: a different key means the picture must be loaded again.
std::string file_key(const std::string& path) {
    GStatBuf st;
    if (path.empty() || g_stat(path.c_str(), &st) != 0) return path;
    return path + "|" + std::to_string(st.st_mtim.tv_sec) + "." + std::to_string(st.st_mtim.tv_nsec);
}

// The file's name, made valid UTF-8 for showing.
std::string display_name(const std::string& path) {
    char* s = g_filename_display_basename(path.c_str());
    std::string out = s;
    g_free(s);
    return out;
}

// ------------------------------------------------------------------ showing the model

// The Resolution labels for the scanner's maximum; the chosen step stays.
void label_resolutions(int max) {
    ui.resolution_max = max;
    int step = ui.model->step;
    GListModel* list = gtk_drop_down_get_model(GTK_DROP_DOWN(ui.resolution));
    std::vector<std::string> labels;
    std::vector<const char*> texts;
    for (int n = 1; n <= 10; n++)
        labels.push_back(std::to_string(max / n) + (n == 1 ? " dpi (full)" : " dpi"));
    for (auto& l : labels) texts.push_back(l.c_str());
    texts.push_back(nullptr);
    gtk_string_list_splice(GTK_STRING_LIST(list), 0, g_list_model_get_n_items(list), texts.data());
    gtk_drop_down_set_selected(GTK_DROP_DOWN(ui.resolution), guint(step - 1));
}

// Everything but the pictures and the log. Called after any change.
void refresh() {
    const Model& m = *ui.model;
    if (ui.resolution && m.max_dpi != ui.resolution_max) label_resolutions(m.max_dpi);
    gtk_label_set_text(GTK_LABEL(ui.status), m.status_text.c_str());
    gtk_widget_set_visible(ui.simulated, m.simulate);
    gtk_widget_set_sensitive(ui.settings, !m.batch);  // a batch keeps the settings it started with
    gtk_widget_set_sensitive(ui.change_folder, !m.busy);

    std::string shown_folder = m.folder, home = g_get_home_dir();
    if (shown_folder.compare(0, home.size() + 1, home + "/") == 0) shown_folder = "~" + shown_folder.substr(home.size());
    char* utf8 = g_filename_display_name(shown_folder.c_str());
    gtk_label_set_text(GTK_LABEL(ui.folder), utf8);
    gtk_widget_set_tooltip_text(ui.folder, utf8);
    g_free(utf8);

    for (const char* a : {"check", "preview", "scan", "process", "load", "eject"}) enable(a, !m.busy);
    enable("cancel", m.busy);
    enable("batch", m.batch || (!m.busy && m.batch_available()));
    enable("keep-raw", !m.batch);
    enable("simulate", !m.batch);
    enable("simulate-strip", m.simulate && !m.batch);
    set_state("batch", m.batch);
    set_state("keep-raw", m.keep_raw);
    set_state("simulate", m.simulate);
    set_state("simulate-strip", m.simulate_strip);

    bool measured = m.busy && m.fraction >= 0;
    gtk_widget_set_visible(ui.batch, m.batch);
    gtk_label_set_text(GTK_LABEL(ui.batch), ("Batch · " + std::to_string(m.batch_count) + " scanned").c_str());
    gtk_widget_set_visible(ui.progress, measured);
    gtk_widget_set_visible(ui.spinner, m.busy && !measured);
    gtk_spinner_set_spinning(GTK_SPINNER(ui.spinner), m.busy && !measured);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(ui.progress), CLAMP(m.fraction, 0.0, 1.0));
    std::string stage = !m.busy ? "Ready" : m.stage;
    if (measured) stage += " " + std::to_string(int(m.fraction * 100)) + "%";
    gtk_label_set_text(GTK_LABEL(ui.stage), stage.c_str());
    gtk_widget_set_visible(ui.cancel, m.busy);
    gtk_button_set_label(GTK_BUTTON(ui.cancel), m.batch ? "Stop Batch" : "Cancel");

    // Not from here: the job's last steps still use the window, and may start another check.
    if (ui.close_when_idle && !m.busy)
        on_main([] { if (ui.window && !ui.model->busy) gtk_window_destroy(GTK_WINDOW(ui.window)); });
}

// Loads the model's shown picture into the viewer, unless it's already there unchanged.
void show_picture() {
    const std::string& path = ui.model->shown;
    std::string key = file_key(path);
    if (key == ui.picture_key) return;
    ui.picture_key = key;
    int request = ++ui.picture_request;
    load_picture(path, 2400, [request, path](GdkTexture* t) {
        if (request != ui.picture_request) return;  // another one was chosen meanwhile
        gtk_picture_set_paintable(GTK_PICTURE(ui.picture), t ? GDK_PAINTABLE(t) : nullptr);
        gtk_label_set_text(GTK_LABEL(ui.caption), (display_name(path) + (t ? "" : " can't be shown")).c_str());
        gtk_widget_set_visible(ui.caption, TRUE);
        gtk_widget_set_visible(ui.empty, FALSE);
    });
}

// Rebuilds the strip of recent scans (when it's open), each thumbnail loaded in the background.
void show_recent() {
    gtk_widget_set_visible(ui.recent, ui.show_recent && !ui.model->files.empty());
    if (!ui.show_recent) return;
    while (GtkWidget* c = gtk_widget_get_first_child(ui.recent_box)) gtk_box_remove(GTK_BOX(ui.recent_box), c);
    for (auto& path : ui.model->files) {
        std::string name = display_name(path);
        size_t dot = name.find_last_of('.');
        GtkWidget* b = gtk_button_new();
        gtk_button_set_has_frame(GTK_BUTTON(b), FALSE);
        gtk_widget_add_css_class(b, "thumb");
        if (path == ui.model->shown) gtk_widget_add_css_class(b, "current");
        gtk_widget_set_tooltip_text(b, name.c_str());
        GtkWidget* v = box(GTK_ORIENTATION_VERTICAL, 2);
        GtkWidget* p = gtk_picture_new();
        gtk_widget_set_size_request(p, 96, 54);
        GtkWidget* l = gtk_label_new(name.substr(0, dot).c_str());
        gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_MIDDLE);
        gtk_label_set_max_width_chars(GTK_LABEL(l), 14);
        add(v, p);
        add(v, l);
        gtk_button_set_child(GTK_BUTTON(b), v);
        g_signal_connect_data(b, "clicked", G_CALLBACK(+[](GtkButton*, gpointer s) {
                                  ui.model->show(*static_cast<std::string*>(s));
                              }),
                              new std::string(path), [](gpointer s, GClosure*) { delete static_cast<std::string*>(s); },
                              GConnectFlags(0));
        add(ui.recent_box, b);
        g_object_ref(p);  // the strip may be rebuilt before the picture arrives
        load_picture(path, 160, [p](GdkTexture* t) {
            gtk_picture_set_paintable(GTK_PICTURE(p), t ? GDK_PAINTABLE(t) : nullptr);
            g_object_unref(p);
        });
    }
}

// Keeps the newest line in view, once per burst of lines and after the text is laid out.
void scroll_log_soon() {
    if (ui.scroll_pending) return;
    ui.scroll_pending = true;
    g_timeout_add(50, [](gpointer) -> gboolean {
        ui.scroll_pending = false;
        if (!ui.window) return G_SOURCE_REMOVE;
        GtkAdjustment* a = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(ui.log_scroll));
        gtk_adjustment_set_value(a, gtk_adjustment_get_upper(a));
        return G_SOURCE_REMOVE;
    }, nullptr);
}

// Adds a line to the log pane, coloured by level, keeping the last 2000.
void add_log_line(const LogLine& line) {
    GtkTextBuffer* b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(ui.log_view));
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(b, &end);
    char* text = g_utf8_make_valid((line.text + "\n").c_str(), -1);  // file names can hold any bytes
    const char* tag = line.level >= CS_ERROR_LEVEL ? "error" : line.level == CS_WARNING ? "warning" : nullptr;
    if (tag) gtk_text_buffer_insert_with_tags_by_name(b, &end, text, -1, tag, nullptr);
    else gtk_text_buffer_insert(b, &end, text, -1);
    g_free(text);
    if (int extra = gtk_text_buffer_get_line_count(b) - 2001; extra > 0) {
        GtkTextIter start, stop;
        gtk_text_buffer_get_start_iter(b, &start);
        gtk_text_buffer_get_iter_at_line(b, &stop, extra);
        gtk_text_buffer_delete(b, &start, &stop);
    }
    scroll_log_soon();
}

// ------------------------------------------------------------------ dialogs and windows

// Change…: picks the folder scans are saved in.
void choose_folder() {
    GtkFileDialog* d = gtk_file_dialog_new();
    gtk_file_dialog_set_title(d, "Choose the folder for scans");
    gtk_file_dialog_set_accept_label(d, "Use Folder");
    g_mkdir_with_parents(ui.model->folder.c_str(), 0755);
    GFile* now = g_file_new_for_path(ui.model->folder.c_str());
    gtk_file_dialog_set_initial_folder(d, now);
    g_object_unref(now);
    gtk_file_dialog_select_folder(d, GTK_WINDOW(ui.window), nullptr, [](GObject* o, GAsyncResult* r, gpointer) {
        GFile* f = gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(o), r, nullptr);
        if (!f) return;  // cancelled
        if (char* p = g_file_get_path(f)) {
            ui.model->set_folder(p);
            g_free(p);
        }
        g_object_unref(f);
    }, nullptr);
    g_object_unref(d);
}

// File > Process a Saved Scan…: picks a raw scan and has the model process it.
void choose_raw_scan() {
    GtkFileDialog* d = gtk_file_dialog_new();
    gtk_file_dialog_set_title(d, "Choose a raw scan (not a _final, _ir or proof file)");
    gtk_file_dialog_set_accept_label(d, "Process");
    GtkFileFilter* tiffs = gtk_file_filter_new();
    gtk_file_filter_set_name(tiffs, "TIFF scans");
    gtk_file_filter_add_suffix(tiffs, "tif");
    gtk_file_filter_add_suffix(tiffs, "tiff");
    gtk_file_dialog_set_default_filter(d, tiffs);
    g_object_unref(tiffs);
    GFile* now = g_file_new_for_path(ui.model->folder.c_str());
    gtk_file_dialog_set_initial_folder(d, now);
    g_object_unref(now);
    gtk_file_dialog_open(d, GTK_WINDOW(ui.window), nullptr, [](GObject* o, GAsyncResult* r, gpointer) {
        GFile* f = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(o), r, nullptr);
        if (!f) return;
        if (char* p = g_file_get_path(f)) {
            ui.model->process_file(p);
            g_free(p);
        }
        g_object_unref(f);
    }, nullptr);
    g_object_unref(d);
}

// The file manager, at the shown picture if it's one of the scans (a preview lives
// elsewhere), else at the folder.
void show_folder() {
    char* dir = g_path_get_dirname(ui.model->shown.c_str());
    bool ours = !ui.model->shown.empty() && ui.model->folder == dir;
    g_free(dir);
    g_mkdir_with_parents(ui.model->folder.c_str(), 0755);
    GFile* f = g_file_new_for_path(ours ? ui.model->shown.c_str() : ui.model->folder.c_str());
    GtkFileLauncher* l = gtk_file_launcher_new(f);
    if (ours) gtk_file_launcher_open_containing_folder(l, GTK_WINDOW(ui.window), nullptr, nullptr, nullptr);
    else gtk_file_launcher_launch(l, GTK_WINDOW(ui.window), nullptr, nullptr, nullptr);
    g_object_unref(l);
    g_object_unref(f);
}

// The Help window (only one: shown again if open), from the built-in Help.txt. Short lines
// standing alone after a blank line (no final full stop) are headings: bold.
void show_help() {
    if (ui.help) return gtk_window_present(GTK_WINDOW(ui.help));
    ui.help = gtk_window_new();
    gtk_window_set_title(GTK_WINDOW(ui.help), "FrameForty Help");
    gtk_window_set_default_size(GTK_WINDOW(ui.help), 620, 680);
    gtk_window_set_transient_for(GTK_WINDOW(ui.help), GTK_WINDOW(ui.window));
    g_object_add_weak_pointer(G_OBJECT(ui.help), reinterpret_cast<gpointer*>(&ui.help));
    GtkWidget* view = gtk_text_view_new();
    GtkTextView* v = GTK_TEXT_VIEW(view);
    gtk_text_view_set_editable(v, FALSE);
    gtk_text_view_set_cursor_visible(v, FALSE);
    gtk_text_view_set_wrap_mode(v, GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_left_margin(v, 24);
    gtk_text_view_set_right_margin(v, 24);
    gtk_text_view_set_top_margin(v, 18);
    gtk_text_view_set_bottom_margin(v, 18);
    gtk_text_view_set_pixels_below_lines(v, 3);
    GtkTextBuffer* b = gtk_text_view_get_buffer(v);
    gtk_text_buffer_create_tag(b, "title", "weight", PANGO_WEIGHT_BOLD, "scale", 1.3, nullptr);
    gtk_text_buffer_create_tag(b, "heading", "weight", PANGO_WEIGHT_BOLD, "scale", 1.1, nullptr);
    g_autofree char* text = g_strchomp(g_strdup(frameforty_help_txt));  // freed on return
    char** lines = g_strsplit(text, "\n", -1);
    for (int i = 0; lines[i]; i++) {
        std::string s = lines[i];
        bool heading = (i == 0 || !lines[i - 1][0]) && !s.empty() && s.size() < 40 && s[0] != '-' &&
                       std::string(".:;").find(s.back()) == std::string::npos;
        GtkTextIter end;
        gtk_text_buffer_get_end_iter(b, &end);
        gtk_text_buffer_insert_with_tags_by_name(b, &end, (s + "\n").c_str(), -1,
                                                 heading ? (i == 0 ? "title" : "heading") : nullptr, nullptr);
    }
    g_strfreev(lines);
    GtkTextIter start;
    gtk_text_buffer_get_start_iter(b, &start);
    gtk_text_buffer_place_cursor(b, &start);
    GtkWidget* scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), view);
    gtk_window_set_child(GTK_WINDOW(ui.help), scroll);
    gtk_window_present(GTK_WINDOW(ui.help));
}

// The About dialog: version, icon and the built-in About.txt. Returned for the snapshot hook.
GtkWidget* show_about() {
    GtkWidget* d = gtk_about_dialog_new();
    GtkAboutDialog* a = GTK_ABOUT_DIALOG(d);
    gtk_about_dialog_set_program_name(a, "FrameForty");
    gtk_about_dialog_set_version(a, FRAMEFORTY_VERSION);
    GBytes* png = g_bytes_new_static(frameforty_icon_png, gsize(frameforty_icon_png_end - frameforty_icon_png));
    if (GdkTexture* logo = gdk_texture_new_from_bytes(png, nullptr)) {
        gtk_about_dialog_set_logo(a, GDK_PAINTABLE(logo));
        g_object_unref(logo);
    }
    g_bytes_unref(png);
    g_autofree char* about = g_strchomp(g_strdup(frameforty_about_txt));  // the dialog copies it
    gtk_about_dialog_set_comments(a, about);
    gtk_about_dialog_set_license_type(a, GTK_LICENSE_GPL_2_0_ONLY);
    gtk_window_set_transient_for(GTK_WINDOW(d), GTK_WINDOW(ui.window));
    gtk_window_present(GTK_WINDOW(d));
    return d;
}

// Killing a scan mid-transfer hangs the scanner (it needs a power cycle then), so quitting
// during a job stops it cleanly between reads first, then closes.
void stop_and_close() {
    ui.close_when_idle = true;
    if (ui.model->busy) ui.model->cancel();
    else gtk_window_destroy(GTK_WINDOW(ui.window));
}

// Closing the window during a job asks first (see stop_and_close).
gboolean on_close(GtkWindow*, gpointer) {
    if (!ui.model->busy) return FALSE;
    if (ui.close_when_idle) return TRUE;
    GtkAlertDialog* d = gtk_alert_dialog_new("A job is still running. Stop it and quit?");
    gtk_alert_dialog_set_detail(d, "FrameForty stops the scanner cleanly first, which can take a few seconds.");
    const char* buttons[] = {"Keep Running", "Stop and Quit", nullptr};
    gtk_alert_dialog_set_buttons(d, buttons);
    gtk_alert_dialog_set_cancel_button(d, 0);
    gtk_alert_dialog_set_default_button(d, 0);
    gtk_alert_dialog_choose(d, GTK_WINDOW(ui.window), nullptr, [](GObject* o, GAsyncResult* r, gpointer) {
        if (gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(o), r, nullptr) == 1) stop_and_close();
    }, nullptr);
    g_object_unref(d);
    return TRUE;
}

gboolean on_signal(gpointer) {  // Ctrl+C in a terminal, or logging out
    if (ui.window) stop_and_close();
    return G_SOURCE_CONTINUE;
}

// ------------------------------------------------------------------ building the window

// A labelled control in the sidebar.
GtkWidget* row(const char* text, GtkWidget* control) {
    GtkWidget* r = box(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget* l = label(text);
    gtk_widget_set_hexpand(l, TRUE);
    gtk_label_set_mnemonic_widget(GTK_LABEL(l), control);
    name_for_screen_readers(control, text);
    add(r, l);
    add(r, control);
    return r;
}

// A drop-down of `items` that calls `chosen` with the index picked.
GtkWidget* choice(const char* const* items, guint selected, void (*chosen)(guint)) {
    GtkWidget* d = gtk_drop_down_new_from_strings(items);
    gtk_drop_down_set_selected(GTK_DROP_DOWN(d), selected);
    g_signal_connect(d, "notify::selected", G_CALLBACK(+[](GtkDropDown* w, GParamSpec*, gpointer f) {
                         reinterpret_cast<void (*)(guint)>(f)(gtk_drop_down_get_selected(w));
                     }), reinterpret_cast<gpointer>(chosen));
    return d;
}

// Device Status, the scan settings, the folder scans are saved in, and Preview and Scan.
GtkWidget* sidebar() {
    GtkWidget* side = box(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_size_request(side, 290, -1);
    gtk_widget_set_hexpand(side, FALSE);  // said outright, or the rows inside would make it grow
    GtkWidget* all = box(GTK_ORIENTATION_VERTICAL, 10);
    margins(all, 16, 14);

    add(all, label("Device Status", "heading"));
    ui.status = label("", "dim-label");
    gtk_label_set_wrap(GTK_LABEL(ui.status), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(ui.status), 30);
    add(all, ui.status);
    GtkWidget* device = box(GTK_ORIENTATION_HORIZONTAL, 6);
    add(device, ui.check = action_button("Check", "win.check"));
    add(device, ui.load = action_button("Load", "win.load"));
    add(device, ui.eject = action_button("Eject", "win.eject"));
    add(all, device);
    add(all, ui.simulated = label("Simulated scanner", "simulated"));

    GtkWidget* s = ui.settings = box(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_margin_top(s, 10);
    add(s, label("Scan", "heading"));
    GtkWidget* films = box(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(films, "linked");
    gtk_box_set_homogeneous(GTK_BOX(films), TRUE);
    gtk_widget_set_tooltip_text(films, "Film type: Auto detects slides and colour or black-and-white negatives");
    GtkWidget* first = nullptr;
    struct { const char* text; int film; } kinds[] = {{"Auto", -1}, {"Slide", 0}, {"Negative", 1}};
    for (auto& k : kinds) {
        GtkWidget* b = gtk_toggle_button_new_with_label(k.text);
        if (first) gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(b), GTK_TOGGLE_BUTTON(first));
        else first = b;
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(b), k.film == ui.model->film);
        g_signal_connect(b, "toggled", G_CALLBACK(+[](GtkToggleButton* t, gpointer film) {
                             if (gtk_toggle_button_get_active(t)) ui.model->film = GPOINTER_TO_INT(film);
                         }), GINT_TO_POINTER(k.film));
        add(films, b);
    }
    add(s, films);
    // The scanner's maximum divided by 1 to 10 (item i: step i + 1); labelled in refresh().
    const char* steps[] = {"", "", "", "", "", "", "", "", "", "", nullptr};
    ui.resolution = choice(steps, guint(ui.model->step - 1), [](guint i) { ui.model->step = int(i) + 1; });
    add(s, row("Resolution", ui.resolution));
    const char* turns[] = {"None", "90° right", "180°", "90° left", nullptr};
    add(s, row("Rotate", choice(turns, 0, [](guint i) { ui.model->rotate = ROTATIONS[i]; })));
    GtkWidget* dust = gtk_check_button_new_with_label("Remove dust and scratches");
    gtk_check_button_set_active(GTK_CHECK_BUTTON(dust), ui.model->dust);
    g_signal_connect(dust, "toggled", G_CALLBACK(+[](GtkCheckButton* b, gpointer) {
                         ui.model->dust = gtk_check_button_get_active(b);
                     }), nullptr);
    add(s, dust);
    GtkWidget* color = gtk_check_button_new_with_label("Colour correction");
    gtk_check_button_set_active(GTK_CHECK_BUTTON(color), ui.model->color);
    g_signal_connect(color, "toggled", G_CALLBACK(+[](GtkCheckButton* b, gpointer) {
                         ui.model->color = gtk_check_button_get_active(b);
                     }), nullptr);
    add(s, color);
    GtkWidget* exposure = choice(EXPOSURES, guint(ui.model->exposure_half_stops + 4),
                                 [](guint i) { ui.model->exposure_half_stops = int(i) - 4; });
    gtk_widget_set_tooltip_text(exposure, "Auto meters each picture so its highlights don't clip. Brighter or darker "
                                          "adjusts that exposure; brighter can clip highlights.");
    add(s, row("Exposure", exposure));
    GtkWidget* name = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(name), "automatic");
    gtk_entry_set_activates_default(GTK_ENTRY(name), TRUE);
    g_signal_connect(name, "changed", G_CALLBACK(+[](GtkEditable* e, gpointer) {
                         ui.model->name = gtk_editable_get_text(e);
                     }), nullptr);
    add(s, row("Name", name));
    add(all, s);

    GtkWidget* saved = box(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_margin_top(saved, 10);
    GtkWidget* saved_label = label("Saved in", "heading");
    gtk_widget_set_hexpand(saved_label, TRUE);
    add(saved, saved_label);
    add(saved, ui.change_folder = gtk_button_new_with_label("Change…"));
    g_signal_connect(ui.change_folder, "clicked", G_CALLBACK(choose_folder), nullptr);
    GtkWidget* open = gtk_button_new_from_icon_name("folder-symbolic");
    gtk_widget_set_tooltip_text(open, "Show in the file manager");
    name_for_screen_readers(open, "Show in the file manager");
    g_signal_connect(open, "clicked", G_CALLBACK(show_folder), nullptr);
    add(saved, open);
    add(all, saved);
    ui.folder = label("", "dim-label");
    gtk_label_set_ellipsize(GTK_LABEL(ui.folder), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_max_width_chars(GTK_LABEL(ui.folder), 28);
    add(all, ui.folder);

    // The settings scroll; Preview and Scan stay pinned at the bottom.
    GtkWidget* scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), all);
    gtk_widget_set_vexpand(scroll, TRUE);
    add(side, scroll);
    add(side, gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
    GtkWidget* bottom = box(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_set_homogeneous(GTK_BOX(bottom), TRUE);
    margins(bottom, 16, 12);
    add(bottom, ui.preview = action_button("Preview", "win.preview"));
    add(bottom, ui.scan = action_button("Scan", "win.scan"));
    gtk_widget_add_css_class(ui.scan, "suggested-action");
    add(side, bottom);
    return side;
}

// The picture, with its name over its corner, or a hint when there's none.
GtkWidget* viewer() {
    GtkWidget* over = gtk_overlay_new();
    gtk_widget_add_css_class(over, "viewer");
    gtk_widget_set_hexpand(over, TRUE);
    gtk_widget_set_vexpand(over, TRUE);
    ui.picture = gtk_picture_new();
    margins(ui.picture, 12, 12);
    gtk_overlay_set_child(GTK_OVERLAY(over), ui.picture);
    ui.caption = label("", "osd");
    gtk_widget_add_css_class(ui.caption, "caption");
    gtk_widget_set_halign(ui.caption, GTK_ALIGN_START);
    gtk_widget_set_valign(ui.caption, GTK_ALIGN_END);
    margins(ui.caption, 18, 18);
    gtk_widget_set_visible(ui.caption, FALSE);
    gtk_overlay_add_overlay(GTK_OVERLAY(over), ui.caption);
    ui.empty = box(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_halign(ui.empty, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(ui.empty, GTK_ALIGN_CENTER);
    GtkWidget* icon = gtk_image_new_from_icon_name("image-x-generic-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(icon), 48);
    gtk_widget_add_css_class(icon, "dim-label");
    add(ui.empty, icon);
    add(ui.empty, label("Load a slide or strip, then press Preview or Scan.", "dim-label"));
    gtk_overlay_add_overlay(GTK_OVERLAY(over), ui.empty);
    return over;
}

// The batch count, the job's progress with Cancel (Stop Batch), and the Recent and Log switches.
GtkWidget* status_bar() {
    GtkWidget* bar = box(GTK_ORIENTATION_HORIZONTAL, 10);
    margins(bar, 12, 6);
    add(bar, ui.batch = label("", "accent"));
    gtk_widget_add_css_class(ui.batch, "numeric");
    add(bar, ui.progress = gtk_progress_bar_new());
    gtk_widget_set_size_request(ui.progress, 160, -1);
    gtk_widget_set_valign(ui.progress, GTK_ALIGN_CENTER);
    add(bar, ui.spinner = gtk_spinner_new());
    ui.stage = label("");
    gtk_widget_add_css_class(ui.stage, "numeric");
    gtk_label_set_ellipsize(GTK_LABEL(ui.stage), PANGO_ELLIPSIZE_END);  // long file names, when processing
    add(bar, ui.stage);
    add(bar, ui.cancel = action_button("Cancel", "win.cancel"));
    GtkWidget* gap = box(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(gap, TRUE);
    add(bar, gap);
    struct { const char *text, *action, *tip; } panes[] = {{"Recent", "win.show-recent", "Show the recent scans"},
                                                           {"Log", "win.show-log", "Show the log"}};
    for (auto& p : panes) {
        GtkWidget* t = gtk_toggle_button_new_with_label(p.text);
        gtk_actionable_set_action_name(GTK_ACTIONABLE(t), p.action);
        gtk_widget_set_tooltip_text(t, p.tip);
        add(bar, t);
    }
    return bar;
}

// The strip of recent scans, hidden at launch; filled by show_recent.
GtkWidget* recent_strip() {
    ui.recent = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(ui.recent), GTK_POLICY_AUTOMATIC, GTK_POLICY_NEVER);
    ui.recent_box = box(GTK_ORIENTATION_HORIZONTAL, 8);
    margins(ui.recent_box, 8, 6);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(ui.recent), ui.recent_box);
    gtk_widget_set_visible(ui.recent, FALSE);
    return ui.recent;
}

// The log, hidden at launch.
GtkWidget* log_pane() {
    ui.log_view = gtk_text_view_new();
    GtkTextView* v = GTK_TEXT_VIEW(ui.log_view);
    gtk_text_view_set_editable(v, FALSE);
    gtk_text_view_set_cursor_visible(v, FALSE);
    gtk_text_view_set_monospace(v, TRUE);
    gtk_text_view_set_wrap_mode(v, GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_left_margin(v, 8);
    gtk_text_view_set_top_margin(v, 6);
    gtk_text_view_set_bottom_margin(v, 6);
    gtk_widget_add_css_class(ui.log_view, "log");
    name_for_screen_readers(ui.log_view, "Log");
    GtkTextBuffer* b = gtk_text_view_get_buffer(v);
    gtk_text_buffer_create_tag(b, "error", "foreground", "#e01b24", nullptr);
    gtk_text_buffer_create_tag(b, "warning", "foreground", "#d46a00", nullptr);
    ui.log_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(ui.log_scroll), ui.log_view);
    gtk_widget_set_size_request(ui.log_scroll, -1, 150);
    gtk_widget_set_visible(ui.log_scroll, FALSE);
    return ui.log_scroll;
}

// Menu items, with their shortcuts. Toggles get a state.
struct Item {
    const char *action, *key;
    void (*run)();
    bool toggle;
};

const Item ITEMS[] = {
    {"check", "<Control>k", [] { ui.model->check(); }, false},
    {"preview", "<Control>p", [] { ui.model->preview(); }, false},
    {"scan", "<Control>s", [] { ui.model->scan(); }, false},
    {"batch", "<Control>b", [] { ui.model->set_batch(!ui.model->batch); }, true},
    {"process", "<Control>o", choose_raw_scan, false},
    {"load", nullptr, [] { ui.model->load(); }, false},
    {"eject", "<Control>e", [] { ui.model->eject(); }, false},
    {"cancel", "Escape", [] { ui.model->cancel(); }, false},
    {"keep-raw", nullptr, [] { ui.model->keep_raw = !ui.model->keep_raw; ui.model->save_settings(); refresh(); }, true},
    {"simulate", nullptr, [] { ui.model->simulate = !ui.model->simulate; ui.model->save_settings(); refresh(); }, true},
    {"simulate-strip", nullptr,
     [] { ui.model->simulate_strip = !ui.model->simulate_strip; ui.model->save_settings(); refresh(); }, true},
    {"show-recent", "<Control><Shift>r",
     [] { ui.show_recent = !ui.show_recent; set_state("show-recent", ui.show_recent); show_recent(); }, true},
    {"show-log", "<Control><Shift>l",
     [] {
         ui.show_log = !ui.show_log;
         set_state("show-log", ui.show_log);
         gtk_widget_set_visible(ui.log_scroll, ui.show_log);
         scroll_log_soon();
     }, true},
    {"help", "F1", show_help, false},
    {"about", nullptr, [] { show_about(); }, false},
    {"quit", "<Control>q", [] { gtk_window_close(GTK_WINDOW(ui.window)); }, false},
};

// The window's actions (win.NAME) from ITEMS, with their shortcuts.
void add_actions() {
    for (auto& i : ITEMS) {
        GSimpleAction* a = i.toggle ? g_simple_action_new_stateful(i.action, nullptr, g_variant_new_boolean(FALSE))
                                    : g_simple_action_new(i.action, nullptr);
        g_signal_connect(a, "activate", G_CALLBACK(+[](GSimpleAction*, GVariant*, gpointer item) {
                             static_cast<const Item*>(item)->run();
                         }), const_cast<Item*>(&i));
        g_action_map_add_action(G_ACTION_MAP(ui.window), G_ACTION(a));
        g_object_unref(a);
        if (i.key) {
            const char* keys[] = {i.key, nullptr};
            gtk_application_set_accels_for_action(ui.app, (std::string("win.") + i.action).c_str(), keys);
        }
    }
}

struct MenuItem { const char *text, *action; };  // no text: a separator

// A menu of the menu bar; a {} item starts a new section (a separator).
void add_menu(GMenu* bar, const char* title, std::initializer_list<MenuItem> items) {
    GMenu *menu = g_menu_new(), *section = g_menu_new();
    auto end_section = [&] {
        g_menu_append_section(menu, nullptr, G_MENU_MODEL(section));
        g_object_unref(section);
    };
    for (auto& i : items) {
        if (i.text) {
            g_menu_append(section, i.text, (std::string("win.") + i.action).c_str());
        } else {
            end_section();
            section = g_menu_new();
        }
    }
    end_section();
    g_menu_append_submenu(bar, title, G_MENU_MODEL(menu));
    g_object_unref(menu);
}

// Once per process: the menu bar, the CSS and the icon.
void on_startup(GtkApplication* app, gpointer) {
    // GTK took the user's locale: keep "." as the decimal point in the engine's numbers.
    std::setlocale(LC_NUMERIC, "C");
    GMenu* bar = g_menu_new();
    add_menu(bar, "_File", {{"_Process a Saved Scan…", "process"}, {}, {"_Quit", "quit"}});
    add_menu(bar, "_Scanner", {{"_Check", "check"}, {"_Preview", "preview"}, {"_Scan", "scan"},
                               {"_Batch Scan Slides", "batch"}, {}, {"Also _Keep Raw Scans", "keep-raw"}, {},
                               {"_Load Film", "load"}, {"_Eject Film", "eject"}, {}, {"C_ancel", "cancel"}, {},
                               {"_Use Simulated Scanner", "simulate"},
                               {"Simulated Strip _Adapter (SA-21)", "simulate-strip"}});
    add_menu(bar, "_View", {{"Show _Recent Scans", "show-recent"}, {"Show _Log", "show-log"}});
    add_menu(bar, "_Help", {{"FrameForty _Help", "help"}, {}, {"_About FrameForty", "about"}});
    gtk_application_set_menubar(app, G_MENU_MODEL(bar));
    g_object_unref(bar);
    GtkCssProvider* css = gtk_css_provider_new();
    gtk_css_provider_load_from_data(css, CSS, -1);
    gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);
    gtk_window_set_default_icon_name(APP_ID);
}

// ------------------------------------------------------------------ development aid

// As in the other apps: with COOLSCAN_SNAPSHOT=/path/file.png in the environment, the app
// draws a window into that PNG and quits, to check the layout and the flows without anyone at
// the screen; the log goes to file.png.txt.
//   COOLSCAN_SNAPSHOT_WINDOW   main (default), help or about
//   COOLSCAN_SNAPSHOT_HEIGHT   the main window's height (default 760)
//   COOLSCAN_SNAPSHOT_SHOW     log,recent: open those panes
//   COOLSCAN_SNAPSHOT_SIMULATE 1: the simulated scanner; "strip": with the SA-21 strip
//   COOLSCAN_SNAPSHOT_FOLDER   scans go here instead of the saved folder
//   COOLSCAN_SNAPSHOT_DPI      the Resolution step 2900 / this dpi, rounded down (2900, the
//                              LS-40's maximum: it's set before the scanner is checked), 1 to 10
//   COOLSCAN_SNAPSHOT_RUN      preview, scan, load, eject, batch (for COOLSCAN_SNAPSHOT_BATCH_SECONDS, default
//                              10) or close (scan, then close the window during it)
// None of these change the saved settings. Alerts go to the log instead.
bool save_snapshot(GtkWidget* w) {  // false: nothing drawn yet
    bool drawn = false;
    GdkPaintable* p = gtk_widget_paintable_new(w);
    int width = gtk_widget_get_width(w), height = gtk_widget_get_height(w);
    GtkSnapshot* s = gtk_snapshot_new();
    gdk_paintable_snapshot(p, s, width, height);
    if (GskRenderNode* node = gtk_snapshot_free_to_node(s)) {
        graphene_rect_t area = GRAPHENE_RECT_INIT(0, 0, float(width), float(height));
        GdkTexture* t = gsk_renderer_render_texture(gtk_native_get_renderer(GTK_NATIVE(w)), node, &area);
        drawn = gdk_texture_save_to_png(t, env(""));
        g_object_unref(t);
        gsk_render_node_unref(node);
    }
    g_object_unref(p);
    std::string log;
    for (auto& l : ui.model->log) log += l.text + "\n";
    g_file_set_contents((std::string(env("")) + ".txt").c_str(), log.c_str(), -1, nullptr);
    return drawn;
}

// Every 200 ms. Step 0: once the launch check is done, start the job. Step 1: wait for it to
// end (a batch: for its seconds; close: close the window during it), then open the window to
// draw. Step 2: after 2 seconds, save the picture (trying again while nothing is drawn) and quit.
gboolean snapshot_step(gpointer) {
    static int step = 0, waited = 0;
    static GtkWidget* target = nullptr;
    std::string run = env("_RUN") ? env("_RUN") : "";
    if (step == 0) {  // after the launch check: start the job
        if (ui.model->busy) return G_SOURCE_CONTINUE;
        if (run == "batch") ui.model->set_batch(true);
        else if (!run.empty())
            g_action_group_activate_action(G_ACTION_GROUP(ui.window), run == "close" ? "scan" : run.c_str(), nullptr);
        step = 1;
    } else if (step == 1) {
        int seconds = env("_BATCH_SECONDS") ? std::atoi(env("_BATCH_SECONDS")) : 10;
        waited++;
        if (run == "close") {
            if (waited == 2) stop_and_close();
            return G_SOURCE_CONTINUE;
        }
        if (run == "batch" ? waited < seconds * 5 : ui.model->busy) return G_SOURCE_CONTINUE;
        target = ui.window;
        std::string which = env("_WINDOW") ? env("_WINDOW") : "main";
        if (which == "help") { show_help(); target = ui.help; }
        if (which == "about") target = show_about();
        step = 2;
        waited = 0;
    } else if (++waited >= 10) {  // pictures load in the background
        if (!save_snapshot(target) && waited < 60) return G_SOURCE_CONTINUE;  // e.g. a new layout is due
        stop_and_close();
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

// ------------------------------------------------------------------ start

// Builds the window and connects it to the model, then looks for the scanner.
void on_activate(GtkApplication* app, gpointer) {
    if (ui.window) return gtk_window_present(GTK_WINDOW(ui.window));  // started again: the same window
    ui.app = app;
    ui.model = new Model;  // never deleted: a job's thread may still refer to it
    if (snapshotting()) {
        const char *sim = env("_SIMULATE"), *folder = env("_FOLDER");
        ui.model->use_for_session(sim != nullptr, sim && std::string(sim) == "strip", folder ? folder : "");
        if (env("_DPI")) ui.model->step = std::clamp(ui.model->max_dpi / std::max(1, std::atoi(env("_DPI"))), 1, 10);
    }
    ui.window = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(ui.window), "FrameForty");
    gtk_window_set_default_size(GTK_WINDOW(ui.window), 1100, env("_HEIGHT") ? std::atoi(env("_HEIGHT")) : 760);
    gtk_application_window_set_show_menubar(GTK_APPLICATION_WINDOW(ui.window), TRUE);
    add_actions();

    GtkWidget* main = box(GTK_ORIENTATION_HORIZONTAL, 0);
    add(main, sidebar());
    add(main, gtk_separator_new(GTK_ORIENTATION_VERTICAL));
    GtkWidget* right = box(GTK_ORIENTATION_VERTICAL, 0);
    add(right, viewer());
    add(right, recent_strip());
    add(right, gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
    add(right, status_bar());
    add(right, log_pane());
    add(main, right);
    gtk_window_set_child(GTK_WINDOW(ui.window), main);
    gtk_window_set_default_widget(GTK_WINDOW(ui.window), ui.scan);
    g_signal_connect(ui.window, "close-request", G_CALLBACK(on_close), nullptr);
    g_signal_connect(ui.window, "destroy", G_CALLBACK(+[](GtkWidget*, gpointer) {
                         ui.window = nullptr;  // and nothing left to show anything in
                         ui.model->changed = ui.model->files_changed = nullptr;
                         ui.model->logged = nullptr;
                         ui.model->error = nullptr;
                         ui.picture_request++;
                     }), nullptr);

    ui.model->changed = refresh;
    ui.model->files_changed = [] { show_picture(); show_recent(); };
    ui.model->logged = add_log_line;
    ui.model->error = show_alert;
    g_unix_signal_add(SIGINT, on_signal, nullptr);
    g_unix_signal_add(SIGTERM, on_signal, nullptr);

    ui.model->refresh_files();
    refresh();
    std::string show = env("_SHOW") ? env("_SHOW") : "";
    if (show.find("log") != std::string::npos) g_action_activate(action("show-log"), nullptr);
    if (show.find("recent") != std::string::npos) g_action_activate(action("show-recent"), nullptr);
    gtk_window_present(GTK_WINDOW(ui.window));
    gtk_widget_grab_focus(ui.scan);
    ui.model->check();  // look for the scanner once
    if (snapshotting()) g_timeout_add(200, snapshot_step, nullptr);
}

}  // namespace

int main(int argc, char** argv) {
    // A snapshot run is its own process, also while the app is open.
    GtkApplication* app = gtk_application_new(APP_ID, snapshotting() ? G_APPLICATION_NON_UNIQUE : G_APPLICATION_DEFAULT_FLAGS);
    g_set_application_name("FrameForty");
    g_signal_connect(app, "startup", G_CALLBACK(on_startup), nullptr);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), nullptr);
    int rc = g_application_run(G_APPLICATION(app), argc, argv);
    std::_Exit(rc);  // no clean-up: a picture may still be loading on another thread
}
