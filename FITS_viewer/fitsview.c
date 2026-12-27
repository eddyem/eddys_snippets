// build: gcc -O2 -Wall -Wextra fitsview.c -o fitsview $(pkg-config --cflags --libs x11 imlib2 cfitsio wcslib) -lm

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <dirent.h>
#include <libgen.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/select.h>
#include <sys/inotify.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <Imlib2.h>
#include <fitsio.h>
#include <wcslib/wcs.h>
#include <wcslib/wcshdr.h>
#include <wcslib/wcsfix.h>

#define HIST_BINS 65536
#define ZOOM_FACTOR 5
#define ZOOM_WIN_SIZE 255
#define SLICE_WIN_W 540
#define SLICE_WIN_H 300

typedef enum {
    STRETCH_LINEAR = 0,
    STRETCH_3RMS,
    STRETCH_CUTS
} StretchMode;

typedef struct {
    int valid;
    struct wcsprm *wcs;
    int nwcs;
} WCSState;

typedef struct {
    char **files;
    int count;
    int current;
    char dir[4096];
} FileList;

typedef struct {
    Window win;
    int active;
    int hovered;
    int width;
    int item_h;
} PopupMenu;

typedef struct {
    Display *dpy;
    int screen;
    Window main_win;
    Window zoom_win;
    Window slice_win;
    Window cuts_win;
    Atom wm_delete;

    int win_w, win_h;
    int main_root_x, main_root_y;
    Imlib_Font font;

    // FITS image data & WCS
    double *raw;
    int img_w, img_h;
    double data_min, data_max;
    double cut_min, cut_max;
    int cuts_initialized;
    uint8_t lut[HIST_BINS];
    uint32_t hist[HIST_BINS];
    WCSState wcs_state;

    // View state (preserved across files)
    double scale;
    double pan_x, pan_y;
    StretchMode stretch;
    int invert;
    int show_grid;
    int watch_new;
    int show_zoom;
    int show_slice;
    int show_cuts;

    // Auxiliary modal/overlay geometry
    int zoom_off_x, zoom_off_y;
    int zoom_dragging;
    int zoom_drag_sx, zoom_drag_sy;
    int zoom_drag_ox, zoom_drag_oy;

    int cuts_off_x, cuts_off_y;
    int cuts_w, cuts_h;
    int cuts_resizing; // 0=none, 1=right, 2=bottom, 3=corner, 4=move
    int cuts_drag_sx, cuts_drag_sy;
    int cuts_orig_w, cuts_orig_h;
    int cuts_orig_ox, cuts_orig_oy;

    // Main window interaction state
    int panning;
    int pan_start_x, pan_start_y;
    double pan_orig_x, pan_orig_y;

    int slicing;
    double slice_x0, slice_y0;
    double slice_x1, slice_y1;
    int has_slice;

    int cuts_click_state; // 0 = waiting left cut, 1 = waiting right cut
    int cursor_x, cursor_y;

    // Status message feedback (e.g. JPEG saved)
    char notice[256];

    // Inotify
    int inotify_fd;
    int watch_fd;

    FileList flist;
    PopupMenu menu;
} AppState;

static const char *MENU_SHORTCUTS[] = {"c", "e", "g", "i", "j", "n", "s", "z"};
static const char *MENU_LABELS[] = {
    "Toggle cuts",
    "Toggle equalization",
    "Toggle grid",
    "Invert",
    "Save JPEG",
    "Toggle new files",
    "Toggle slice window",
    "Toggle zoom window"
};
#define MENU_COUNT 8

// --- WCSLIB Parsing & Coordinate Transformation ---

static void free_wcs_state(WCSState *ws) {
    if (ws->wcs) {
        wcsvfree(&ws->nwcs, &ws->wcs);
        ws->wcs = NULL;
    }
    ws->nwcs = 0;
    ws->valid = 0;
}

static void parse_wcs(fitsfile *fptr, WCSState *ws) {
    free_wcs_state(ws);

    char *header = NULL;
    int nkeyrec = 0;
    int status = 0;

    if (fits_hdr2str(fptr, 0, NULL, 0, &header, &nkeyrec, &status)) {
        return;
    }

    int nreject = 0;
    int wcs_stat = wcspih(header, nkeyrec, WCSHDR_all, 2, &nreject, &ws->nwcs, &ws->wcs);
    fits_free_memory(header, &status);

    if (wcs_stat != 0 || ws->nwcs <= 0 || !ws->wcs) {
        free_wcs_state(ws);
        return;
    }

    // Apply standard WCS fixes and initialize distortion polynomials (SIP, TPV, etc.)
    int stat[NWCSFIX];
    wcsfix(1, NULL, &ws->wcs[0], stat);
    if (wcsset(&ws->wcs[0]) != 0) {
        free_wcs_state(ws);
        return;
    }

    ws->valid = 1;
}

// Convert 0-based FITS pixel (px, py) -> (ra_deg, dec_deg) using wcslib
static int pix_to_world(WCSState *ws, double px, double py, double *ra, double *dec) {
    if (!ws->valid || !ws->wcs) return 0;

    // WCSLIB expects 1-based FITS pixel coordinates
    double pixcrd[2] = { px + 1.0, py + 1.0 };
    double imgcrd[2] = { 0.0, 0.0 };
    double phi = 0.0, theta = 0.0;
    double world[2] = { 0.0, 0.0 };
    int stat[1] = { 0 };

    if (wcsp2s(&ws->wcs[0], 1, 2, pixcrd, imgcrd, &phi, &theta, world, stat) != 0 || stat[0] != 0) {
        return 0;
    }

    int lng = ws->wcs[0].lng;
    int lat = ws->wcs[0].lat;
    if (lng < 0 || lng > 1 || lat < 0 || lat > 1) {
        lng = 0;
        lat = 1;
    }

    *ra = fmod(world[lng], 360.0);
    if (*ra < 0.0) *ra += 360.0;
    *dec = world[lat];
    return 1;
}

static void format_ra(double ra_deg, char *buf, size_t len) {
    double hours = ra_deg / 15.0;
    int h = (int)floor(hours);
    double rem_m = (hours - h) * 60.0;
    int m = (int)floor(rem_m);
    double s = (rem_m - m) * 60.0;
    if (s >= 59.995) { s = 0.0; m++; }
    if (m >= 60) { m = 0; h = (h + 1) % 24; }
    snprintf(buf, len, "%02d:%02d:%05.2f", h, m, s);
}

static void format_dec(double dec_deg, char *buf, size_t len) {
    char sign = (dec_deg < 0.0) ? '-' : '+';
    double ad = fabs(dec_deg);
    int d = (int)floor(ad);
    double rem_m = (ad - d) * 60.0;
    int m = (int)floor(rem_m);
    double s = (rem_m - m) * 60.0;
    if (s >= 59.95) { s = 0.0; m++; }
    if (m >= 60) { m = 0; d++; }
    snprintf(buf, len, "%c%02d:%02d:%04.1f", sign, d, m, s);
}

// --- File list & directory scanning ---

static int is_fits_ext(const char *name) {
    const char *dot = strrchr(name, '.');
    if (!dot) return 0;
    if (strcasecmp(dot, ".fits") == 0 || strcasecmp(dot, ".fit") == 0 || strcasecmp(dot, ".fts") == 0
        || strcasecmp(dot, ".new") == 0)
        return 1;
    if (strcasecmp(dot, ".gz") == 0 && dot - name > 4) {
        if (strncasecmp(dot - 4, ".fit", 4) == 0 || strncasecmp(dot - 5, ".fits", 5) == 0)
            return 1;
    }
    return 0;
}

