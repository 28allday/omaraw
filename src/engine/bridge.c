#include "bridge.h"
#include "working_cache.h"
#include "../imagematchmath.h"
#include "../creativeprofiledata.h"
#include "dng_gain.h"
#include "../colourbridge.h"
#include "../texturebridge.h"
#include "../metadataexport.h"
#include "../offlinebridge.h"
#include "common/exif.h"

#include "common/darktable.h"
#include "develop/pixelpipe_cache.h"
#include "common/film.h"
#include "common/image.h"
#include "common/image_cache.h"
#include "common/introspection.h"
#include "common/history.h"
#include "common/database.h"
#include "common/mipmap_cache.h"
#include "common/iop_order.h"
#include "common/ras2vect.h"
#include <sqlite3.h>
#include "common/colorspaces.h"
#include "control/conf.h"
#include "develop/develop.h"
#include "develop/imageop.h"
#include "develop/blend.h"
#include "develop/masks.h"
#include "develop/pixelpipe_hb.h"
#include "develop/tiling.h"
#include "imageio/imageio_common.h"
#include "imageio/imageio_module.h"

#include <glib.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <dlfcn.h>
#include "../chainbridge.h"

static gboolean g_inited = FALSE;
static void (*g_set_export_xmp)(const char *) = NULL;
static dt_develop_t g_dev;
static int g_dev_imgid = -1;
static void cleanup_comparisons(void);
static void clear_comparison_preview(int imgid);
static char g_error[512];
static char *g_argv_store[32];
static GMutex g_preview_mutex;
static dt_dev_pixelpipe_t *g_preview_pipe = NULL;
static int (*g_preview_cancelled)(void *) = NULL;
static void *g_preview_request = NULL;
static void clear_preview_cache(void);
static gboolean g_reduced_previews = FALSE;
// darktable's export default: downsample right after demosaic so the rest of
// the pipe runs at output size, as the fitted preview and the reference
// renderer already do. Full resolution processes everything at source size.
static gboolean g_export_full_resolution = FALSE;
static gboolean g_export_overwrite = FALSE;
// Set by the patched engine's approximate-demosaic hook, when present.
static void (*g_set_approx_demosaic)(gboolean) = NULL;
// Set by the patched engine's colour-chain hook, when present.
static void (*g_set_chain)(oma_chain_stage_fn) = NULL;
// Set by oma_engine_begin_edit: the next step recorded is a step of its own
// (see oma_add_history_item); the engine function that forces one, if any.
static gboolean g_new_step = FALSE;
static void (*g_add_new_step)(dt_develop_t *, dt_iop_module_t *, gboolean) = NULL;
static gboolean g_chain_enabled = FALSE;
static void clear_overviews(int imgid);
// Decoded full images, bounded by bytes rather than the engine's entry count
// (see "decoded sources" below).
static GQueue g_sources = G_QUEUE_INIT;
static size_t g_source_budget = 0;
static void trim_sources(int keep_imgid);
static void note_source(int imgid);
static size_t resident_source_bytes(int imgid);
static char *preview_source_key(int imgid);
static GHashTable *g_source_versions = NULL;
static int texture_preview(const float *, float *, int, int, float, float, double);
static int source_available(int imgid);
static int render_preview(int, int, int, int, int, float **, int *, int *);
static int smart_loader(dt_image_t *, dt_mipmap_buffer_t *, const char *);
static int geometry_param_set(int imgid, const char *field, float value);
static void cleanup_lens_cache(void);

static void set_error(const char *fmt, const char *a) {
    snprintf(g_error, sizeof g_error, fmt, a ? a : "");
}

const char *oma_engine_error(void) { return g_error; }
const char *oma_engine_version(void) { return darktable_package_version; }
void oma_engine_free(void *p) { free(p); }

// Internal pixelpipes use the native profile at full runtime precision. All
// outward-facing floats use the same serialized linear profile as Qt. Reading
// these colourants directly avoids mislabelling through ICC rounding first.
static int interchange_image(float *pixels, int w, int h) {
    const dt_colorspaces_color_profile_t *profile =
        dt_colorspaces_get_profile(DT_COLORSPACE_LIN_REC709, "", DT_PROFILE_DIRECTION_OUT);
    if (!profile || !profile->profile) { set_error("missing native Rec.709 profile", NULL); return -1; }
    const cmsCIEXYZ *r = cmsReadTag(profile->profile, cmsSigRedColorantTag);
    const cmsCIEXYZ *g = cmsReadTag(profile->profile, cmsSigGreenColorantTag);
    const cmsCIEXYZ *b = cmsReadTag(profile->profile, cmsSigBlueColorantTag);
    if (!r || !g || !b) { set_error("missing native Rec.709 matrix", NULL); return -1; }
    const double matrix[] = {r->X,g->X,b->X, r->Y,g->Y,b->Y, r->Z,g->Z,b->Z};
    return oma_colour_interchange(pixels, w, h, matrix, g_error, sizeof g_error);
}

// The engine's rasterfile module looks for OmaRAW's managed masks where the
// service says (an engine without the hook uses its own library's folder).
static void set_masks_dir_for(const char *library) {
    void (*set_masks)(const char *) = dlsym(RTLD_DEFAULT, "dt_omaraw_set_masks_dir");
    gchar *dir = g_path_get_dirname(library);
    gchar *masks = g_build_filename(dir, "masks", NULL);
    if(set_masks) set_masks(masks);
    gchar *repairs=g_build_filename(dir,"repairs",NULL);
    dt_conf_set_string("plugins/darkroom/omarawrepair/directory",repairs);
    g_free(repairs);
    g_free(masks); g_free(dir);
}