static int cmp_str(const void *a, const void *b) {
    return strcmp(*(const char **)a, *(const char **)b);
}

static void scan_directory(FileList *fl, const char *target_basename) {
    for (int i = 0; i < fl->count; i++) free(fl->files[i]);
    free(fl->files);
    fl->files = NULL;
    fl->count = 0;

    DIR *d = opendir(fl->dir);
    if (!d) return;

    struct dirent *ent;
    int cap = 64;
    fl->files = (char**)malloc(cap * sizeof(char *));

    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        if (!is_fits_ext(ent->d_name)) continue;

        char full[4096];
        snprintf(full, sizeof(full), "%s/%s", fl->dir, ent->d_name);
        struct stat st;
        if (stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
            if (fl->count >= cap) {
                cap *= 2;
                fl->files = (char**)realloc(fl->files, cap * sizeof(char *));
            }
            fl->files[fl->count++] = strdup(ent->d_name);
        }
    }
    closedir(d);

    if (fl->count > 0) {
        qsort(fl->files, fl->count, sizeof(char *), cmp_str);
        fl->current = 0;
        if (target_basename) {
            for (int i = 0; i < fl->count; i++) {
                if (strcmp(fl->files[i], target_basename) == 0) {
                    fl->current = i;
                    break;
                }
            }
        }
    } else {
        fl->current = -1;
    }
}

// --- Statistics, Histogram & LUT ---

static void compute_3rms_cuts(const double *data, size_t n, double *out_min, double *out_max) {
    if (n == 0) { *out_min = 0; *out_max = 1; return; }
    double mean = 0.0, m2 = 0.0;
    size_t count = 0;

    for (size_t i = 0; i < n; i++) {
        double v = data[i];
        if (!isfinite(v)) continue;
        count++;
        double delta = v - mean;
        mean += delta / count;
        m2 += delta * (v - mean);
    }
    if (count < 2) { *out_min = mean; *out_max = mean + 1.0; return; }
    double std = sqrt(m2 / (count - 1));

    for (int iter = 0; iter < 3; iter++) {
        double lo = mean - 3.0 * std;
        double hi = mean + 3.0 * std;
        double n_mean = 0.0, n_m2 = 0.0;
        size_t n_cnt = 0;
        for (size_t i = 0; i < n; i++) {
            double v = data[i];
            if (!isfinite(v) || v < lo || v > hi) continue;
            n_cnt++;
            double delta = v - n_mean;
            n_mean += delta / n_cnt;
            n_m2 += delta * (v - n_mean);
        }
        if (n_cnt < 2) break;
        mean = n_mean;
        std = sqrt(n_m2 / (n_cnt - 1));
    }

    *out_min = mean - 3.0 * std;
    *out_max = mean + 3.0 * std;
    if (*out_max <= *out_min) *out_max = *out_min + 1e-6;
}