// darktable answers a damaged database with a GTK dialog, which has no display
// here and takes the whole app down. Opened for writing so that an edit cut
// short last time is rolled back first.
// Returns what is wrong, or NULL.
static const char *database_problem(const char *path) {
    if (!g_file_test(path, G_FILE_TEST_EXISTS)) return NULL;
    sqlite3 *db = NULL; sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE, NULL);
    const char *problem = NULL;
    if (rc == SQLITE_OK) {
        sqlite3_busy_timeout(db, 2000);
        rc = sqlite3_prepare_v2(db, "PRAGMA quick_check(1)", -1, &stmt, NULL);
        if (rc == SQLITE_OK) rc = sqlite3_step(stmt);
    }
    if (((rc & 0xff) == SQLITE_ROW && g_strcmp0((const char *)sqlite3_column_text(stmt, 0), "ok"))
        || (rc & 0xff) == SQLITE_CORRUPT || (rc & 0xff) == SQLITE_NOTADB)
        problem = "The Develop edits database is damaged. Restore a catalog backup: %s";
    else if ((rc & 0xff) == SQLITE_BUSY || (rc & 0xff) == SQLITE_LOCKED)
        problem = "Another program is using the Develop edits database. Close it and start OmaRAW again: %s";
    sqlite3_finalize(stmt); sqlite3_close(db);
    return problem;
}

int oma_engine_init(const char *prefix, const char *configdir, const char *cachedir, const char *library) {
    if (g_inited) {
#ifdef _OPENMP
        // OpenMP's team size belongs to the calling thread. A replacement
        // engine worker must inherit the count chosen by dt_init: per-thread
        // scratch buffers use that count even when this thread has a larger
        // OpenMP default (for example after a profiling --threads override).
        omp_set_num_threads(darktable.num_openmp_threads);
#endif
        // A later service in the same process may own a different library:
        // its offline copies and managed masks live beside that one.
        oma_offline_configure(library);
        set_masks_dir_for(library);
        return 0;
    }
    g_error[0] = 0;
    const char *problem = database_problem(library);
    if (problem) {
        set_error(problem, library);
        return -1;
    }
    dt_omaraw_working_cache_callbacks(oma_working_alloc, oma_working_free, oma_working_prepare);
    char *datadir = g_strdup_printf("%s/share/darktable", prefix);
    char *moduledir = g_strdup_printf("%s/lib/darktable", prefix);
    g_mkdir_with_parents(configdir, 0700);
    g_mkdir_with_parents(cachedir, 0700);
    // Keep owning pointers separate: dt_init compacts/NULLs its argv and
    // retains argv[0] as the process name until engine shutdown.
    const char *args[] = {
        "omaraw",
        "--datadir", datadir,
        "--moduledir", moduledir,
        "--configdir", configdir,
        "--cachedir", cachedir,
        "--library", library,
        // Never write darktable-style sidecars next to the user's files;
        // OmaRAW owns sidecar policy (brief §11).
        "--conf", "write_sidecar_files=never",
        "--conf", "ui_last/import_apply_metadata=false",
        "--conf", "opencl=false",
        "--conf", "resourcelevel=default",
        // The reduced mosaic that serves fitted previews of large sources
        // (see render_preview): darktable's 4096x2560 box covers a fitted
        // view on a 4K display. Needs the preview-demosaic engine patch.
        "--conf", "omaraw_preview_mip=6",
        "--disable-opencl",
        NULL
    };
    int argc = 0;
    while (args[argc]) { g_argv_store[argc] = g_strdup(args[argc]); ++argc; }
    // Process-only profiling override; the engine otherwise chooses its
    // normal thread count. dt_init validates against available processors.
    const char *level = g_getenv("OMARAW_ENGINE_RESOURCES");
    if (level && *level) {
        for (int i = 0; i < argc; ++i)
            if (g_str_has_prefix(g_argv_store[i], "resourcelevel=")) {
                g_free(g_argv_store[i]);
                g_argv_store[i] = g_strdup_printf("resourcelevel=%s", level);
                break;
            }
    }
    const char *threads = g_getenv("OMARAW_ENGINE_THREADS");
    if (threads && *threads) {
        char *end = NULL;
        const gint64 count = g_ascii_strtoll(threads, &end, 10);
        if (end != threads && !*end && count > 0 && count <= 1024) {
            g_argv_store[argc++] = g_strdup("--threads");
            g_argv_store[argc++] = g_strdup(threads);
        }
    }
    g_argv_store[argc] = NULL;
    char *argv[G_N_ELEMENTS(g_argv_store)];
    memcpy(argv, g_argv_store, sizeof argv);
    const int rc = dt_init(argc, argv, FALSE, TRUE, NULL);
    g_free(datadir);
    g_free(moduledir);
    if (rc) {
        for (size_t i = 0; i < G_N_ELEMENTS(g_argv_store); ++i) g_clear_pointer(&g_argv_store[i], g_free);
        set_error("dt_init failed (%s)", "see stderr");
        return -1;
    }
    // darktable keeps its undo journal in memory, so being killed during an
    // edit can leave the database unreadable. On disk, the next start repairs it.
    sqlite3_exec(dt_database_get(darktable.db), "PRAGMA journal_mode = TRUNCATE", NULL, NULL, NULL);
    // Opt-in per-module timings for reproducible Develop profiling.
    if (g_strcmp0(g_getenv("OMARAW_ENGINE_PROFILE"), "1") == 0)
        darktable.unmuted |= DT_DEBUG_PIPE | DT_DEBUG_PERF;
    void (*set_colour)(oma_colour_stage_fn) = dlsym(RTLD_DEFAULT, "dt_omaraw_set_ocio_transform");
    void (*set_texture)(oma_texture_stage_fn) = dlsym(RTLD_DEFAULT, "dt_omaraw_set_texture");
    g_set_export_xmp = dlsym(RTLD_DEFAULT, "dt_omaraw_set_export_xmp");
    // Optional: an engine without it simply renders previews at full quality.
    g_set_approx_demosaic = dlsym(RTLD_DEFAULT, "dt_omaraw_set_approx_demosaic");
    // Optional: an engine without it runs every module natively.
    g_set_chain = dlsym(RTLD_DEFAULT, "dt_omaraw_set_chain");
    // Optional: an engine without it folds an on/off switch into the step before.
    g_add_new_step = dlsym(RTLD_DEFAULT, "dt_omaraw_add_history_item_new");
    void (*set_source)(int (*)(const char *, char *, size_t)) = dlsym(RTLD_DEFAULT, "dt_omaraw_set_source_resolver");
    void (*set_smart)(int (*)(dt_image_t *, dt_mipmap_buffer_t *, const char *)) = dlsym(RTLD_DEFAULT, "dt_omaraw_set_smart_loader");
    if (!set_smart || !set_colour || !set_texture || !g_set_export_xmp || !set_source) {
        dt_cleanup();
        for (size_t i = 0; i < G_N_ELEMENTS(g_argv_store); ++i) g_clear_pointer(&g_argv_store[i], g_free);
        set_error("The engine needs OmaRAW's OCIO patch; rebuild with bin/package", NULL); return -1;
    }
    set_colour(oma_colour_stage);
    set_texture(texture_preview);
    oma_engine_set_chain_enabled(g_strcmp0(g_getenv("OMARAW_CHAIN"), "0") != 0);
    oma_offline_configure(library);
    set_masks_dir_for(library);
    set_source(oma_offline_resolve);
    set_smart(smart_loader);
    // Engine colour boundaries stay on CPU. Shared Vulkan processing owns
    // validated acceleration; do not initialise unused OpenCL/CUDA drivers.
    dt_conf_set_bool("opencl", FALSE);
    darktable.prefer_library_history = TRUE;
    dt_conf_set_string("write_sidecar_files", "never");
    dt_dev_init(&g_dev, FALSE);
    // A ceiling on decoded source held behind the current photo. The engine
    // bounds these by entry count, so sixteen large RAWs would retain far
    // more than sixteen small ones; this bounds them by bytes instead.
    // Deliberately generous: a mixed RAW set measured 951 MiB, so this does
    // not bind on ordinary work, and tighter values cost real time (a 64-MiB
    // ceiling moved first renders from 192 to 268-337 ms). Zero disables it.
    __atomic_store_n(&g_source_budget, (size_t)2048 << 20, __ATOMIC_RELAXED);
    g_reduced_previews = g_strcmp0(g_getenv("OMARAW_REDUCED_PREVIEWS"), "1") == 0;
    g_export_full_resolution = g_strcmp0(g_getenv("OMARAW_EXPORT_FULL_RESOLUTION"), "1") == 0;
    const char *budget = g_getenv("OMARAW_SOURCE_CACHE");
    if (budget && *budget) {
        char *end = NULL;
        const gint64 mib = g_ascii_strtoll(budget, &end, 10);
        if (end != budget && !*end && mib >= 0 && mib <= 65536) __atomic_store_n(&g_source_budget, (size_t)mib << 20, __ATOMIC_RELAXED);
    }
    g_inited = TRUE;
    cleanup_comparisons();
    // LUTs are addressed by absolute path: darktable joins its LUT folder
    // and the field, and GLib collapses "/" + "/abs/file" to the file.
    dt_conf_set_string("plugins/darkroom/lut3d/def_path", "/");
    return 0;
}