static void update_lut(AppState *app) {
    if (!app->raw) return;
    size_t npix = (size_t)app->img_w * app->img_h;

    memset(app->hist, 0, sizeof(app->hist));
    double full_span = app->data_max - app->data_min;
    if (full_span <= 0) full_span = 1.0;
    for (size_t i = 0; i < npix; i++) {
        double v = app->raw[i];
        if (!isfinite(v)) continue;
        int bin = (int)(((v - app->data_min) / full_span) * (HIST_BINS - 1));
        if (bin < 0) bin = 0;
        if (bin >= HIST_BINS) bin = HIST_BINS - 1;
        app->hist[bin]++;
    }

    double lo = app->data_min, hi = app->data_max;
    if (app->stretch == STRETCH_3RMS) {
        compute_3rms_cuts(app->raw, npix, &lo, &hi);
    } else if (app->stretch == STRETCH_CUTS) {
        if (!app->cuts_initialized) {
            app->cut_min = app->data_min;
            app->cut_max = app->data_max;
            app->cuts_initialized = 1;
        }
        lo = app->cut_min;
        hi = app->cut_max;
    }

    if (hi <= lo) hi = lo + 1e-9;

    if (app->stretch == STRETCH_LINEAR) {
        for (int i = 0; i < HIST_BINS; i++) {
            uint8_t val = (uint8_t)((i * 255) / (HIST_BINS - 1));
            app->lut[i] = app->invert ? (255 - val) : val;
        }
        app->cut_min = app->data_min;
        app->cut_max = app->data_max;
    } else {
        uint32_t sub_hist[HIST_BINS] = {0};
        double span = hi - lo;
        uint64_t valid_cnt = 0;
        for (size_t i = 0; i < npix; i++) {
            double v = app->raw[i];
            if (!isfinite(v)) continue;
            if (v <= lo) {
                sub_hist[0]++;
            } else if (v >= hi) {
                sub_hist[HIST_BINS - 1]++;
            } else {
                int b = (int)(((v - lo) / span) * (HIST_BINS - 1));
                if (b < 0) b = 0;
                if (b >= HIST_BINS) b = HIST_BINS - 1;
                sub_hist[b]++;
            }
            valid_cnt++;
        }
        if (valid_cnt == 0) valid_cnt = 1;
        uint64_t cdf = 0;
        uint64_t cdf_min = 0;
        int found_min = 0;
        for (int i = 0; i < HIST_BINS; i++) {
            cdf += sub_hist[i];
            if (!found_min && sub_hist[i] > 0) {
                cdf_min = cdf;
                found_min = 1;
            }
            uint8_t val = 0;
            if (valid_cnt > cdf_min) {
                double norm = (double)(cdf - cdf_min) / (double)(valid_cnt - cdf_min);
                if (norm < 0.0) norm = 0.0;
                if (norm > 1.0) norm = 1.0;
                val = (uint8_t)(norm * 255.0 + 0.5);
            }
            app->lut[i] = app->invert ? (255 - val) : val;
        }
        app->cut_min = lo;
        app->cut_max = hi;
    }
}
static inline uint8_t map_pixel(const AppState *app, double v) {
    if (!isfinite(v)) return 0;
    double lo = (app->stretch == STRETCH_LINEAR) ? app->data_min : app->cut_min;
    double hi = (app->stretch == STRETCH_LINEAR) ? app->data_max : app->cut_max;
    double span = hi - lo;
    if (span <= 0) return app->lut[0];
    int b = (int)(((v - lo) / span) * (HIST_BINS - 1));
    if (b < 0) b = 0;
    if (b >= HIST_BINS) b = HIST_BINS - 1;
    return app->lut[b];
}
// --- FITS Loader ---
static int load_fits_file(AppState *app, const char *filepath, int first_load) {
    fitsfile *fptr = NULL;
    int status = 0;
    if (fits_open_image(&fptr, filepath, READONLY, &status)) {
        fits_report_error(stderr, status);
        return 0;
    }
    int naxis = 0;
    long naxes[3] = {1, 1, 1};
    fits_get_img_dim(fptr, &naxis, &status);
    if (naxis < 2) {
        fprintf(stderr, "Error: FITS image has fewer than 2 dimensions (%s)\n", filepath);
        fits_close_file(fptr, &status);
        return 0;
    }
    fits_get_img_size(fptr, 2, naxes, &status);
    int w = (int)naxes[0];
    int h = (int)naxes[1];
    size_t npix = (size_t)w * h;
    double *buf = (double*)malloc(npix * sizeof(double));
    if (!buf) {
        fits_close_file(fptr, &status);
        return 0;
    }
    long fpixel[2] = {1, 1};
    int anynull = 0;
    double nulval = NAN;
    if (fits_read_pix(fptr, TDOUBLE, fpixel, npix, &nulval, buf, &anynull, &status)) {
        fits_report_error(stderr, status);
        free(buf);
        fits_close_file(fptr, &status);
        return 0;
    }
    parse_wcs(fptr, &app->wcs_state);
    fits_close_file(fptr, &status);
    free(app->raw);
    app->raw = buf;
    app->img_w = w;
    app->img_h = h;
    app->notice[0] = '\0';
    double dmin = INFINITY, dmax = -INFINITY;
    for (size_t i = 0; i < npix; i++) {
        if (isfinite(buf[i])) {
            if (buf[i] < dmin) dmin = buf[i];
            if (buf[i] > dmax) dmax = buf[i];
        }
    }
    if (!isfinite(dmin)) { dmin = 0.0; dmax = 1.0; }
    app->data_min = dmin;
    app->data_max = dmax;
    app->cuts_initialized = 0;
    update_lut(app);
    if (first_load) {
        double sx = (double)app->win_w / w;
        double sy = (double)app->win_h / h;
        app->scale = (sx < sy) ? sx : sy;
        app->pan_x = (app->win_w - w * app->scale) * 0.5;
        app->pan_y = (app->win_h - h * app->scale) * 0.5;
    }
    return 1;
}
// --- Rendering & JPEG Export ---
static double pick_grid_step(double scale) {
    double raw_step = 85.0 / scale;
    double mag = pow(10.0, floor(log10(raw_step)));
    double norm = raw_step / mag;
    if (norm < 1.5) return 1.0 * mag;
    if (norm < 3.5) return 2.0 * mag;
    if (norm < 7.5) return 5.0 * mag;
    return 10.0 * mag;
}
// Build rendered Imlib_Image of the current view (used for both display and JPEG save)
static Imlib_Image compose_view_image(AppState *app, int include_hud) {
    Imlib_Image canvas = imlib_create_image(app->win_w, app->win_h);
    imlib_context_set_image(canvas);
    DATA32 *dst = imlib_image_get_data();
    for (int i = 0; i < app->win_w * app->win_h; i++) dst[i] = 0xFF181818;
    int x0 = (int)floor((0.0 - app->pan_x) / app->scale);
    int x1 = (int)ceil((app->win_w - app->pan_x) / app->scale);
    int y0 = (int)floor((0.0 - app->pan_y) / app->scale);
    int y1 = (int)ceil((app->win_h - app->pan_y) / app->scale);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > app->img_w) x1 = app->img_w;
    if (y1 > app->img_h) y1 = app->img_h;
    int scr_x0 = (int)floor(app->pan_x + x0 * app->scale);
    int scr_x1 = (int)ceil(app->pan_x + x1 * app->scale);
    int scr_y0 = (int)floor(app->pan_y + y0 * app->scale);
    int scr_y1 = (int)ceil(app->pan_y + y1 * app->scale);
    if (scr_x0 < 0) scr_x0 = 0;
    if (scr_y0 < 0) scr_y0 = 0;
    if (scr_x1 > app->win_w) scr_x1 = app->win_w;
    if (scr_y1 > app->win_h) scr_y1 = app->win_h;
    double inv_scale = 1.0 / app->scale;
    for (int sy = scr_y0; sy < scr_y1; sy++) {
        int iy_top = (int)((sy - app->pan_y) * inv_scale);
        if (iy_top < 0 || iy_top >= app->img_h) continue;
        int fits_y = app->img_h - 1 - iy_top;
        const double *row_ptr = app->raw + (size_t)fits_y * app->img_w;
        DATA32 *dst_row = dst + sy * app->win_w;
        for (int sx = scr_x0; sx < scr_x1; sx++) {
            int ix = (int)((sx - app->pan_x) * inv_scale);
            if (ix < 0 || ix >= app->img_w) continue;
            uint8_t g = map_pixel(app, row_ptr[ix]);
            dst_row[sx] = 0xFF000000 | ((uint32_t)g << 16) | ((uint32_t)g << 8) | g;
        }
    }
    imlib_image_put_back_data(dst);
    imlib_context_set_font(app->font);
    // Draw coordinate grid
    if (app->show_grid) {
        double step = pick_grid_step(app->scale);
        int istep = (step < 1.0) ? 1 : (int)round(step);
        int mid_fy = app->img_h / 2;
        int mid_fx = app->img_w / 2;
        int start_gx = (x0 / istep) * istep;
        for (int gx = start_gx; gx <= x1; gx += istep) {
            int sx = (int)round(app->pan_x + gx * app->scale);
            if (sx < 0 || sx >= app->win_w) continue;
            int thick = (gx % 100 == 0 || gx % 1000 == 0) ? 2 : 1;
            imlib_context_set_color(0, 220, 0, 190);
            imlib_image_fill_rectangle(sx, 0, thick, app->win_h);
            char glabel[64];
            double ra, dec;
            if (pix_to_world(&app->wcs_state, gx, mid_fy, &ra, &dec)) {
                format_ra(ra, glabel, sizeof(glabel));
            } else {
                snprintf(glabel, sizeof(glabel), "%d", gx);
            }
            imlib_context_set_color(0, 240, 0, 230);
            imlib_text_draw(sx + 3, app->win_h - 18, glabel);
        }
        int start_gy = (y0 / istep) * istep;
        for (int gy = start_gy; gy <= y1; gy += istep) {
            int sy = (int)round(app->pan_y + (app->img_h - gy) * app->scale);
            if (sy < 0 || sy >= app->win_h) continue;
            int thick = (gy % 100 == 0 || gy % 1000 == 0) ? 2 : 1;
            imlib_context_set_color(0, 220, 0, 190);
            imlib_image_fill_rectangle(0, sy, app->win_w, thick);

            char glabel[64];
            double ra, dec;
            if (pix_to_world(&app->wcs_state, mid_fx, gy, &ra, &dec)) {
                format_dec(dec, glabel, sizeof(glabel));
            } else {
                snprintf(glabel, sizeof(glabel), "%d", gy);
            }
            imlib_context_set_color(0, 240, 0, 230);
            imlib_text_draw(6, sy + 2, glabel);
        }
    }
    // Draw active slice line overlay
    if (app->show_slice && app->has_slice) {
        int sx0 = (int)round(app->pan_x + app->slice_x0 * app->scale);
        int sy0 = (int)round(app->pan_y + (app->img_h - app->slice_y0) * app->scale);
        int sx1 = (int)round(app->pan_x + app->slice_x1 * app->scale);
        int sy1 = (int)round(app->pan_y + (app->img_h - app->slice_y1) * app->scale);
        imlib_context_set_color(255, 220, 0, 255);
        imlib_image_draw_line(sx0, sy0, sx1, sy1, 0);
    }
    if (include_hud) {
        double cur_fx = (app->cursor_x - app->pan_x) / app->scale;
        double cur_fy = app->img_h - 1.0 - (app->cursor_y - app->pan_y) / app->scale;
        char wcs_str[128] = "";
        double ra, dec;
        if (pix_to_world(&app->wcs_state, cur_fx, cur_fy, &ra, &dec)) {
            char ra_s[32], dec_s[32];
            format_ra(ra, ra_s, sizeof(ra_s));
            format_dec(dec, dec_s, sizeof(dec_s));
            snprintf(wcs_str, sizeof(wcs_str), " | RA %s Dec %s", ra_s, dec_s);
        }
        const char *fname = (app->flist.current >= 0) ? app->flist.files[app->flist.current] : "none";
        char status_str[512];
        snprintf(status_str, sizeof(status_str),
                 "[%d/%d] %s [%dx%d] scale: %.3f px/px%s%s%s%s",
                 app->flist.current + 1, app->flist.count,
                 fname, app->img_w, app->img_h, app->scale, wcs_str,
                 app->watch_new ? " [WATCH]" : "",
                 app->invert ? " [INV]" : "",
                 app->notice);
        imlib_context_set_color(0, 0, 0, 210);
        imlib_text_draw(11, 9, status_str);
        imlib_context_set_color(255, 40, 40, 255);
        imlib_text_draw(10, 8, status_str);
    }
    return canvas;
}
static void render_main(AppState *app) {
    if (!app->raw) return;
    Imlib_Image canvas = compose_view_image(app, 1);
    imlib_context_set_image(canvas);
    imlib_context_set_drawable(app->main_win);
    imlib_render_image_on_drawable(0, 0);
    imlib_free_image();
}
static void save_current_jpeg(AppState *app) {
    if (!app->raw || app->flist.current < 0) return;
    char base[1024];
    strncpy(base, app->flist.files[app->flist.current], sizeof(base) - 1);
    base[sizeof(base) - 1] = '\0';
    // Strip .gz if present, then strip FITS extension and append .jpg
    size_t len = strlen(base);
    if (len > 3 && strcasecmp(base + len - 3, ".gz") == 0) {
        base[len - 3] = '\0';
    }
    char *dot = strrchr(base, '.');
    if (dot && (strcasecmp(dot, ".fits") == 0 || strcasecmp(dot, ".fit") == 0 || strcasecmp(dot, ".fts") == 0)) {
        *dot = '\0';
    }
    char out_path[4096];
    snprintf(out_path, sizeof(out_path), "%s/%s.jpg", app->flist.dir, base);
    Imlib_Image shot = compose_view_image(app, 0);
    imlib_context_set_image(shot);
    imlib_image_set_format("jpg");
    imlib_image_attach_data_value("quality", NULL, 92, NULL);
    Imlib_Load_Error err = IMLIB_LOAD_ERROR_NONE;
    imlib_save_image_with_error_return(out_path, &err);
    imlib_free_image();
    if (err == IMLIB_LOAD_ERROR_NONE) {
        snprintf(app->notice, sizeof(app->notice), " [Saved: %s.jpg]", base);
    } else {
        snprintf(app->notice, sizeof(app->notice), " [Save error: %d]", err);
    }
    render_main(app);
}