void oma_engine_cache_stats(size_t *thumb_bytes, size_t *thumb_quota,
                            int *full_entries, int *full_quota,
                            int *f_entries, int *f_quota) {
    if (thumb_bytes) *thumb_bytes = 0;
    if (thumb_quota) *thumb_quota = 0;
    if (full_entries) *full_entries = 0;
    if (full_quota) *full_quota = 0;
    if (f_entries) *f_entries = 0;
    if (f_quota) *f_quota = 0;
    if (!g_inited || !darktable.mipmap_cache) return;
    const dt_mipmap_cache_t *c = darktable.mipmap_cache;
    // The thumbnail cache counts bytes; the full and reduced-float caches
    // count entries (see dt_mipmap_cache_print).
    if (thumb_bytes) *thumb_bytes = c->mip_thumbs.cache.cost;
    if (thumb_quota) *thumb_quota = c->mip_thumbs.cache.cost_quota;
    if (full_entries) *full_entries = (int)c->mip_full.cache.cost;
    if (full_quota) *full_quota = (int)c->mip_full.cache.cost_quota;
    if (f_entries) *f_entries = (int)c->mip_f.cache.cost;
    if (f_quota) *f_quota = (int)c->mip_f.cache.cost_quota;
}

void oma_engine_set_reduced_previews(int reduced) {
    const gboolean want = reduced ? TRUE : FALSE;
    if (want == g_reduced_previews) return;
    g_reduced_previews = want;
    // The pipes carry the flag, and cached overview pixels were produced
    // under the old setting.
    if (g_inited) { clear_preview_cache(); clear_overviews(-1); }
}
int oma_engine_reduced_previews(void) { return g_reduced_previews ? 1 : 0; }
void oma_engine_set_chain_enabled(int enabled) {
    g_chain_enabled = enabled && g_set_chain ? TRUE : FALSE;
    if (g_set_chain) g_set_chain(g_chain_enabled ? oma_chain_stage : NULL);
}
int oma_engine_chain_available(void) { return g_set_chain ? 1 : 0; }
int oma_engine_chain_enabled(void) { return g_chain_enabled ? 1 : 0; }
void oma_engine_set_export_full_resolution(int full) { g_export_full_resolution = full ? TRUE : FALSE; }
void oma_engine_set_export_overwrite(int overwrite) { g_export_overwrite = overwrite ? TRUE : FALSE; }
int oma_engine_export_full_resolution(void) { return g_export_full_resolution ? 1 : 0; }

void oma_engine_set_source_ceiling(size_t bytes) { __atomic_store_n(&g_source_budget, bytes, __ATOMIC_RELAXED); }
size_t oma_engine_source_ceiling(void) { return __atomic_load_n(&g_source_budget, __ATOMIC_RELAXED); }