static void render_zoom(AppState *app) {
    if (!app->show_zoom || !app->raw) return;

    int half_cells = (ZOOM_WIN_SIZE / ZOOM_FACTOR) / 2;
    int cx = (int)floor((app->cursor_x - app->pan_x) / app->scale);
    int cy_top = (int)floor((app->cursor_y - app->pan_y) / app->scale);
    int cy_fits = app->img_h - 1 - cy_top;

    Imlib_Image zimg = imlib_create_image(ZOOM_WIN_SIZE, ZOOM_WIN_SIZE);
    imlib_context_set_image(zimg);
    imlib_context_set_color(20, 20, 25, 255);
    imlib_image_fill_rectangle(0, 0, ZOOM_WIN_SIZE, ZOOM_WIN_SIZE);

    for (int dy = -half_cells; dy <= half_cells; dy++) {
        int fy = cy_fits - dy;
        for (int dx = -half_cells; dx <= half_cells; dx++) {
            int fx = cx + dx;
            if (fx < 0 || fx >= app->img_w || fy < 0 || fy >= app->img_h) continue;
            uint8_t g = map_pixel(app, app->raw[(size_t)fy * app->img_w + fx]);
            imlib_context_set_color(g, g, g, 255);
            int px = (dx + half_cells) * ZOOM_FACTOR;
            int py = (dy + half_cells) * ZOOM_FACTOR;
            imlib_image_fill_rectangle(px, py, ZOOM_FACTOR, ZOOM_FACTOR);
        }
    }

    int mid = half_cells * ZOOM_FACTOR;
    imlib_context_set_color(255, 50, 50, 255);
    imlib_image_draw_rectangle(mid, mid, ZOOM_FACTOR, ZOOM_FACTOR);

    imlib_context_set_color(130, 135, 145, 255);
    imlib_image_draw_rectangle(0, 0, ZOOM_WIN_SIZE, ZOOM_WIN_SIZE);

    if (cx >= 0 && cx < app->img_w && cy_fits >= 0 && cy_fits < app->img_h) {
        double val = app->raw[(size_t)cy_fits * app->img_w + cx];
        char info[256];
        snprintf(info, sizeof(info), "(%d, %d): %.4g", cx, cy_fits, val);
        imlib_context_set_font(app->font);
        imlib_context_set_color(0, 0, 0, 215);
        imlib_image_fill_rectangle(1, ZOOM_WIN_SIZE - 21, ZOOM_WIN_SIZE - 2, 20);
        imlib_context_set_color(255, 80, 80, 255);
        imlib_text_draw(6, ZOOM_WIN_SIZE - 19, info);
    }

    imlib_context_set_drawable(app->zoom_win);
    imlib_render_image_on_drawable(0, 0);
    imlib_free_image();
}

static void render_slice(AppState *app) {
    if (!app->show_slice || !app->raw) return;

    Imlib_Image simg = imlib_create_image(SLICE_WIN_W, SLICE_WIN_H);
    imlib_context_set_image(simg);
    imlib_context_set_color(25, 28, 32, 255);
    imlib_image_fill_rectangle(0, 0, SLICE_WIN_W, SLICE_WIN_H);
    imlib_context_set_font(app->font);

    int pad_l = 65, pad_r = 15, pad_t = 25, pad_b = 35;
    int plot_w = SLICE_WIN_W - pad_l - pad_r;
    int plot_h = SLICE_WIN_H - pad_t - pad_b;

    imlib_context_set_color(90, 95, 105, 255);
    imlib_image_draw_rectangle(pad_l, pad_t, plot_w, plot_h);

    if (!app->has_slice) {
        imlib_context_set_color(200, 200, 200, 255);
        imlib_text_draw(pad_l + 20, pad_t + plot_h / 2 - 8,
                        "Drag Left Mouse Button on image to draw slice");
    } else {
        double dx = app->slice_x1 - app->slice_x0;
        double dy = app->slice_y1 - app->slice_y0;
        double dist = hypot(dx, dy);
        int nsamples = (int)ceil(dist) + 1;
        if (nsamples < 2) nsamples = 2;

        double *vals = (double*)malloc(nsamples * sizeof(double));
        double vmin = INFINITY, vmax = -INFINITY;

        for (int i = 0; i < nsamples; i++) {
            double t = (double)i / (nsamples - 1);
            int ix = (int)round(app->slice_x0 + t * dx);
            int iy = (int)round(app->slice_y0 + t * dy);
            double v = NAN;
            if (ix >= 0 && ix < app->img_w && iy >= 0 && iy < app->img_h) {
                v = app->raw[(size_t)iy * app->img_w + ix];
            }
            vals[i] = v;
            if (isfinite(v)) {
                if (v < vmin) vmin = v;
                if (v > vmax) vmax = v;
            }
        }

        if (!isfinite(vmin)) { vmin = 0.0; vmax = 1.0; }
        if (vmax <= vmin) vmax = vmin + 1e-6;

        imlib_context_set_color(80, 220, 120, 255);
        int prev_px = -1, prev_py = -1;
        for (int i = 0; i < nsamples; i++) {
            if (!isfinite(vals[i])) { prev_px = -1; continue; }
            int px = pad_l + (int)round(((double)i / (nsamples - 1)) * (plot_w - 1));
            int py = pad_t + plot_h - 1 - (int)round(((vals[i] - vmin) / (vmax - vmin)) * (plot_h - 1));
            if (prev_px >= 0) {
                imlib_image_draw_line(prev_px, prev_py, px, py, 0);
            }
            prev_px = px;
            prev_py = py;
        }
        free(vals);

        char label[256];
        imlib_context_set_color(220, 220, 220, 255);
        snprintf(label, sizeof(label), "%.4g", vmax);
        imlib_text_draw(5, pad_t, label);
        snprintf(label, sizeof(label), "%.4g", vmin);
        imlib_text_draw(5, pad_t + plot_h - 14, label);

        snprintf(label, sizeof(label), "(%.0f,%.0f) -> (%.0f,%.0f)  len: %.1f px",
                 app->slice_x0, app->slice_y0, app->slice_x1, app->slice_y1, dist);
        imlib_text_draw(pad_l, 5, label);
    }

    imlib_context_set_drawable(app->slice_win);
    imlib_render_image_on_drawable(0, 0);
    imlib_free_image();
}