size_t oma_engine_source_bytes(void) {
    if (!g_inited || !darktable.mipmap_cache) return 0;
    size_t total = 0;
    for (GList *link = g_sources.head; link; link = link->next)
        total += resident_source_bytes(GPOINTER_TO_INT(link->data) - 1);
    return total;
}

void oma_engine_cleanup(void) {
    if (!g_inited) return;
    cleanup_comparisons();
    clear_preview_cache();
    clear_overviews(-1);
    g_queue_clear(&g_sources);
    g_clear_pointer(&g_source_versions, g_hash_table_destroy);
    cleanup_lens_cache();
    if (g_dev_imgid >= 0) dt_dev_cleanup(&g_dev);
    g_dev_imgid = -1;
    dt_cleanup();
    for (size_t i = 0; i < G_N_ELEMENTS(g_argv_store); ++i) g_clear_pointer(&g_argv_store[i], g_free);
    g_inited = FALSE;
}

static dt_imgid_t id_for_version(dt_filmid_t fid, const char *filename, int version) {
    sqlite3_stmt *stmt = NULL;
    dt_imgid_t id = NO_IMGID;
    if (sqlite3_prepare_v2(dt_database_get(darktable.db),
                           "SELECT id FROM main.images WHERE film_id = ?1 AND filename = ?2 AND version = ?3",
                           -1, &stmt, NULL) != SQLITE_OK) return NO_IMGID;
    sqlite3_bind_int(stmt, 1, fid);
    sqlite3_bind_text(stmt, 2, filename, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 3, version);
    if (sqlite3_step(stmt) == SQLITE_ROW) id = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return id;
}

// The engine's id for a version it already knows, or -1: nothing is
// imported, so asking about a photo never edited costs nothing.
int oma_engine_known_version(const char *path, int version) {
    if (!g_inited) { set_error("engine not initialised", NULL); return -1; }
    gchar *dir = g_path_get_dirname(path), *base = g_path_get_basename(path);
    sqlite3_stmt *stmt = NULL;
    int id = -1;
    if (sqlite3_prepare_v2(dt_database_get(darktable.db),
                           "SELECT i.id FROM main.images i JOIN main.film_rolls f ON f.id = i.film_id"
                           " WHERE f.folder = ?1 AND i.filename = ?2 AND i.version = ?3",
                           -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, dir, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, base, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 3, version);
        if (sqlite3_step(stmt) == SQLITE_ROW) id = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
    }
    g_free(dir); g_free(base);
    return id;
}

int oma_engine_open_version(const char *path, int version) {
    if (!g_inited) { set_error("engine not initialised", NULL); return -1; }
    char resolved[PATH_MAX];
    if (!g_file_test(path, G_FILE_TEST_IS_REGULAR) && !oma_offline_resolve(path, resolved, sizeof resolved)) {
        set_error("original unavailable; no verified offline working copy: %s", path); return -1;
    }
    gchar *dir = g_path_get_dirname(path);
    dt_film_t film;
    const dt_filmid_t fid = dt_film_new(&film, dir);
    g_free(dir);
    if (!dt_is_valid_filmid(fid)) { set_error("cannot open folder of %s", path); return -1; }
    // Look up the existing image before import: its original drive may be
    // disconnected. The resolver preserves its identity, history and masks.
    gchar *base = g_path_get_basename(path);
    const dt_imgid_t known = id_for_version(fid, base, version);
    if (dt_is_valid_imgid(known)) { g_free(base); return (int)known; }
    // dt_image_import returns whichever version it finds first.
    const dt_imgid_t any = dt_image_import(fid, path, TRUE, FALSE);
    if (!dt_is_valid_imgid(any)) { g_free(base); set_error("cannot import %s", path); return -1; }
    const dt_imgid_t id = id_for_version(fid, base, version);
    g_free(base);
    if (!dt_is_valid_imgid(id)) {
        if (version == 0) return (int)any; // legacy library without a version 0 row
        set_error("no such version of %s", path);
        return -1;
    }
    return (int)id;
}

int oma_engine_open(const char *path) { return oma_engine_open_version(path, 0); }

static int source_available(int imgid) {
    char path[PATH_MAX] = {0}; gboolean cached = TRUE;
    dt_image_full_path(imgid, path, sizeof path, &cached);
    if (!g_file_test(path, G_FILE_TEST_IS_REGULAR)) {
        set_error("original unavailable; no verified offline working copy: %s", path);
        return -1;
    }
    if (!g_source_versions) g_source_versions = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    char *key = preview_source_key(imgid);
    const char *previous = g_hash_table_lookup(g_source_versions, GINT_TO_POINTER(imgid));
    if (!g_strcmp0(previous, key)) { g_free(key); return 0; }
    // Full decoded buffers are keyed by image id, not file identity. Evict
    // them explicitly: dt_mipmap_cache_remove only removes LDR thumbnails.
    // First use is also invalidated in case import or an earlier context
    // decoded the image before its identity was recorded here.
    clear_preview_cache();
    clear_overviews(imgid);
    if (g_dev_imgid == imgid) {
        dt_dev_cleanup(&g_dev); dt_dev_init(&g_dev, FALSE); g_dev_imgid = -1;
    }
    dt_mipmap_cache_remove(imgid);
    dt_mipmap_cache_evict_at_size(imgid, DT_MIPMAP_F);
    dt_mipmap_cache_evict_at_size(imgid, DT_MIPMAP_FULL);
    // Keep source tracking bounded independently of catalogue size. A
    // forgotten identity takes the conservative first-use path next time.
    if (g_hash_table_size(g_source_versions) >= 512) g_hash_table_remove_all(g_source_versions);
    g_hash_table_replace(g_source_versions, GINT_TO_POINTER(imgid), key);
    return 0;
}

int oma_engine_image_version(int imgid) {
    if (!g_inited) return -1;
    const dt_image_t *img = dt_image_cache_get(imgid, 'r');
    if (!img) return -1;
    const int v = img->version;
    dt_image_cache_read_release(img);
    return v;
}

#include "smartpreview.inc"

// ── decoded sources ─────────────────────────────────────────────────────
// The engine holds decoded full images in a cache bounded by ENTRY COUNT —
// twice its worker threads, rounded up, so sixteen here — and not by bytes.
// A mixed set of large RAWs therefore retains gigabytes: thirteen resident
// images accounted for most of a 4 GiB resting footprint. Track what has
// been loaded and drop the least recently used beyond a byte budget.
//
// Sizes come from the engine itself through a non-blocking peek, so nothing
// is estimated. Eviction needs the entry's write lock and spins until it
// gets it, so it runs only between jobs, never on the image being rendered.
static size_t resident_source_bytes(int imgid) {
    if (!darktable.mipmap_cache) return 0;
    size_t bytes = 0;
    const dt_mipmap_size_t sizes[] = {DT_MIPMAP_FULL, DT_MIPMAP_F};
    for (size_t i = 0; i < G_N_ELEMENTS(sizes); ++i) {
        dt_mipmap_buffer_t buf = {0};
        dt_mipmap_cache_get(&buf, imgid, sizes[i], DT_MIPMAP_TESTLOCK, 'r');
        if (buf.cache_entry) {
            bytes += buf.cache_entry->data_size;
            dt_mipmap_cache_release(&buf);
        }
    }
    return bytes;
}

static void note_source(int imgid) {
    if (imgid < 0) return;
    gpointer tag = GINT_TO_POINTER(imgid + 1);
    g_queue_remove(&g_sources, tag);
    g_queue_push_tail(&g_sources, tag);
    while (g_queue_get_length(&g_sources) > 256) g_queue_pop_head(&g_sources);   // long gone by now
}

// Keep the most recently used decoded images that fit the budget and drop
// the rest. The current image is always kept, even when it alone is larger
// than the budget: a photo must be openable whatever its size.
static void trim_sources(int keep_imgid) {
    const size_t budget = __atomic_load_n(&g_source_budget, __ATOMIC_RELAXED);
    if (!budget || !darktable.mipmap_cache) return;
    size_t kept = 0;
    for (GList *link = g_sources.tail, *previous; link; link = previous) {
        previous = link->prev;
        const int imgid = GPOINTER_TO_INT(link->data) - 1;
        const size_t bytes = resident_source_bytes(imgid);
        // Nothing to count: evicted, or momentarily locked by a reader. The
        // entry stays listed so a locked source is counted next time rather
        // than dropping out of the budget for good; the list itself is
        // bounded below.
        if (!bytes) continue;
        if (imgid == keep_imgid || kept + bytes <= budget) {
            kept += bytes;
            continue;
        }
        // Only the decoded source goes; history, thumbnails and this
        // process's own overview cache are untouched, so revisiting the
        // photo costs a decode and nothing else.
        dt_mipmap_cache_evict_at_size(imgid, DT_MIPMAP_FULL);
        dt_mipmap_cache_evict_at_size(imgid, DT_MIPMAP_F);
        g_queue_delete_link(&g_sources, link);
    }
}

// A new step after an Undo replaces what was undone. The engine keeps one
// kind of step from above the end and makes it active again: that of an
// always-on module with no earlier step, which History must hold (drop it and
// the engine inserts it again on the next load, moving the end). Kept as it
// was, it brought an undone change back with the next, unrelated edit. So it
// stays, once, at the module's defaults; everything else above goes.
static void drop_redo_tail(dt_develop_t *dev) {
    GList *l = g_list_nth(dev->history, dev->history_end);
    GHashTable *kept = g_hash_table_new(g_direct_hash, g_direct_equal);
    while (l) {
        GList *next = l->next;
        dt_dev_history_item_t *h = l->data;
        dt_iop_module_t *m = h->module;
        gboolean earlier = FALSE;
        int i = 0;
        for (GList *p = dev->history; p && i < dev->history_end; p = p->next, ++i)
            if (((dt_dev_history_item_t *)p->data)->module->so == m->so) { earlier = TRUE; break; }
        if ((m->hide_enable_button || m->default_enabled) && !earlier && !g_hash_table_contains(kept, m->so)) {
            g_hash_table_add(kept, m->so);
            if (h->params && m->default_params) memcpy(h->params, m->default_params, m->params_size);
            if (h->blend_params && m->default_blendop_params) memcpy(h->blend_params, m->default_blendop_params, sizeof(dt_develop_blend_params_t));
            h->enabled = m->default_enabled;
        } else {
            dt_dev_free_history_item(h);
            dev->history = g_list_delete_link(dev->history, l);
        }
        l = next;
    }
    g_hash_table_destroy(kept);
}
// A step asked to be its own (g_new_step) is forced to be one: the engine's
// own merge compares parameters only, so switching a module on or off right
// after a step on that module folded into it. An older engine without the
// OmaRAW addition keeps that behaviour.
// True when the module already stands exactly as its last active step (or,
// with none, its defaults) left it: recording would add a step Undo takes
// back with nothing to see, as a reset pressed on something already reset.
static gboolean unchanged_step(dt_develop_t *dev, dt_iop_module_t *m, const gboolean enable) {
    const gboolean on = enable ? TRUE : m->enabled;
    const dt_dev_history_item_t *last = NULL;
    int i = 0;
    for (GList *l = dev->history; l && i < dev->history_end; l = l->next, ++i) {
        const dt_dev_history_item_t *h = l->data;
        if (h->module == m) last = h;
    }
    const void *params = last ? (const void *)last->params : (const void *)m->default_params;
    const gboolean was_on = last ? last->enabled : m->default_enabled;
    if (!params || was_on != on || memcmp(params, m->params, m->params_size)) return FALSE;
    if (m->blend_params) {
        const void *blend = last ? (const void *)last->blend_params : (const void *)m->default_blendop_params;
        if (!blend || memcmp(blend, m->blend_params, sizeof(dt_develop_blend_params_t))) return FALSE;
    }
    return TRUE;
}