static void render_cuts(AppState *app) {
    if (!app->show_cuts || !app->raw) return;

    int cw = app->cuts_w;
    int ch = app->cuts_h;
    Imlib_Image cimg = imlib_create_image(cw, ch);
    imlib_context_set_image(cimg);
    imlib_context_set_color(30, 33, 38, 255);
    imlib_image_fill_rectangle(0, 0, cw, ch);
    imlib_context_set_font(app->font);

    int pad_l = 16, pad_r = 16, pad_t = 28, pad_b = 20;
    int plot_w = cw - pad_l - pad_r;
    int plot_h = ch - pad_t - pad_b;
    if (plot_w < 10) plot_w = 10;
    if (plot_h < 10) plot_h = 10;

    double *cols = (double*)calloc(plot_w, sizeof(double));
    double max_col = 0.0;
    for (int b = 0; b < HIST_BINS; b++) {
        int col = (int)(((long long)b * plot_w) / HIST_BINS);
        if (col >= plot_w) col = plot_w - 1;
        cols[col] += app->hist[b];
    }
    for (int x = 0; x < plot_w; x++) {
        cols[x] = log10(cols[x] + 1.0);
        if (cols[x] > max_col) max_col = cols[x];
    }
    if (max_col <= 0.0) max_col = 1.0;

    imlib_context_set_color(100, 165, 235, 255);
    for (int x = 0; x < plot_w; x++) {
        int bar_h = (int)round((cols[x] / max_col) * (plot_h - 2));
        if (bar_h > 0) {
            imlib_image_fill_rectangle(pad_l + x, pad_t + plot_h - bar_h, 1, bar_h);
        }
    }
    free(cols);

    imlib_context_set_color(100, 105, 115, 255);
    imlib_image_draw_rectangle(pad_l, pad_t, plot_w, plot_h);

    double full_span = app->data_max - app->data_min;
    if (full_span <= 0) full_span = 1.0;
    int lx = pad_l + (int)round(((app->cut_min - app->data_min) / full_span) * plot_w);
    int rx = pad_l + (int)round(((app->cut_max - app->data_min) / full_span) * plot_w);
    if (lx < pad_l) lx = pad_l;
    if (lx > pad_l + plot_w) lx = pad_l + plot_w;
    if (rx < pad_l) rx = pad_l;
    if (rx > pad_l + plot_w) rx = pad_l + plot_w;

    imlib_context_set_color(255, 80, 80, 255);
    imlib_image_fill_rectangle(lx, pad_t, 2, plot_h);
    imlib_context_set_color(80, 255, 120, 255);
    imlib_image_fill_rectangle(rx, pad_t, 2, plot_h);

    char hdr[256];
    snprintf(hdr, sizeof(hdr), "Click %s cut | L: %.4g  R: %.4g  [c: close]",
             (app->cuts_click_state == 0) ? "LEFT" : "RIGHT",
             app->cut_min, app->cut_max);
    imlib_context_set_color(235, 235, 235, 255);
    imlib_text_draw(pad_l, 6, hdr);

    imlib_context_set_color(130, 135, 145, 255);
    imlib_image_draw_rectangle(0, 0, cw, ch);
    imlib_image_draw_line(cw - 14, ch - 2, cw - 2, ch - 14, 0);
    imlib_image_draw_line(cw - 9,  ch - 2, cw - 2, ch - 9,  0);
    imlib_image_draw_line(cw - 4,  ch - 2, cw - 2, ch - 4,  0);

    imlib_context_set_drawable(app->cuts_win);
    imlib_render_image_on_drawable(0, 0);
    imlib_free_image();
}

// --- Sync Modal/Overlay Window Positions ---

static void sync_overlay_positions(AppState *app) {
    Window child;
    XTranslateCoordinates(app->dpy, app->main_win, RootWindow(app->dpy, app->screen),
                          0, 0, &app->main_root_x, &app->main_root_y, &child);
    if (app->show_zoom) {
        XMoveWindow(app->dpy, app->zoom_win,
                    app->main_root_x + app->zoom_off_x,
                    app->main_root_y + app->zoom_off_y);
    }
    if (app->show_cuts) {
        XMoveResizeWindow(app->dpy, app->cuts_win,
                          app->main_root_x + app->cuts_off_x,
                          app->main_root_y + app->cuts_off_y,
                          app->cuts_w, app->cuts_h);
    }
}

// --- Popup Menu ---

static void menu_draw(AppState *app) {
    PopupMenu *m = &app->menu;
    if (!m->active) return;

    int total_h = MENU_COUNT * m->item_h;
    Imlib_Image buf = imlib_create_image(m->width, total_h);
    imlib_context_set_image(buf);
    imlib_context_set_font(app->font);

    imlib_context_set_color(38, 40, 45, 255);
    imlib_image_fill_rectangle(0, 0, m->width, total_h);

    int checks[MENU_COUNT] = {
        app->show_cuts,
        app->stretch == STRETCH_3RMS,
        app->show_grid,
        app->invert,
        -1, // Save JPEG is an action, not a toggle
        app->watch_new,
        app->show_slice,
        app->show_zoom
    };

    for (int i = 0; i < MENU_COUNT; i++) {
        int y = i * m->item_h;
        if (i == m->hovered) {
            imlib_context_set_color(65, 120, 175, 255);
            imlib_image_fill_rectangle(1, y + 1, m->width - 2, m->item_h - 2);
        }

        char line[512];
        if (checks[i] >= 0) {
            snprintf(line, sizeof(line), "[%s]  %s  (%s)",
                     checks[i] ? "*" : " ", MENU_LABELS[i], MENU_SHORTCUTS[i]);
        } else {
            snprintf(line, sizeof(line), "     %s  (%s)",
                     MENU_LABELS[i], MENU_SHORTCUTS[i]);
        }

        imlib_context_set_color(240, 240, 240, 255);
        int tw = 0, th = 0;
        imlib_get_text_size(line, &tw, &th);
        imlib_text_draw(10, y + (m->item_h - th) / 2, line);
    }

    imlib_context_set_color(120, 125, 135, 255);
    imlib_image_draw_rectangle(0, 0, m->width, total_h);

    imlib_context_set_drawable(m->win);
    imlib_render_image_on_drawable(0, 0);
    imlib_free_image();
}