static void oma_add_history_item(dt_develop_t *dev, dt_iop_module_t *m, const gboolean enable, const gboolean no_image) {
    if (unchanged_step(dev, m, enable)) return;
    drop_redo_tail(dev);
    if (g_new_step && g_add_new_step) { g_new_step = FALSE; g_add_new_step(dev, m, enable); return; }
    g_new_step = FALSE;
    dt_dev_add_history_item_ext(dev, m, enable, no_image);
}
static void oma_add_masks_history_item(dt_develop_t *dev, dt_iop_module_t *m, const gboolean enable, const gboolean no_image) {
    drop_redo_tail(dev);
    dt_dev_add_masks_history_item_ext(dev, m, enable, no_image);
}

// Load (or keep) the develop context for imgid.
static int load(int imgid) {
    if (!g_inited) { set_error("engine not initialised", NULL); return -1; }
    if (source_available(imgid)) return -1;
    if (g_dev_imgid == imgid) return 0;
    if (g_dev_imgid >= 0) { dt_dev_cleanup(&g_dev); dt_dev_init(&g_dev, FALSE); }
    trim_sources(imgid); // make room before this photo is decoded
    dt_dev_load_image(&g_dev, imgid);
    // Reading history fills dev->history; applying it to the module
    // instances (params + enabled) is a separate step the darkroom does.
    dt_dev_pop_history_items_ext(&g_dev, g_dev.history_end);
    g_dev_imgid = imgid;
    note_source(imgid);
    return 0;
}

// Re-read history from the database so the develop context matches what
// the export path (which loads its own) will see.
static void reload(void) {
    const int id = g_dev_imgid;
    if (id < 0) return;
    dt_dev_cleanup(&g_dev);
    dt_dev_init(&g_dev, FALSE);
    dt_dev_load_image(&g_dev, id);
    dt_dev_pop_history_items_ext(&g_dev, g_dev.history_end);
}

// The edit as darktable writes it into a sidecar (history, masks, module
// order), from what is stored, the open photo's latest edit included.
char *oma_engine_edit_xmp(int imgid) {
    if (!g_inited) { set_error("engine not initialised", NULL); return NULL; }
    if (g_dev_imgid == imgid) dt_dev_write_history(&g_dev);
    char *xmp = dt_exif_xmp_read_string(imgid);
    if (!xmp) set_error("the edit could not be read", NULL);
    return xmp;
}

// Replaces the photo's history with the one in an XMP file's darktable
// section: exactly the edit that was written there.
int oma_engine_apply_edit_xmp(int imgid, const char *xmp_path) {
    if (!g_inited) { set_error("engine not initialised", NULL); return -1; }
    dt_image_t *img = dt_image_cache_get(imgid, 'w');
    if (!img) { set_error("no such image in the engine", NULL); return -1; }
    const gboolean failed = dt_exif_xmp_read(img, xmp_path, TRUE);
    dt_image_cache_write_release(img, DT_IMAGE_CACHE_RELAXED);
    if (failed) { set_error("the sidecar's edit could not be read: %s", xmp_path); return -1; }
    if (g_dev_imgid == imgid) reload();
    return 0;
}

static int preset_schema(void);
static int copy_comparison_rows(const char *, const char *, int, int);
static int copy_import_baseline(int source, int target);

int oma_engine_duplicate(int imgid, int *version) {
    if (!g_inited) { set_error("engine not initialised", NULL); return -1; }
    // Flush the loaded develop so the copy sees the latest history.
    if (g_dev_imgid == imgid) dt_dev_write_history(&g_dev);
    const dt_imgid_t newid = dt_image_duplicate(imgid);
    if (!dt_is_valid_imgid(newid)) { set_error("duplicate failed", NULL); return -1; }
    // The row is copied, the history is not: paste it whole (modules,
    // order, masks) so the variant starts where the source is now.
    dt_history_copy_and_paste_on_image(imgid, newid, FALSE, NULL, TRUE, TRUE, TRUE);
    if (copy_import_baseline(imgid, newid) || preset_schema()
        || copy_comparison_rows("omaraw_preset_state", "imgid", imgid, newid)) {
        dt_image_remove(newid); set_error("could not copy the import baseline", NULL); return -1;
    }
    if (version) *version = oma_engine_image_version(newid);
    return (int)newid;
}

static int set_version(int imgid, int version) {
    // The image cache's write-back does not carry `version`: write the row
    // ourselves, then keep the cached struct in step.
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(dt_database_get(darktable.db), "UPDATE main.images SET version = ?1 WHERE id = ?2", -1, &stmt, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_int(stmt, 1, version);
    sqlite3_bind_int(stmt, 2, imgid);
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) return -1;
    dt_image_t *img = dt_image_cache_get(imgid, 'w');
    if (img) { img->version = version; dt_image_cache_write_release(img, DT_IMAGE_CACHE_RELAXED); }
    return 0;
}

int oma_engine_swap_versions(int a, int b) {
    if (!g_inited) { set_error("engine not initialised", NULL); return -1; }
    const int va = oma_engine_image_version(a), vb = oma_engine_image_version(b);
    if (va < 0 || vb < 0) { set_error("no such image", NULL); return -1; }
    sqlite3 *db = dt_database_get(darktable.db);
    if (sqlite3_exec(db, "SAVEPOINT omaraw_swap_versions", NULL, NULL, NULL) != SQLITE_OK) {
        set_error("could not swap versions", NULL); return -1;
    }
    // Two steps through a spare number: (film_id, filename, version) must stay unique.
    if (set_version(a, -1) || set_version(b, va) || set_version(a, vb)
        || sqlite3_exec(db, "RELEASE omaraw_swap_versions", NULL, NULL, NULL) != SQLITE_OK) {
        sqlite3_exec(db, "ROLLBACK TO omaraw_swap_versions; RELEASE omaraw_swap_versions", NULL, NULL, NULL);
        dt_image_t *ia = dt_image_cache_get(a, 'w');
        if (ia) { ia->version = va; dt_image_cache_write_release(ia, DT_IMAGE_CACHE_RELAXED); }
        dt_image_t *ib = dt_image_cache_get(b, 'w');
        if (ib) { ib->version = vb; dt_image_cache_write_release(ib, DT_IMAGE_CACHE_RELAXED); }
        set_error("could not swap versions", NULL); return -1;
    }
    return 0;
}

int oma_engine_remove(int imgid) {
    if (!g_inited) { set_error("engine not initialised", NULL); return -1; }
    clear_overviews(imgid);
    if (g_dev_imgid == imgid) { dt_dev_cleanup(&g_dev); dt_dev_init(&g_dev, FALSE); g_dev_imgid = -1; }
    dt_image_remove(imgid);
    return 0;
}

// Copy the pinned engine's complete rows, including camera metadata and
// module blobs. A savepoint journals the disposable image atomically; no
// live image, grouping, history cursor or max_version is written here.
static int copy_comparison_rows(const char *table, const char *owner, int source, int target) {
    sqlite3 *db = dt_database_get(darktable.db);
    char *sql = sqlite3_mprintf("PRAGMA main.table_info(\"%w\")", table);
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    sqlite3_free(sql);
    if (rc != SQLITE_OK) return -1;
    GString *columns = g_string_new(NULL), *values = g_string_new(NULL);
    const gboolean image = !strcmp(table, "images");
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *column = (const char *)sqlite3_column_text(stmt, 1);
        if (image && !strcmp(column, owner)) continue;
        char *quoted = sqlite3_mprintf("\"%w\"", column);
        if (columns->len) { g_string_append_c(columns, ','); g_string_append_c(values, ','); }
        g_string_append(columns, quoted);
        if (!strcmp(column, owner)) g_string_append(values, "?2");
        else if (image && !strcmp(column, "version")) g_string_append(values, "-2");
        else if (image && !strcmp(column, "group_id")) g_string_append(values, "NULL");
        else if (image && !strcmp(column, "flags")) g_string_append_printf(values, "flags & ~%d", DT_IMAGE_LOCAL_COPY);
        else g_string_append(values, quoted);
        sqlite3_free(quoted);
    }
    sqlite3_finalize(stmt);
    sql = sqlite3_mprintf("INSERT INTO main.\"%w\" (%s) SELECT %s FROM main.\"%w\" WHERE \"%w\"=?1",
                         table, columns->str, values->str, table, owner);
    g_string_free(columns, TRUE); g_string_free(values, TRUE);
    rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL); sqlite3_free(sql);
    if (rc == SQLITE_OK) {
        sqlite3_bind_int(stmt, 1, source);
        if (!image) sqlite3_bind_int(stmt, 2, target);
        rc = sqlite3_step(stmt);
    }
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE ? 0 : -1;
}
static int copy_import_baseline(int source, int target) {
    sqlite3_stmt *stmt = NULL;
    sqlite3 *db = dt_database_get(darktable.db);
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM main.sqlite_master WHERE type='table' AND name='omaraw_import_baselines'",
                         -1, &stmt, NULL) != SQLITE_OK) return -1;
    const gboolean exists = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);
    if (!exists) return 0;
    return copy_comparison_rows("omaraw_import_baselines", "imgid", source, target)
        || copy_comparison_rows("omaraw_import_history", "imgid", source, target) ? -1 : 0;
}

int oma_engine_comparison_create(int imgid) {
    if (!g_inited || source_available(imgid)) return -1;
    sqlite3 *db = dt_database_get(darktable.db);
    if (sqlite3_exec(db, "CREATE TABLE IF NOT EXISTS main.omaraw_comparison_images"
                         " (imgid INTEGER PRIMARY KEY REFERENCES images(id) ON DELETE CASCADE)", NULL, NULL, NULL) != SQLITE_OK
        || sqlite3_exec(db, "SAVEPOINT omaraw_comparison", NULL, NULL, NULL) != SQLITE_OK) return -1;
    int id = -1;
    if (copy_comparison_rows("images", "id", imgid, 0) || sqlite3_changes(db) != 1) goto failed;
    id = (int)sqlite3_last_insert_rowid(db);
    char *sql = sqlite3_mprintf("INSERT INTO main.omaraw_comparison_images VALUES(%d);"
                               "UPDATE main.images SET group_id=id WHERE id=%d", id, id);
    const int rc = sqlite3_exec(db, sql, NULL, NULL, NULL); sqlite3_free(sql);
    if (rc != SQLITE_OK) goto failed;
    for (const char **table = (const char *[]){"history", "masks_history", "module_order", "history_hash", NULL}; *table; ++table)
        if (copy_comparison_rows(*table, "imgid", imgid, id)) goto failed;
    if (sqlite3_exec(db, "RELEASE omaraw_comparison", NULL, NULL, NULL) == SQLITE_OK) return id;
failed:
    set_error("could not prepare saved comparison: %s", sqlite3_errmsg(db));
    sqlite3_exec(db, "ROLLBACK TO omaraw_comparison; RELEASE omaraw_comparison", NULL, NULL, NULL);
    return -1;
}
void oma_engine_comparison_remove(int imgid) {
    if (!g_inited || imgid < 0) return;
    sqlite3_stmt *stmt = NULL;
    sqlite3 *db = dt_database_get(darktable.db);
    if (sqlite3_prepare_v2(db, "SELECT imgid FROM main.omaraw_comparison_images WHERE imgid=?1", -1, &stmt, NULL) != SQLITE_OK) return;
    sqlite3_bind_int(stmt, 1, imgid);
    const gboolean owned = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);
    if (!owned) return;
    clear_comparison_preview(imgid);
    // module_order has no foreign key in the pinned engine schema. Remove
    // it before the image so an interrupted cleanup remains journalled.
    if (sqlite3_prepare_v2(db, "DELETE FROM main.module_order WHERE imgid=?1", -1, &stmt, NULL) != SQLITE_OK) return;
    sqlite3_bind_int(stmt, 1, imgid);
    const int removed = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (removed != SQLITE_DONE) return;
    oma_engine_remove(imgid);
    dt_mipmap_cache_evict_at_size(imgid, DT_MIPMAP_FULL);
    dt_mipmap_cache_evict_at_size(imgid, DT_MIPMAP_F);
    if (g_source_versions) g_hash_table_remove(g_source_versions, GINT_TO_POINTER(imgid));
    g_queue_remove(&g_sources, GINT_TO_POINTER(imgid + 1));
}
static void cleanup_comparisons(void) {
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(dt_database_get(darktable.db), "SELECT imgid FROM main.omaraw_comparison_images", -1, &stmt, NULL) != SQLITE_OK) return;
    GList *ids = NULL;
    while (sqlite3_step(stmt) == SQLITE_ROW) ids = g_list_prepend(ids, GINT_TO_POINTER(sqlite3_column_int(stmt, 0)));
    sqlite3_finalize(stmt);
    for (GList *item = ids; item; item = item->next) oma_engine_comparison_remove(GPOINTER_TO_INT(item->data));
    g_list_free(ids);
}