static void menu_toggle(AppState *app, int root_x, int root_y) {
    PopupMenu *m = &app->menu;
    if (m->active) {
        XUngrabPointer(app->dpy, CurrentTime);
        XUnmapWindow(app->dpy, m->win);
        m->active = 0;
        m->hovered = -1;
    } else {
        m->active = 1;
        m->hovered = -1;
        XMoveWindow(app->dpy, m->win, root_x, root_y);
        XMapRaised(app->dpy, m->win);
        XGrabPointer(app->dpy, m->win, False,
                     PointerMotionMask | ButtonPressMask | ButtonReleaseMask,
                     GrabModeAsync, GrabModeAsync, None, None, CurrentTime);
        menu_draw(app);
    }
}

// --- Window Toggle Helpers ---

static void set_aux_window(AppState *app, Window w, int *flag, int state) {
    *flag = state;
    if (*flag) {
        sync_overlay_positions(app);
        XMapRaised(app->dpy, w);
    } else {
        XUnmapWindow(app->dpy, w);
    }
}

static void execute_action(AppState *app, int idx) {
    switch (idx) {
    case 0: // c - Toggle cuts
        set_aux_window(app, app->cuts_win, &app->show_cuts, !app->show_cuts);
        if (app->show_cuts) {
            app->stretch = STRETCH_CUTS;
            app->cuts_click_state = 0;
            update_lut(app);
            render_cuts(app);
            render_main(app);
        }
        break;
    case 1: // e - Toggle equalization (3RMS)
        app->stretch = (app->stretch == STRETCH_3RMS) ? STRETCH_LINEAR : STRETCH_3RMS;
        update_lut(app);
        render_main(app);
        if (app->show_zoom) render_zoom(app);
        if (app->show_cuts) render_cuts(app);
        break;
    case 2: // g - Toggle grid
        app->show_grid = !app->show_grid;
        render_main(app);
        break;
    case 3: // i - Invert
        app->invert = !app->invert;
        update_lut(app);
        render_main(app);
        if (app->show_zoom) render_zoom(app);
        break;
    case 4: // j - Save JPEG
        save_current_jpeg(app);
        break;
    case 5: // n - Toggle new files (inotify)
        app->watch_new = !app->watch_new;
        if (app->watch_new && app->watch_fd < 0) {
            app->watch_fd = inotify_add_watch(app->inotify_fd, app->flist.dir,
                                              IN_CLOSE_WRITE | IN_MOVED_TO);
        } else if (!app->watch_new && app->watch_fd >= 0) {
            inotify_rm_watch(app->inotify_fd, app->watch_fd);
            app->watch_fd = -1;
        }
        render_main(app);
        break;
    case 6: // s - Toggle slice window
        set_aux_window(app, app->slice_win, &app->show_slice, !app->show_slice);
        if (app->show_slice) render_slice(app);
        render_main(app);
        break;
    case 7: // z - Toggle zoom window
        set_aux_window(app, app->zoom_win, &app->show_zoom, !app->show_zoom);
        if (app->show_zoom) render_zoom(app);
        break;
    }
}
static void goto_file_index(AppState *app, int target_idx) {
    if (app->flist.count <= 0) return;
    if (target_idx < 0) target_idx = 0;
    if (target_idx >= app->flist.count) target_idx = app->flist.count - 1;
    app->flist.current = target_idx;
    char full[BUFSIZ];
    snprintf(full, sizeof(full), "%s/%s", app->flist.dir, app->flist.files[target_idx]);
    if (load_fits_file(app, full, 0)) {
        render_main(app);
        if (app->show_zoom) render_zoom(app);
        if (app->show_slice) render_slice(app);
        if (app->show_cuts) render_cuts(app);
    }
}
static void switch_file(AppState *app, int delta) {
    if (app->flist.count <= 0) return;
    int next = (app->flist.current + delta) % app->flist.count;
    if (next < 0) next += app->flist.count;
    goto_file_index(app, next);
}
static void change_zoom(AppState *app, double factor, int cx, int cy) {
    double new_scale = app->scale * factor;
    if (new_scale < 0.02) new_scale = 0.02;
    if (new_scale > 64.0) new_scale = 64.0;
    double img_x = (cx - app->pan_x) / app->scale;
    double img_y = (cy - app->pan_y) / app->scale;
    app->scale = new_scale;
    app->pan_x = cx - img_x * app->scale;
    app->pan_y = cy - img_y * app->scale;
    render_main(app);
}
// --- Inotify Handler ---
static void handle_inotify(AppState *app) {
    char buf[BUFSIZ] __attribute__((aligned(alignof(struct inotify_event))));
    ssize_t len = read(app->inotify_fd, buf, sizeof(buf));
    if (len <= 0) return;
    char latest_file[PATH_MAX] = {0};
    for (char *ptr = buf; ptr < buf + len; ) {
        struct inotify_event *ev = (struct inotify_event *)ptr;
        if (ev->len > 0 && is_fits_ext(ev->name)) {
            strncpy(latest_file, ev->name, sizeof(latest_file) - 1);
        }
        ptr += sizeof(struct inotify_event) + ev->len;
    }
    if (*latest_file != '\0') {
        scan_directory(&app->flist, latest_file);
        if (app->flist.current >= 0) {
            goto_file_index(app, app->flist.current);
        }
    }
}
// --- Main Entry ---

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <file.fits | directory>\n", argv[0]);
        return 1;
    }
    AppState app = {0};
    app.win_w = 1024;
    app.win_h = 768;
    app.zoom_off_x = app.win_w - ZOOM_WIN_SIZE - 16;
    app.zoom_off_y = 32;
    app.cuts_off_x = 20;
    app.cuts_off_y = app.win_h - 240;
    app.cuts_w = 540;
    app.cuts_h = 220;
    app.watch_fd = -1;
    app.inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    struct stat st;
    if (stat(argv[1], &st) != 0) {
        perror("stat");
        return 1;
    }
    char *target_base = NULL;
    if (S_ISDIR(st.st_mode)) {
        realpath(argv[1], app.flist.dir);
    } else {
        char *tmp_dir = strdup(argv[1]);
        char *tmp_base = strdup(argv[1]);
        realpath(dirname(tmp_dir), app.flist.dir);
        target_base = strdup(basename(tmp_base));
        free(tmp_dir);
        free(tmp_base);
    }
    scan_directory(&app.flist, target_base);
    free(target_base);
    if (app.flist.count == 0) {
        fprintf(stderr, "No FITS files found in %s\n", app.flist.dir);
        return 1;
    }
    app.dpy = XOpenDisplay(NULL);
    if (!app.dpy) {
        fprintf(stderr, "Cannot open X display\n");
        return 1;
    }
    app.screen = DefaultScreen(app.dpy);
    app.wm_delete = XInternAtom(app.dpy, "WM_DELETE_WINDOW", False);
    imlib_context_set_display(app.dpy);
    imlib_context_set_visual(DefaultVisual(app.dpy, app.screen));
    imlib_context_set_colormap(DefaultColormap(app.dpy, app.screen));
    imlib_add_path_to_font_path("/usr/share/fonts/dejavu");
    imlib_add_path_to_font_path("/usr/share/fonts/truetype/dejavu");
    imlib_add_path_to_font_path("/usr/share/fonts/TTF");
    app.font = imlib_load_font("DejaVuSans/13");
    if (!app.font) app.font = imlib_load_font("fixed/13");
    // Main window
    app.main_win = XCreateSimpleWindow(app.dpy, RootWindow(app.dpy, app.screen),
                                       0, 0, app.win_w, app.win_h, 0, 0, 0);
    XStoreName(app.dpy, app.main_win, "FITS Viewer");
    XSetWMProtocols(app.dpy, app.main_win, &app.wm_delete, 1);
    XSelectInput(app.dpy, app.main_win,
                 ExposureMask | StructureNotifyMask | KeyPressMask |
                     ButtonPressMask | ButtonReleaseMask | PointerMotionMask);
    // Modal/borderless overlay windows
    XSetWindowAttributes mattr = { .override_redirect = True, .save_under = True };
    app.zoom_win = XCreateWindow(app.dpy, RootWindow(app.dpy, app.screen),
                                 app.zoom_off_x, app.zoom_off_y, ZOOM_WIN_SIZE, ZOOM_WIN_SIZE,
                                 0, CopyFromParent, InputOutput, CopyFromParent,
                                 CWOverrideRedirect | CWSaveUnder, &mattr);
    XSelectInput(app.dpy, app.zoom_win,
                 ExposureMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask | KeyPressMask);
    app.cuts_win = XCreateWindow(app.dpy, RootWindow(app.dpy, app.screen),
                                 app.cuts_off_x, app.cuts_off_y, app.cuts_w, app.cuts_h,
                                 0, CopyFromParent, InputOutput, CopyFromParent,
                                 CWOverrideRedirect | CWSaveUnder, &mattr);
    XSelectInput(app.dpy, app.cuts_win,
                 ExposureMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask | KeyPressMask);
    // Slice window
    app.slice_win = XCreateSimpleWindow(app.dpy, RootWindow(app.dpy, app.screen),
                                        100, 100, SLICE_WIN_W, SLICE_WIN_H, 0, 0, 0);
    XStoreName(app.dpy, app.slice_win, "FITS Slice");
    XSetWMProtocols(app.dpy, app.slice_win, &app.wm_delete, 1);
    XSelectInput(app.dpy, app.slice_win, ExposureMask | KeyPressMask);
    // Popup menu
    app.menu.width = 260;
    app.menu.item_h = 26;
    app.menu.win
        = XCreateWindow(app.dpy, RootWindow(app.dpy, app.screen),
                        0, 0, app.menu.width, MENU_COUNT * app.menu.item_h,
                        0, CopyFromParent, InputOutput, CopyFromParent,
                        CWOverrideRedirect | CWSaveUnder, &mattr);
    XSelectInput(app.dpy, app.menu.win
                 ,
                 ExposureMask | PointerMotionMask | ButtonPressMask | ButtonReleaseMask);
    char init_path[PATH_MAX];
    snprintf(init_path, sizeof(init_path), "%s/%s",
             app.flist.dir, app.flist.files[app.flist.current]);
    if (!load_fits_file(&app, init_path, 1)) {
        return 1;
    }
    XMapWindow(app.dpy, app.main_win);
    int x11_fd = ConnectionNumber(app.dpy);
    int running = 1;
    while (running) {
        while (XPending(app.dpy)) {
            XEvent ev;
            XNextEvent(app.dpy, &ev);
            // 1. Handle popup menu events when active
            if (app.menu.active) {
                if (ev.type == Expose && ev.xany.window == app.menu.win
                    ) {
                    menu_draw(&app);
                } else if (ev.type == MotionNotify) {
                    Window child;
                    int wx, wy;
                    XTranslateCoordinates(app.dpy, RootWindow(app.dpy, app.screen),
                                          app.menu.win
                                          , ev.xmotion.x_root, ev.xmotion.y_root,
                                          &wx, &wy, &child);
                    int nh = -1;
                    if (wx >= 0 && wx < app.menu.width &&
                        wy >= 0 && wy < MENU_COUNT * app.menu.item_h) {
                        nh = wy / app.menu.item_h;
                    }
                    if (nh != app.menu.hovered) {
                        app.menu.hovered = nh;
                        menu_draw(&app);
                    }
                } else if (ev.type == ButtonPress || ev.type == ButtonRelease) {
                    if (ev.type == ButtonRelease && ev.xbutton.button == Button3 && app.menu.hovered == -1)
                        continue;
                    int sel = app.menu.hovered;
                    menu_toggle(&app, 0, 0);
                    if (sel >= 0) execute_action(&app, sel);
                }
                continue;
            }
            // 2. Window close buttons
            if (ev.type == ClientMessage && (Atom)ev.xclient.data.l == app.wm_delete) {
                if (ev.xany.window == app.main_win) running = 0;
                else if (ev.xany.window == app.slice_win) {
                    set_aux_window(&app, app.slice_win, &app.show_slice, 0);
                    render_main(&app);
                }
                continue;
            }
            // 3. Modal Cuts window events
            if (ev.xany.window == app.cuts_win) {
                if (ev.type == Expose && ev.xexpose.count == 0) {
                    render_cuts(&app);
                } else if (ev.type == ButtonPress) {
                    if (ev.xbutton.button == Button3) {
                        menu_toggle(&app, ev.xbutton.x_root, ev.xbutton.y_root);
                    } else if (ev.xbutton.button == Button1) {
                        int x = ev.xbutton.x, y = ev.xbutton.y;
                        int near_r = (x >= app.cuts_w - 14);
                        int near_b = (y >= app.cuts_h - 14);
                        if (near_r && near_b) app.cuts_resizing = 3;
                        else if (near_r) app.cuts_resizing = 1;
                        else if (near_b) app.cuts_resizing = 2;
                        else if (y < 26) app.cuts_resizing = 4;
                        else app.cuts_resizing = 0;
                        if (app.cuts_resizing != 0) {
                            app.cuts_drag_sx = ev.xbutton.x_root;
                            app.cuts_drag_sy = ev.xbutton.y_root;
                            app.cuts_orig_w = app.cuts_w;
                            app.cuts_orig_h = app.cuts_h;
                            app.cuts_orig_ox = app.cuts_off_x;
                            app.cuts_orig_oy = app.cuts_off_y;
                        } else {
                            int pad_l = 16, plot_w = app.cuts_w - 32;
                            if (plot_w < 10) plot_w = 10;
                            double frac = (double)(x - pad_l) / plot_w;
                            if (frac < 0.0) frac = 0.0;
                            if (frac > 1.0) frac = 1.0;
                            double val = app.data_min + frac * (app.data_max - app.data_min);
                            if (app.cuts_click_state == 0) {
                                app.cut_min = val;
                                if (app.cut_min >= app.cut_max) app.cut_max = app.data_max;
                                app.cuts_click_state = 1;
                            } else {
                                if (val > app.cut_min) {
                                    app.cut_max = val;
                                } else {
                                    app.cut_max = app.cut_min;
                                    app.cut_min = val;
                                }
                                app.cuts_click_state = 0;
                            }
                            app.stretch = STRETCH_CUTS;
                            update_lut(&app);
                            render_cuts(&app);
                            render_main(&app);
                            if (app.show_zoom) render_zoom(&app);
                        }
                    }
                } else if (ev.type == MotionNotify && app.cuts_resizing != 0) {
                    int dx = ev.xmotion.x_root - app.cuts_drag_sx;
                    int dy = ev.xmotion.y_root - app.cuts_drag_sy;
                    if (app.cuts_resizing == 1 || app.cuts_resizing == 3) {
                        app.cuts_w = app.cuts_orig_w + dx;
                        if (app.cuts_w < 220) app.cuts_w = 220;
                    }
                    if (app.cuts_resizing == 2 || app.cuts_resizing == 3) {
                        app.cuts_h = app.cuts_orig_h + dy;
                        if (app.cuts_h < 120) app.cuts_h = 120;
                    }
                    if (app.cuts_resizing == 4) {
                        app.cuts_off_x = app.cuts_orig_ox + dx;
                        app.cuts_off_y = app.cuts_orig_oy + dy;
                    }
                    sync_overlay_positions(&app);
                    render_cuts(&app);
                } else if (ev.type == ButtonRelease && ev.xbutton.button == Button1) {
                    app.cuts_resizing = 0;
                } else if (ev.type == KeyPress) {
                    KeySym ks = XLookupKeysym(&ev.xkey, 0);
                    if (ks == XK_c || ks == XK_Escape) execute_action(&app, 0);
                }
                continue;
            }
            // 4. Modal Zoom window events
            if (ev.xany.window == app.zoom_win) {
                if (ev.type == Expose && ev.xexpose.count == 0) {
                    render_zoom(&app);
                } else if (ev.type == ButtonPress) {
                    if (ev.xbutton.button == Button3) {
                        menu_toggle(&app, ev.xbutton.x_root, ev.xbutton.y_root);
                    } else if (ev.xbutton.button == Button1) {
                        app.zoom_dragging = 1;
                        app.zoom_drag_sx = ev.xbutton.x_root;
                        app.zoom_drag_sy = ev.xbutton.y_root;
                        app.zoom_drag_ox = app.zoom_off_x;
                        app.zoom_drag_oy = app.zoom_off_y;
                    }
                } else if (ev.type == MotionNotify && app.zoom_dragging) {
                    app.zoom_off_x = app.zoom_drag_ox + (ev.xmotion.x_root - app.zoom_drag_sx);
                    app.zoom_off_y = app.zoom_drag_oy + (ev.xmotion.y_root - app.zoom_drag_sy);
                    sync_overlay_positions(&app);
                } else if (ev.type == ButtonRelease && ev.xbutton.button == Button1) {
                    app.zoom_dragging = 0;
                } else if (ev.type == KeyPress) {
                    KeySym ks = XLookupKeysym(&ev.xkey, 0);
                    if (ks == XK_z || ks == XK_Escape) execute_action(&app, 7);
                }
                continue;
            }
            // 5. Slice window events
            if (ev.xany.window == app.slice_win) {
                if (ev.type == Expose && ev.xexpose.count == 0) {
                    render_slice(&app);
                } else if (ev.type == KeyPress) {
                    KeySym ks = XLookupKeysym(&ev.xkey, 0);
                    if (ks == XK_s || ks == XK_Escape) execute_action(&app, 6);
                }
                continue;
            }
            // 6. Main window events
            if (ev.xany.window == app.main_win) {
                if (ev.type == ConfigureNotify) {
                    int resized = (ev.xconfigure.width != app.win_w || ev.xconfigure.height != app.win_h);
                    app.win_w = ev.xconfigure.width;
                    app.win_h = ev.xconfigure.height;
                    sync_overlay_positions(&app);
                    if (resized) render_main(&app);
                } else if (ev.type == Expose && ev.xexpose.count == 0) {
                    sync_overlay_positions(&app);
                    render_main(&app);
                } else if (ev.type == MotionNotify) {
                    app.cursor_x = ev.xmotion.x;
                    app.cursor_y = ev.xmotion.y;
                    if (app.panning) {
                        app.pan_x = app.pan_orig_x + (ev.xmotion.x - app.pan_start_x);
                        app.pan_y = app.pan_orig_y + (ev.xmotion.y - app.pan_start_y);
                    } else if (app.slicing && app.show_slice) {
                        app.slice_x1 = (ev.xmotion.x - app.pan_x) / app.scale;
                        app.slice_y1 = app.img_h - (ev.xmotion.y - app.pan_y) / app.scale;
                        app.has_slice = 1;
                        render_slice(&app);
                    }
                    render_main(&app);
                    if (app.show_zoom) render_zoom(&app);
                } else if (ev.type == ButtonPress) {
                    if (ev.xbutton.button == Button3) {
                        menu_toggle(&app, ev.xbutton.x_root, ev.xbutton.y_root);
                    } else if (ev.xbutton.button == Button2) {
                        app.panning = 1;
                        app.pan_start_x = ev.xbutton.x;
                        app.pan_start_y = ev.xbutton.y;
                        app.pan_orig_x = app.pan_x;
                        app.pan_orig_y = app.pan_y;
                    } else if (ev.xbutton.button == Button1 && app.show_slice) {
                        app.slicing = 1;
                        app.slice_x0 = (ev.xbutton.x - app.pan_x) / app.scale;
                        app.slice_y0 = app.img_h - (ev.xbutton.y - app.pan_y) / app.scale;
                        app.slice_x1 = app.slice_x0;
                        app.slice_y1 = app.slice_y0;
                        app.has_slice = 1;
                        render_main(&app);
                        render_slice(&app);
                    } else if ((ev.xbutton.state & ControlMask) &&
                               (ev.xbutton.button == Button4 || ev.xbutton.button == Button5)) {
                        double factor = (ev.xbutton.button == Button4) ? 1.25 : 0.8;
                        change_zoom(&app, factor, ev.xbutton.x, ev.xbutton.y);
                    }
                } else if (ev.type == ButtonRelease) {
                    if (ev.xbutton.button == Button2) app.panning = 0;
                    if (ev.xbutton.button == Button1) app.slicing = 0;
                } else if (ev.type == KeyPress) {
                    KeySym ks = XLookupKeysym(&ev.xkey, 0);
                    int ctrl = (ev.xkey.state & ControlMask) != 0;
                    if (ks == XK_Escape || ks == XK_q) {
                        running = 0;
                    } else if (ks == XK_Home) {
                        goto_file_index(&app, 0);
                    } else if (ks == XK_End) {
                        goto_file_index(&app, app.flist.count - 1);
                    } else if (ks == XK_Page_Up || ks == XK_Prior) {
                        switch_file(&app, -1);
                    } else if (ks == XK_Page_Down || ks == XK_Next) {
                        switch_file(&app, 1);
                    } else if (ctrl && (ks == XK_plus || ks == XK_equal || ks == XK_KP_Add)) {
                        change_zoom(&app, 1.25, app.win_w / 2, app.win_h / 2);
                    } else if (ctrl && (ks == XK_minus || ks == XK_KP_Subtract)) {
                        change_zoom(&app, 0.8, app.win_w / 2, app.win_h / 2);
                    } else if (ks == XK_c) {
                        execute_action(&app, 0);
                    } else if (ks == XK_e) {
                        execute_action(&app, 1);
                    } else if (ks == XK_g) {
                        execute_action(&app, 2);
                    } else if (ks == XK_i) {
                        execute_action(&app, 3);
                    } else if (ks == XK_j) {
                        execute_action(&app, 4);
                    } else if (ks == XK_n) {
                        execute_action(&app, 5);
                    } else if (ks == XK_s) {
                        execute_action(&app, 6);
                    } else if (ks == XK_z) {
                        execute_action(&app, 7);
                    }
                }
            }
        }
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(x11_fd, &fds);
        int max_fd = x11_fd;
        if (app.inotify_fd >= 0) {
            FD_SET(app.inotify_fd, &fds);
            if (app.inotify_fd > max_fd) max_fd = app.inotify_fd;
        }
        if (select(max_fd + 1, &fds, NULL, NULL, NULL) > 0) {
            if (app.inotify_fd >= 0 && FD_ISSET(app.inotify_fd, &fds)) {
                handle_inotify(&app);
            }
        }
    }
    free_wcs_state(&app.wcs_state);
    free(app.raw);
    for (int i = 0; i < app.flist.count; i++) free(app.flist.files[i]);
    free(app.flist.files);
    if (app.inotify_fd >= 0) close(app.inotify_fd);
    XCloseDisplay(app.dpy);
    return 0;
}