int oma_engine_relink_folder(const char *old_dir, const char *new_dir) {
    if (!g_inited) { set_error("engine not initialised", NULL); return -1; }
    // Drop the loaded develop: its image may live in the moved roll.
    if (g_dev_imgid >= 0) { dt_dev_cleanup(&g_dev); dt_dev_init(&g_dev, FALSE); g_dev_imgid = -1; }
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(dt_database_get(darktable.db),
                           "UPDATE main.film_rolls SET folder = ?1 || substr(folder, length(?2) + 1)"
                           " WHERE folder = ?2 OR substr(folder, 1, length(?2) + 1) = ?2 || '/'",
                           -1, &stmt, NULL) != SQLITE_OK) { set_error("relink: prepare failed", NULL); return -1; }
    sqlite3_bind_text(stmt, 1, new_dir, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, old_dir, -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) { set_error("relink: update failed", NULL); return -1; }
    // Cached image structs remember nothing about the folder; the mipmap
    // cache keys on image id, so renders stay valid.
    return 0;
}

int oma_engine_move_image(const char *old_path, const char *new_path) {
    if (!g_inited) { set_error("engine not initialised", NULL); return -1; }
    gchar *old_dir = g_path_get_dirname(old_path), *old_base = g_path_get_basename(old_path);
    gchar *new_dir = g_path_get_dirname(new_path), *new_base = g_path_get_basename(new_path);
    int rc = 0;
    const dt_filmid_t old_fid = dt_film_get_id(old_dir);
    if (!dt_is_valid_filmid(old_fid)) goto out;   // never opened here: nothing to carry over
    dt_film_t film;
    const dt_filmid_t new_fid = dt_film_new(&film, new_dir);
    if (!dt_is_valid_filmid(new_fid)) { set_error("cannot make a film roll for %s", new_dir); rc = -1; goto out; }
    // Every version of the file: the row first, then the cached struct.
    {
        GList *ids = NULL;
        sqlite3_stmt *stmt = NULL;
        if (sqlite3_prepare_v2(dt_database_get(darktable.db), "SELECT id FROM main.images WHERE film_id = ?1 AND filename = ?2", -1, &stmt, NULL) != SQLITE_OK) { set_error("move: prepare failed", NULL); rc = -1; goto out; }
        sqlite3_bind_int(stmt, 1, old_fid);
        sqlite3_bind_text(stmt, 2, old_base, -1, SQLITE_TRANSIENT);
        while (sqlite3_step(stmt) == SQLITE_ROW) ids = g_list_prepend(ids, GINT_TO_POINTER(sqlite3_column_int(stmt, 0)));
        sqlite3_finalize(stmt);
        sqlite3 *db = dt_database_get(darktable.db);
        if (sqlite3_exec(db, "SAVEPOINT omaraw_move_image", NULL, NULL, NULL) != SQLITE_OK) { rc = -1; }
        for (GList *l = ids; !rc && l; l = g_list_next(l)) {
            const int imgid = GPOINTER_TO_INT(l->data);
            if (g_dev_imgid == imgid) { dt_dev_cleanup(&g_dev); dt_dev_init(&g_dev, FALSE); g_dev_imgid = -1; }
            sqlite3_stmt *up = NULL;
            if (sqlite3_prepare_v2(db, "UPDATE main.images SET film_id = ?1, filename = ?2 WHERE id = ?3", -1, &up, NULL) != SQLITE_OK) { rc = -1; break; }
            sqlite3_bind_int(up, 1, new_fid);
            sqlite3_bind_text(up, 2, new_base, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(up, 3, imgid);
            if (sqlite3_step(up) != SQLITE_DONE) rc = -1;
            sqlite3_finalize(up);
        }
        if (!rc && sqlite3_exec(db, "RELEASE omaraw_move_image", NULL, NULL, NULL) != SQLITE_OK) rc = -1;
        if (rc) {
            sqlite3_exec(db, "ROLLBACK TO omaraw_move_image; RELEASE omaraw_move_image", NULL, NULL, NULL);
        } else {
            for (GList *l = ids; l; l = g_list_next(l)) {
                const int imgid = GPOINTER_TO_INT(l->data);
                dt_image_t *img = dt_image_cache_get(imgid, 'w');
                if (img) {
                    img->film_id = new_fid;
                    g_strlcpy(img->filename, new_base, sizeof img->filename);
                    dt_image_cache_write_release(img, DT_IMAGE_CACHE_RELAXED);
                }
            }
        }
        g_list_free(ids);
        if (rc) set_error("move: could not update %s", old_base);
    }
out:
    g_free(old_dir); g_free(old_base); g_free(new_dir); g_free(new_base);
    return rc;
}

#include "bridge_render.inc"

#include "bridge_params.inc"

#include "bridge_lens.inc"

#include "bridge_locals.inc"

#include "developtools.inc"

#include "repair.inc"
