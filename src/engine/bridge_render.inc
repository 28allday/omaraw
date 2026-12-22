// ── render to memory, the mipmap-cache way ──────────────────────────────
typedef struct {
    dt_imageio_module_data_t head;
    uint8_t *buf;
    size_t cap;
} mem_data_t;

static int mem_bpp(dt_imageio_module_data_t *d) { (void)d; return 32; }
static int mem_levels(dt_imageio_module_data_t *d) { (void)d; return IMAGEIO_RGB | IMAGEIO_FLOAT; }
static int mem_flags(dt_imageio_module_data_t *d) { (void)d; return FORMAT_FLAGS_NO_TMPFILE; }
static const char *mem_mime(dt_imageio_module_data_t *d) { (void)d; return "memory"; }
static const char *metadata_mime(dt_imageio_module_data_t *d) { (void)d; return "image/x-omaraw-export"; }
static const char *mem_ext(dt_imageio_module_data_t *d) { (void)d; return ""; }
static int mem_write(dt_imageio_module_data_t *data, const char *filename, const void *in,
                     dt_colorspaces_color_profile_type_t over_type, const char *over_filename,
                     void *exif, int exif_len, dt_imgid_t imgid, int num, int total,
                     struct dt_dev_pixelpipe_t *pipe, const gboolean export_masks) {
    (void)filename; (void)over_type; (void)over_filename; (void)exif; (void)exif_len;
    (void)imgid; (void)num; (void)total; (void)pipe; (void)export_masks;
    mem_data_t *d = (mem_data_t *)data;
    const size_t pixels = (size_t)data->width * data->height;
    if (data->width <= 0 || data->height <= 0 || pixels > 268435456) return 1;
    const size_t need = pixels * 4 * sizeof(float);
    d->buf = malloc(need);
    if (!d->buf) return 1;
    memcpy(d->buf, in, need);
    if (interchange_image((float *)d->buf, data->width, data->height)) {
        free(d->buf); d->buf = NULL; return 1;
    }
    // Engine colour buffers use the fourth float as scratch/mask data.
    // Photographs are opaque at this boundary, never an undefined alpha.
    for (size_t i = 0; i < pixels; ++i) ((float *)d->buf)[4*i+3] = 1.0f;
    return 0;
}

int oma_engine_render(int imgid, int max_w, int max_h, float **out, int *w, int *h) {
    if (!g_inited) { set_error("engine not initialised", NULL); return -1; }
    if(oma_engine_repair_check(imgid)) return -1;
    if (source_available(imgid)) return -1;
    if (!out || !w || !h || max_w <= 0 || max_h <= 0) { set_error("invalid render size", NULL); return -1; }
    *out = NULL; *w = *h = 0;
    if (oma_engine_using_smart_preview(imgid)) return render_preview(imgid, 0, 0, max_w, max_h, out, w, h);
    oma_colour_engine_check(1, NULL, 0);
    dt_imageio_module_format_t format;
    memset(&format, 0, sizeof format);
    format.bpp = mem_bpp;
    format.levels = mem_levels;
    format.flags = mem_flags;
    format.mime = mem_mime;
    format.extension = mem_ext;
    format.write_image = mem_write;
    mem_data_t dat;
    memset(&dat, 0, sizeof dat);
    dat.head.max_width = max_w;
    dat.head.max_height = max_h;
    // ignore_exif, no display byte order, no hq, no upscale, no scaling,
    // scale 1, not a thumbnail export, no filter, no metadata, no masks.
    const gboolean fail = dt_imageio_export_with_flags(imgid, "unused", &format, (dt_imageio_module_data_t *)&dat,
                                                       TRUE, FALSE, FALSE, FALSE, FALSE, 1.0, FALSE, NULL,
                                                       FALSE, FALSE, DT_COLORSPACE_LIN_REC709, NULL, DT_INTENT_RELATIVE_COLORIMETRIC,
                                                       NULL, NULL, 1, 1, NULL, -1);
    if (oma_colour_engine_check(0, g_error, sizeof g_error)) { free(dat.buf); return -1; }
    if (fail || dat.head.width <= 0) { free(dat.buf); set_error("render failed", NULL); return -1; }
    *out = (float *)dat.buf;
    *w = dat.head.width;
    *h = dat.head.height;
    return 0;
}

// The worker owns the scope; the mutex protects its lifetime and the pipe
// pointer while the UI thread signals cancellation.
static gboolean preview_cancelled(void) {
    return g_preview_cancelled && g_preview_cancelled(g_preview_request);
}
static int texture_preview(const float *input, float *output, int w, int h,
                           float amount, float scale, double cpu_ms) {
    // Only the generation-scoped private overview/detail jobs use Vulkan.
    // Reference rendering, exports and unscoped original/mask jobs stay native.
    if (!g_preview_pipe || !g_preview_cancelled) return 0;
    return oma_texture_stage(input, output, w, h, amount, scale, cpu_ms,
                             g_preview_cancelled, g_preview_request);
}
void oma_engine_preview_begin(int (*cancelled)(void *), void *request) {
    g_mutex_lock(&g_preview_mutex);
    g_preview_cancelled = cancelled; g_preview_request = request;
    g_mutex_unlock(&g_preview_mutex);
}
void oma_engine_preview_end(void) {
    g_mutex_lock(&g_preview_mutex);
    g_preview_cancelled = NULL; g_preview_request = NULL;
    g_mutex_unlock(&g_preview_mutex);
}
void oma_engine_cancel_preview(void) {
    g_mutex_lock(&g_preview_mutex);
    if (g_preview_pipe && preview_cancelled()) {
        // set_shutdown only accepts a running pipe. STOP_NODES also survives
        // process startup, closing the race between publication and entry.
        dt_atomic_set_int(&g_preview_pipe->shutdown, DT_DEV_PIXELPIPE_STOP_NODES);
        oma_texture_cancel();
        oma_chain_cancel();
    }
    g_mutex_unlock(&g_preview_mutex);
}

// Two bounded contexts: current/crop and before. Keep module nodes and their
// ROI caches between adjacent tiles; reacquire the source for each job so no
// cache read lock survives into a rename, removal or another image operation.
#define PREVIEW_AREAS 4
typedef struct {
    int imgid, original, uncropped;
    // Reduced: fed from the engine's downsampled mosaic (DT_MIPMAP_F) with
    // its iscale, so the mosaic-stage modules and demosaic run on a few
    // megapixels instead of the whole sensor. Serves fitted overviews only.
    int reduced;
    int reference_width, reference_height;
    gboolean ready, reusable;
    char *key, *source_key, *resources_key;
    dt_develop_t dev;
    dt_dev_pixelpipe_t pipe;
    // Finished areas that native tiles are cut from while a mask is
    // feathered or blurred (see render_region). Valid for `key` only.
    struct { int x, y, width, height; double scale; char *key; float *pixels; guint64 used; } areas[PREVIEW_AREAS];
    guint64 area_clock, used;
} oma_preview_cache;
// The smaller picture shown during a drag, slot 5; and a photo prepared
// before it is opened, slots 6 and 7.
#define PREVIEW_DRAG 4
#define PREVIEW_AHEAD 5
#define PREVIEW_SLOTS 8
static oma_preview_cache g_previews[PREVIEW_SLOTS];
static int repair_context_valid(oma_preview_cache *cache);
static inline int preview_slot(int original, int reduced) { return original == PREVIEW_AHEAD ? (reduced ? 7 : 6) : original == PREVIEW_DRAG ? 5 : original == 3 ? 4 : (reduced ? 2 : 0) + (original ? 1 : 0); }
static inline dt_mipmap_size_t preview_mip(const oma_preview_cache *cache) { return cache->reduced ? DT_MIPMAP_F : DT_MIPMAP_FULL; }
static gboolean g_reusable_preview = FALSE;
// The smaller picture shown during a drag has a context of its own.
// Sharing one, its frames pushed out the fitted view's denoised RAW stages,
// which then had to be made again at both ends of every drag.
static gboolean g_interactive_preview = FALSE;
void oma_engine_set_interactive(int on) { g_interactive_preview = on != 0; }
static oma_preview_stats g_preview_stats;
// Retain final linear overviews across photo navigation without retaining
// each photo's full-resolution intermediate buffers or an engine cache lock.
typedef struct {
    int imgid, width, height;
    char *key;
    float *pixels;
    size_t bytes;
} oma_overview;
static GQueue g_overviews = G_QUEUE_INIT;
static size_t g_overview_budget = 64u * 1024u * 1024u;
static size_t g_pipe_budget = 256u * 1024u * 1024u;
static size_t g_area_budget = 256u * 1024u * 1024u;
static size_t g_context_budget = 0; // zero keeps standalone legacy defaults
static guint64 g_context_clock = 0;
static void remove_overview(GList *link) {
    oma_overview *frame = link->data;
    g_preview_stats.overview_bytes -= frame->bytes;
    g_free(frame->key); free(frame->pixels); g_free(frame);
    g_queue_delete_link(&g_overviews, link);
}
static void clear_overviews(int imgid) {
    for (GList *link = g_overviews.head, *next; link; link = next) {
        next = link->next;
        const oma_overview *frame = link->data;
        if (imgid < 0 || frame->imgid == imgid) remove_overview(link);
    }
}
static gboolean recall_overview(int imgid, const char *key, int width, int height, float **pixels) {
    for (GList *link = g_overviews.head; link; link = link->next) {
        const oma_overview *frame = link->data;
        if (frame->imgid != imgid || frame->width != width || frame->height != height || strcmp(frame->key, key)) continue;
        float *copy = malloc(frame->bytes);
        if (!copy) break; // allocation failure retains the normal renderer
        memcpy(copy, frame->pixels, frame->bytes);
        *pixels = copy;
        g_queue_unlink(&g_overviews, link); g_queue_push_tail_link(&g_overviews, link);
        ++g_preview_stats.overview_hits;
        return TRUE;
    }
    ++g_preview_stats.overview_misses;
    return FALSE;
}
static void remember_overview(int imgid, const char *key, int width, int height, const float *pixels) {
    clear_overviews(imgid); // one current size/edit per photo, including variants
    const size_t bytes = (size_t)width * height * 4 * sizeof(float);
    if (!bytes || bytes > g_overview_budget) return;
    while (g_overviews.length >= 16 || g_preview_stats.overview_bytes + bytes > g_overview_budget)
        remove_overview(g_overviews.head);
    float *copy = malloc(bytes);
    if (!copy) return; // this cache is optional
    memcpy(copy, pixels, bytes);
    oma_overview *frame = g_new0(oma_overview, 1);
    frame->imgid = imgid; frame->width = width; frame->height = height;
    frame->key = g_strdup(key); frame->pixels = copy; frame->bytes = bytes;
    g_queue_push_tail(&g_overviews, frame);
    g_preview_stats.overview_bytes += bytes;
}
static char *char_array_field(dt_iop_module_t *m, const char *field, int *len);
static void clear_preview_areas(oma_preview_cache *cache) {
    for (int i = 0; i < PREVIEW_AREAS; ++i) { g_free(cache->areas[i].key); free(cache->areas[i].pixels); }
    memset(cache->areas, 0, sizeof cache->areas);
}
static void clear_preview(oma_preview_cache *cache) {
    clear_preview_areas(cache);
    if (cache->ready) {
        dt_dev_pixelpipe_cleanup(&cache->pipe);
        dt_dev_cleanup(&cache->dev);
    }
    g_free(cache->key);
    g_free(cache->source_key);
    g_free(cache->resources_key);
    memset(cache, 0, sizeof *cache);
}
static void clear_preview_cache(void) {
    for (int i = 0; i < PREVIEW_SLOTS; ++i) clear_preview(&g_previews[i]);
}
static void trim_preview_pipe(oma_preview_cache *cache, size_t limit) {
    if (!cache->ready) return;
    dt_dev_pixelpipe_t *pipe = &cache->pipe;
    pipe->backbuf = NULL;
    while (pipe->cache.allmem > limit) {
        // Longest unused first, by the engine's own ages. Going by size took
        // whichever line came first, usually the denoised RAW every later
        // step starts from.
        int oldest = -1;
        for (int i = 2; i < pipe->cache.entries; ++i)
            if (pipe->cache.data[i] && (oldest < 0 || pipe->cache.used[i] > pipe->cache.used[oldest])) oldest = i;
        if (oldest < 0) { clear_preview(cache); break; }
        dt_dev_pixelpipe_clear_cacheline(pipe, pipe->cache.data[oldest], "preview retained budget");
    }
}
static size_t preview_context_bytes(const oma_preview_cache *cache) {
    size_t bytes = cache->ready ? cache->pipe.cache.allmem : 0;
    for (int i = 0; i < PREVIEW_AREAS; ++i) if (cache->areas[i].pixels)
        bytes += (size_t)cache->areas[i].width * cache->areas[i].height * 4 * sizeof(float);
    return bytes;
}
static size_t preview_context_total(void) {
    size_t bytes = 0;
    for (int i = 0; i < PREVIEW_SLOTS; ++i) bytes += preview_context_bytes(&g_previews[i]);
    return bytes;
}
static void trim_preview_contexts(oma_preview_cache *keep) {
    // One made ahead is dropped as soon as its picture is, and must not take
    // the open photo's prepared stages with it.
    if (!g_context_budget || (keep && keep->original == PREVIEW_AHEAD)) return;
    size_t total = preview_context_total();
    while (total > g_context_budget) {
        oma_preview_cache *victim = NULL;
        for (int i = 0; i < PREVIEW_SLOTS; ++i) {
            oma_preview_cache *candidate = &g_previews[i];
            if (candidate != keep && preview_context_bytes(candidate)
                && (!victim || candidate->used < victim->used)) victim = candidate;
        }
        if (!victim) victim = keep;
        if (!victim) break;
        const size_t excess = total - g_context_budget;
        if (victim->ready && victim->pipe.cache.allmem) {
            const size_t pipe_bytes = victim->pipe.cache.allmem;
            trim_preview_pipe(victim, pipe_bytes > excess ? pipe_bytes - excess : 0);
        } else clear_preview_areas(victim);
        const size_t remaining = preview_context_total();
        if (remaining >= total) clear_preview(victim);
        total = preview_context_total();
    }
}
void oma_engine_set_memory_budget(size_t working, size_t sources, size_t contexts, size_t overviews) {
    if (!g_inited) return;
    __atomic_store_n(&g_source_budget, sources, __ATOMIC_RELAXED);
    // Explicit profiling overrides retain their existing meaning.
    const char *forced = g_getenv("OMARAW_SOURCE_CACHE");
    if (forced && *forced) {
        char *end = NULL; const gint64 mib = g_ascii_strtoll(forced, &end, 10);
        if (end != forced && !*end && mib >= 0 && mib <= 65536) __atomic_store_n(&g_source_budget, (size_t)mib << 20, __ATOMIC_RELAXED);
    }
    // Share bytes among active views rather than reserving equal slices for
    // five contexts that are rarely all in use. A complete native area can
    // then serve many tiles without repeatedly re-rendering the same pixels.
    g_context_budget = MAX((size_t)1 << 20, contexts);
    g_pipe_budget = g_context_budget;
    g_area_budget = g_context_budget;
    g_overview_budget = overviews;
    if (!g_getenv("OMARAW_ENGINE_RESOURCES")) {
        dt_conf_set_string("resourcelevel", "default");
        dt_get_sysresource_level();
        const size_t total = MAX((size_t)1, darktable.dtresources.total_memory);
        darktable.dtresources.fractions[4] = MAX(1, (int)(working * 1024 / total));
        darktable.dtresources.fractions[5] = MAX(1, (int)(working / 16 * 1024 / total));
    }
    oma_preview_cache *recent = &g_previews[0];
    for (int i = 0; i < PREVIEW_SLOTS; ++i) {
        clear_preview_areas(&g_previews[i]);
        trim_preview_pipe(&g_previews[i], g_pipe_budget);
        if (g_previews[i].used > recent->used) recent = &g_previews[i];
    }
    trim_preview_contexts(recent);
    while (g_preview_stats.overview_bytes > g_overview_budget && g_overviews.head) remove_overview(g_overviews.head);
    trim_sources(g_dev_imgid);
}
void oma_engine_memory_budget(size_t *working, size_t *sources, size_t *contexts, size_t *overviews) {
    if (working) *working = g_inited ? dt_get_available_mem() : 0;
    if (sources) *sources = g_source_budget;
    if (contexts) *contexts = g_context_budget ? g_context_budget : (g_pipe_budget + g_area_budget) * PREVIEW_SLOTS;
    if (overviews) *overviews = g_overview_budget;
}
static void clear_comparison_preview(int imgid) {
    for (int i = 0; i < PREVIEW_SLOTS; ++i)
        if (g_previews[i].ready && g_previews[i].imgid == imgid) clear_preview(&g_previews[i]);
}
static char *preview_source_key(int imgid) {
    GChecksum *sum = g_checksum_new(G_CHECKSUM_SHA256);
    char path[PATH_MAX] = {0}; gboolean cached = TRUE;
    dt_image_full_path(imgid, path, sizeof path, &cached);
    g_checksum_update(sum, (const guchar *)path, strlen(path));
    GStatBuf st = {0};
    if (!g_stat(path, &st)) {
        g_checksum_update(sum, (const guchar *)&st.st_dev, sizeof st.st_dev);
        g_checksum_update(sum, (const guchar *)&st.st_ino, sizeof st.st_ino);
        g_checksum_update(sum, (const guchar *)&st.st_size, sizeof st.st_size);
        g_checksum_update(sum, (const guchar *)&st.st_mtim, sizeof st.st_mtim);
        g_checksum_update(sum, (const guchar *)&st.st_ctim, sizeof st.st_ctim);
    }
    char *key = g_strdup(g_checksum_get_string(sum)); g_checksum_free(sum); return key;
}
static char *preview_key(int imgid) {
    dt_history_hash_values_t hashes = {0};
    dt_history_hash_read(imgid, &hashes);
    GChecksum *sum = g_checksum_new(G_CHECKSUM_SHA256);
    if (hashes.current && hashes.current_len > 0) g_checksum_update(sum, hashes.current, hashes.current_len);
    dt_history_hash_free(&hashes);
    // The pinned engine's hash includes num == history_end, although the
    // active history ends just before that item. Undoing one step can thus
    // leave its hash unchanged. Include the cursor so the previous geometry
    // and pixels cannot be recalled as if they were still current.
    sqlite3_stmt *cursor = NULL;
    if (sqlite3_prepare_v2(dt_database_get(darktable.db), "SELECT history_end FROM main.images WHERE id=?1", -1, &cursor, NULL) == SQLITE_OK) {
        sqlite3_bind_int(cursor, 1, imgid);
        if (sqlite3_step(cursor) == SQLITE_ROW) {
            const int end = sqlite3_column_int(cursor, 0);
            g_checksum_update(sum, (const guchar *)&end, sizeof end);
        }
    }
    sqlite3_finalize(cursor);
    char *source_key = preview_source_key(imgid);
    g_checksum_update(sum, (const guchar *)source_key, strlen(source_key));
    g_free(source_key);
    char *key = g_strdup(g_checksum_get_string(sum));
    g_checksum_free(sum);
    return key;
}
static void repair_resources_key(GChecksum *sum,const char *key);
static char *preview_resources_key(oma_preview_cache *cache) {
    GChecksum *sum = g_checksum_new(G_CHECKSUM_SHA256);
    char *folder = dt_conf_get_string("plugins/darkroom/lut3d/def_path");
    for (GList *item = cache->dev.iop; item; item = item->next) {
        dt_iop_module_t *module = item->data;
        if(module->enabled && !strcmp(module->op,"omarawrepair")) {
            int length=0;const char *key=char_array_field(module,"file",&length);
            if(key && length) repair_resources_key(sum,key);
        }
        if (!module->enabled || (strcmp(module->op, "lut3d") && strcmp(module->op, "omarawprofile") && strcmp(module->op, "omarawprint"))) continue;
        int length = 0;
        const char *field = char_array_field(module, !strcmp(module->op, "omarawprint") ? "profile" : "filepath", &length);
        if (!field || !length || !field[0]) continue;
        char *relative = g_strndup(field, length), *path = g_path_is_absolute(relative) ? g_strdup(relative) : g_build_filename(folder, relative, NULL);
        g_checksum_update(sum, (const guchar *)path, strlen(path));
        GStatBuf st = {0};
        if (!g_stat(path, &st)) {
            g_checksum_update(sum, (const guchar *)&st.st_dev, sizeof st.st_dev);
            g_checksum_update(sum, (const guchar *)&st.st_ino, sizeof st.st_ino);
            g_checksum_update(sum, (const guchar *)&st.st_size, sizeof st.st_size);
            g_checksum_update(sum, (const guchar *)&st.st_mtim, sizeof st.st_mtim);
            g_checksum_update(sum, (const guchar *)&st.st_ctim, sizeof st.st_ctim);
        }
        g_free(path); g_free(relative);
    }
    g_free(folder);
    char *key = g_strdup(g_checksum_get_string(sum)); g_checksum_free(sum); return key;
}
static dt_iop_module_t *preview_module(dt_develop_t *dev, const dt_iop_module_t *source) {
    if (!source) return NULL;
    for (GList *item = dev->iop; item; item = item->next) {
        dt_iop_module_t *module = item->data;
        if (module->multi_priority == source->multi_priority && !strcmp(module->op, source->op)) return module;
    }
    return NULL;
}
static void preview_dimensions(oma_preview_cache *cache) {
    dt_dev_pixelpipe_t *pipe = &cache->pipe;
    for (GList *node = pipe->nodes; node; node = node->next) {
        dt_dev_pixelpipe_iop_t *piece = node->data;
        if (dt_iop_module_is_finalscale(piece->module)) piece->enabled = FALSE;
    }
    if (pipe->iscale > 1.f) {
        // Geometry only, with no original-size allocation. Each rounded
        // reduced buffer keeps its original crop/rotation reference frame.
        const int iw = pipe->iwidth, ih = pipe->iheight;
        const float iscale = pipe->iscale;
        pipe->iwidth = pipe->image.width; pipe->iheight = pipe->image.height; pipe->iscale = 1.f;
        for (GList *n = pipe->nodes; n; n = n->next) ((dt_dev_pixelpipe_iop_t *)n->data)->iscale = 1.f;
        dt_dev_pixelpipe_get_dimensions(pipe, &cache->dev, pipe->iwidth, pipe->iheight,
                                       &cache->reference_width, &cache->reference_height);
        for (GList *n = pipe->nodes; n; n = n->next) {
            dt_dev_pixelpipe_iop_t *piece = n->data;
            piece->omaraw_reference_in_width = piece->buf_in.width / (double)iscale;
            piece->omaraw_reference_in_height = piece->buf_in.height / (double)iscale;
            piece->omaraw_reference_out_width = piece->buf_out.width / (double)iscale;
            piece->omaraw_reference_out_height = piece->buf_out.height / (double)iscale;
            piece->iscale = iscale;
        }
        pipe->iwidth = iw; pipe->iheight = ih; pipe->iscale = iscale;
    }
    dt_dev_pixelpipe_get_dimensions(pipe, &cache->dev, pipe->iwidth, pipe->iheight,
                                    &pipe->processed_width, &pipe->processed_height);
    if (pipe->iscale == 1.f) {
        cache->reference_width = pipe->processed_width;
        cache->reference_height = pipe->processed_height;
    }
}
// Clone history onto existing private module instances. Adding, removing or
// moving a module rebuilds the context. Synching starts every node from its
// default state, so switching one on or off, parameter and mask edits can
// retain nodes and cached results from unchanged earlier stages. Never mutate DB history.
static gboolean resync_preview(oma_preview_cache *cache) {
    if (load(cache->imgid)) return FALSE;
    GList *a = cache->dev.iop, *b = g_dev.iop;
    for (; a && b; a = a->next, b = b->next) {
        const dt_iop_module_t *old = a->data, *current = b->data;
        if (strcmp(old->op, current->op) || old->multi_priority != current->multi_priority
            || old->params_size != current->params_size || old->iop_order != current->iop_order) return FALSE;
    }
    if (a || b) return FALSE;
    GList *history = dt_history_duplicate(g_dev.history);
    for (GList *item = history; item; item = item->next) {
        dt_dev_history_item_t *step = item->data;
        step->module = preview_module(&cache->dev, step->module);
        if (!step->module || (step->module->params_size && !step->params) || !step->blend_params) {
            g_list_free_full(history, dt_dev_free_history_item); return FALSE;
        }
        if ((cache->uncropped && !strcmp(step->module->op, "crop"))
            || (cache->uncropped == 2 && (!strcmp(step->module->op, "ashift") || !strcmp(step->module->op, "flip")))) step->enabled = FALSE;
    }
    g_list_free_full(cache->dev.history, dt_dev_free_history_item);
    cache->dev.history = history;
    cache->dev.history_last_module = preview_module(&cache->dev, g_dev.history_last_module);
    // This private context owns its forms. Do not archive each discarded
    // copy in the interactive develop's undo pool.
    g_list_free_full(cache->dev.forms, (GDestroyNotify)dt_masks_free_form);
    cache->dev.forms = dt_masks_dup_forms_deep(g_dev.forms, NULL);
    dt_ioppr_iop_order_list_free(cache->dev.iop_order_list);
    cache->dev.iop_order_list = dt_ioppr_iop_order_copy_deep(g_dev.iop_order_list);
    cache->dev.iop_order_version = g_dev.iop_order_version;
    memcpy(&cache->dev.chroma, &g_dev.chroma, sizeof(dt_dev_chroma_t));
    cache->dev.chroma.temperature = preview_module(&cache->dev, g_dev.chroma.temperature);
    cache->dev.chroma.adaptation = preview_module(&cache->dev, g_dev.chroma.adaptation);
    cache->dev.history_end = g_dev.history_end;
    dt_dev_pop_history_items_ext(&cache->dev, g_dev.history_end);
    if (cache->uncropped == 2) for (GList *l = cache->dev.iop; l; l = l->next) {
        dt_iop_module_t *m = l->data;
        if (!strcmp(m->op, "ashift") || !strcmp(m->op, "flip") || !strcmp(m->op, "crop")) m->enabled = FALSE;
    }
    const gint64 synch_start = g_get_monotonic_time();
    dt_dev_pixelpipe_synch_all(&cache->pipe, &cache->dev);
    if (g_strcmp0(g_getenv("OMARAW_ENGINE_PROFILE"), "1") == 0)
        fprintf(stderr, "[omaraw resync %s] synch all %.1f ms\n", cache->reduced ? "reduced" : "full", (g_get_monotonic_time() - synch_start) / 1000.0);
    // The pinned engine's module hash looks up masks on its interactive
    // develop. Private mask geometry therefore needs explicit invalidation;
    // retain unaffected input/demosaic stages before the first drawn mask.
    int first_mask = INT_MAX;
    for (GList *node = cache->pipe.nodes; node; node = node->next) {
        dt_dev_pixelpipe_iop_t *piece = node->data;
        const dt_develop_blend_params_t *blend = piece->blendop_data;
        if (piece->enabled && blend && blend->mask_id > 0) first_mask = MIN(first_mask, piece->module->iop_order);
    }
    // A print below full strength blends with what the parked tone mapper
    // would have made, reading that switched-off module's settings. A
    // switched-off module is not part of the cached stages' key, so a change
    // to it alone would show the old blend: re-render from the print on.
    for (GList *node = cache->pipe.nodes; node; node = node->next) {
        dt_dev_pixelpipe_iop_t *piece = node->data;
        if (piece->enabled && !strcmp(piece->module->op, "omarawprint")) first_mask = MIN(first_mask, piece->module->iop_order);
    }
    if (first_mask != INT_MAX) dt_dev_pixelpipe_cache_invalidate_later(&cache->pipe, first_mask, "private mask geometry or print blend");
    preview_dimensions(cache);
    ++g_preview_stats.resyncs;
    return TRUE;
}
static oma_preview_cache *prepare_preview(int imgid, int original, int uncropped, int reduced) {
    if (source_available(imgid)) return NULL;
    oma_preview_cache *cache = &g_previews[preview_slot(original, reduced)];
    if (cache->ready) {
        char *resources_key = preview_resources_key(cache);
        // LUT contents can change without an edit/history change. Rebuild
        // their module data as well as invalidating downstream pixel buffers.
        if (g_strcmp0(cache->resources_key, resources_key)) clear_preview(cache);
        g_free(resources_key);
    }
    char *key = preview_key(imgid);
    if (cache->ready && cache->imgid == imgid && cache->original == original && cache->reduced == reduced
        && cache->uncropped == uncropped && (!g_reusable_preview || cache->reusable) && !g_strcmp0(cache->key, key)) {
        g_free(key); return cache;
    }
    char *source_key = preview_source_key(imgid);
    if (g_reusable_preview && cache->ready && cache->reusable && (!original || original >= PREVIEW_DRAG) && cache->imgid == imgid
        && cache->original == original && cache->reduced == reduced && cache->uncropped == uncropped && !g_strcmp0(cache->source_key, source_key)
        && resync_preview(cache)) {
        g_free(cache->key); cache->key = key; g_free(source_key);
        g_free(cache->resources_key); cache->resources_key = preview_resources_key(cache);
        return cache;
    }
    g_free(source_key);
    g_free(key); clear_preview(cache);
    const gboolean profile = g_strcmp0(g_getenv("OMARAW_ENGINE_PROFILE"), "1") == 0;
    gint64 t0 = profile ? g_get_monotonic_time() : 0;
#define PREPARE_MARK(what) do { if (profile) { const gint64 t1 = g_get_monotonic_time(); fprintf(stderr, "[omaraw prepare %s] %s %.1f ms\n", reduced ? "reduced" : "full", what, (t1 - t0) / 1000.0); t0 = t1; } } while (0)
    dt_dev_init(&cache->dev, FALSE);
    trim_sources(imgid); // make room before this photo is decoded
    dt_dev_load_image(&cache->dev, imgid);
    note_source(imgid);
    PREPARE_MARK("dev init+load");
    // Synching nodes reapplies the private history, so suppress crop in
    // that copy as well as the resulting module state.
    if (uncropped) for (GList *l = cache->dev.history; l; l = l->next) {
        dt_dev_history_item_t *item = l->data;
        if (!strcmp(item->module->op, "crop")
            || (uncropped == 2 && (!strcmp(item->module->op, "ashift") || !strcmp(item->module->op, "flip")))) item->enabled = FALSE;
    }
    dt_dev_pop_history_items_ext(&cache->dev, original == 1 ? 0 : cache->dev.history_end);
    if (uncropped == 2) for (GList *l = cache->dev.iop; l; l = l->next) {
        dt_iop_module_t *m = l->data;
        if (!strcmp(m->op, "ashift") || !strcmp(m->op, "flip") || !strcmp(m->op, "crop")) m->enabled = FALSE;
    }
    dt_ioppr_resync_modules_order(&cache->dev);
    PREPARE_MARK("history");
    dt_mipmap_buffer_t input;
    dt_mipmap_cache_get(&input, imgid, reduced ? DT_MIPMAP_F : DT_MIPMAP_FULL, DT_MIPMAP_BLOCKING, 'r');
    note_source(imgid);
    PREPARE_MARK("mipmap");
    if (!input.buf || input.width <= 0 || input.height <= 0 || (reduced && !(input.iscale > 1.0f))) {
        dt_mipmap_cache_release(&input); dt_dev_cleanup(&cache->dev);
        set_error(reduced ? "no reduced preview source" : "cannot load preview source", NULL); return NULL;
    }
    // Nine native tiles need more intermediate slots than a fitted view.
    // Storage remains lazy. OmaRAW trims these contexts against its shared
    // budget after each render; the engine's independent 1/64-working-memory
    // trim otherwise throws those same intermediates away before each edit.
    const gboolean allocated = g_reusable_preview
        ? // A single fitted view needs far fewer than the tiles do.
          dt_dev_pixelpipe_init_cached(&cache->pipe, 0, original == PREVIEW_DRAG ? 14 : reduced ? 24 : g_strcmp0(g_getenv("OMARAW_DETAIL_REUSE"), "0") ? 64 : 16, 0)
        : dt_dev_pixelpipe_init_export(&cache->pipe, 512, 512, IMAGEIO_RGB | IMAGEIO_FLOAT, FALSE);
    if (!allocated) {
        dt_mipmap_cache_release(&input); dt_dev_cleanup(&cache->dev);
        set_error("cannot allocate preview pixelpipe", NULL); return NULL;
    }
    cache->ready = TRUE; cache->imgid = imgid; cache->original = original; cache->uncropped = uncropped;
    cache->reduced = reduced;
    cache->reusable = g_reusable_preview;
    cache->pipe.type = DT_DEV_PIXELPIPE_EXPORT;
    cache->pipe.levels = IMAGEIO_RGB | IMAGEIO_FLOAT;
    ++g_preview_stats.rebuilds;
    dt_dev_pixelpipe_set_icc(&cache->pipe, DT_COLORSPACE_LIN_REC709, NULL, DT_INTENT_RELATIVE_COLORIMETRIC);
    dt_dev_pixelpipe_set_input(&cache->pipe, &cache->dev, (float *)input.buf, input.width, input.height, input.iscale);
    PREPARE_MARK("pipe init");
    dt_dev_pixelpipe_create_nodes(&cache->pipe, &cache->dev);
    PREPARE_MARK("create nodes");
    dt_dev_pixelpipe_synch_all(&cache->pipe, &cache->dev);
    PREPARE_MARK("synch all");
    preview_dimensions(cache);
    PREPARE_MARK("dimensions");
#undef PREPARE_MARK
    cache->pipe.input = NULL;
    dt_mipmap_cache_release(&input);
    // Loading a new image may have installed its initial history.
    cache->key = preview_key(imgid);
    cache->source_key = preview_source_key(imgid);
    cache->resources_key = preview_resources_key(cache);
    return cache;
}
// Reading on-picture coordinates must not replace the reusable render pipe
// with a two-buffer context. That discarded the native RAW stages on every
// parameter refresh whenever a photo contained masks or retouching.
static oma_preview_cache *prepare_geometry_preview(int imgid, int uncropped) {
    const gboolean previous = g_reusable_preview;
    g_reusable_preview = TRUE;
    oma_preview_cache *cache = prepare_preview(imgid, 0, uncropped, 0);
    g_reusable_preview = previous;
    return cache;
}
int oma_engine_preview_dimensions(int imgid, int original, int uncropped, int *width, int *height) {
    if (!g_inited || !width || !height) return -1;
    *width = *height = 0;
    if (g_interactive_preview && !original && !uncropped) {
        // The moving picture's own context has them (see render_preview).
        const oma_preview_cache *moving = &g_previews[preview_slot(5, 1)];
        if (moving->ready && moving->imgid == imgid && moving->key) {
            char *key = preview_key(imgid);
            const gboolean current = !g_strcmp0(key, moving->key);
            g_free(key);
            if (current) { *width = moving->reference_width; *height = moving->reference_height; return 0; }
        }
    }
    oma_preview_cache *cache = prepare_preview(imgid, original, uncropped, 0);
    if (!cache) return -1;
    *width = cache->pipe.processed_width; *height = cache->pipe.processed_height;
    return 0;
}
int oma_engine_raw_clipping(int imgid, int uncropped, int width, int height, uint8_t **out) {
    if (!out) return -1;
    *out = NULL;
    if (width < 1 || height < 1 || width > 1600 || height > 1600) return -1;
    oma_preview_cache *cache = prepare_preview(imgid, 0, uncropped, 0);
    if (!cache) return -1;
    if (oma_engine_using_smart_preview(imgid)) return 2;
    const dt_image_t *im = &cache->dev.image_storage;
    if (im->buf_dsc.datatype != TYPE_UINT16 || !im->buf_dsc.filters || (im->flags & DT_IMAGE_4BAYER)) return 2;
    float white = im->raw_white_point;
    for (GList *l = cache->dev.iop; l; l = l->next) {
        dt_iop_module_t *m = l->data;
        if (!strcmp(m->op, "rawprepare") && m->so->get_p) {
            const uint16_t *value = m->so->get_p(m->params, "raw_white_point");
            if (value) white = *value;
        }
    }
    if (white <= 0) return 2;
    dt_mipmap_buffer_t input;
    dt_mipmap_cache_get(&input, imgid, DT_MIPMAP_FULL, DT_MIPMAP_BLOCKING, 'r');
    if (!input.buf) { dt_mipmap_cache_release(&input); return -1; }
    uint8_t *mask = calloc((size_t)width * height, 1);
    float *points = malloc(sizeof(float) * 2 * width);
    if (!mask || !points) { free(mask); free(points); dt_mipmap_cache_release(&input); return -1; }
    const uint16_t *raw = (const uint16_t *)input.buf;
    int result = 0;
    for (int y = 0; y < height; ++y) {
        if (preview_cancelled()) { result = OMA_ENGINE_CANCELLED; break; }
        for (int x = 0; x < width; ++x) {
            points[x*2] = (x + .5f) * cache->pipe.processed_width / width;
            points[x*2+1] = (y + .5f) * cache->pipe.processed_height / height;
        }
        dt_dev_distort_backtransform_plus(&cache->dev, &cache->pipe, 0, DT_DEV_TRANSFORM_DIR_ALL, points, width);
        for (int x = 0; x < width; ++x) {
            if (!isfinite(points[x*2]) || !isfinite(points[x*2+1])) continue;
            const float fx = points[x*2], fy = points[x*2+1];
            if (fx < 0 || fy < 0 || fx >= input.width || fy >= input.height) continue;
            const int rx = (int)fx, ry = (int)fy;
            // Include a CFA neighbourhood so downsampling cannot systematically
            // miss the clipped red or blue sites of a Bayer/X-Trans pattern.
            for (int dy=-2; dy<=2; ++dy) for (int dx=-2; dx<=2; ++dx) {
                const int xx=rx+dx, yy=ry+dy;
                if (xx>=0 && yy>=0 && xx<input.width && yy<input.height && raw[(size_t)yy*input.width+xx]>=white)
                    mask[y*width+x]=255;
            }
        }
    }
    free(points); dt_mipmap_cache_release(&input);
    if (result) free(mask); else *out = mask;
    return result;
}
// Reduced mosaics can round a crop down by less than one source pixel.
// Keep that boundary pixel available when fitting to the original geometry.
static int preview_scaled_extent(const oma_preview_cache *cache, int extent, double scale) {
    return (int)(cache->pipe.iscale > 1.f ? ceil(extent * scale) : floor(extent * scale));
}
// Preview steps are a few milliseconds of memory-bound work each. A thread per
// hyperthread makes them wait for one another; one per core does not.
static int physical_cores(void) {
    static int cores = 0;
    if (cores) return cores;
    int found = 0;
    for (int cpu = 0; cpu < 1024; ++cpu) {
        char path[96]; int first = -1;
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
        FILE *f = fopen(path, "r");
        if (!f) { if (cpu > omp_get_num_procs()) break; continue; }
        if (fscanf(f, "%d", &first) == 1 && first == cpu) ++found;
        fclose(f);
    }
    return cores = found > 0 ? found : omp_get_num_procs();
}
static dt_iop_module_t *preview_module_named(oma_preview_cache *cache, const char *op) {
    for (GList *l = cache->dev.iop; l; l = l->next) if (!strcmp(((dt_iop_module_t *)l->data)->op, op)) return l->data;
    return NULL;
}
static int render_region_direct(oma_preview_cache *cache, int x, int y, int width, int height, double scale,
                                float **out, int *w, int *h) {
    if(repair_context_valid(cache)) return -1;
    const int imgid = cache->imgid;
    dt_dev_pixelpipe_t *pipe = &cache->pipe;
    width = MIN(width, preview_scaled_extent(cache, pipe->processed_width, scale) - x);
    height = MIN(height, preview_scaled_extent(cache, pipe->processed_height, scale) - y);
    if (width <= 0 || height <= 0) { set_error("detail outside image", NULL); return -1; }
    dt_mipmap_buffer_t input;
    dt_mipmap_cache_get(&input, imgid, preview_mip(cache), DT_MIPMAP_BLOCKING, 'r');
    note_source(imgid);
    if (!input.buf) { dt_mipmap_cache_release(&input); set_error("cannot load detail source", NULL); return -1; }
    dt_dev_pixelpipe_set_input(pipe, &cache->dev, (float *)input.buf, input.width, input.height, input.iscale);
    g_mutex_lock(&g_preview_mutex);
    g_preview_pipe = pipe;
    const gboolean obsolete = preview_cancelled();
    g_mutex_unlock(&g_preview_mutex);
    // Only on-screen renders may demosaic approximately, and the engine's
    // own scale rule keeps anything at half size and above at full quality.
    // The original (before) view takes the same path as the edited view so a
    // comparison shows the edit, not two demosaicing methods. Exports run
    // their own pipes and never set it.
    const gboolean approximate = g_reduced_previews && g_set_approx_demosaic;
    if (approximate) g_set_approx_demosaic(TRUE);
    const uint64_t hits_before = pipe->cache.hits;
    // Work split by hand uses the engine's own count, so both change together.
    const int threads = darktable.num_openmp_threads;
    // Full-size detail is long enough to gain from all of them.
    darktable.num_openmp_threads = cache->reduced ? MIN(threads, physical_cores()) : threads;
    omp_set_num_threads(darktable.num_openmp_threads);
    const gboolean interrupted = obsolete || dt_dev_pixelpipe_process_no_gamma(pipe, &cache->dev, x, y, width, height, scale);
    darktable.num_openmp_threads = threads;
    omp_set_num_threads(threads);
    ++g_preview_stats.region_renders;
    g_preview_stats.region_cache_hits += pipe->cache.hits - hits_before;
    if (approximate) g_set_approx_demosaic(FALSE);
    g_mutex_lock(&g_preview_mutex); g_preview_pipe = NULL; g_mutex_unlock(&g_preview_mutex);
    int result = preview_cancelled() ? OMA_ENGINE_CANCELLED : -1;
    if (result != OMA_ENGINE_CANCELLED && !interrupted && !oma_colour_engine_check(0, g_error, sizeof g_error)
        && pipe->backbuf && pipe->backbuf_width == width && pipe->backbuf_height == height) {
        float *pixels = malloc((size_t)width * height * 4 * sizeof(float));
        if (pixels) {
            memcpy(pixels, pipe->backbuf, (size_t)width * height * 4 * sizeof(float));
            if (!interchange_image(pixels, width, height)) {
                for (size_t i = 0; i < (size_t)width * height; ++i) pixels[4*i+3] = 1.0f;
                *out = pixels; *w = width; *h = height; result = 0;
            } else free(pixels);
        }
    }
    // The caller owns a copy now; the optional two-path blend must not
    // sit outside the retained-cache memory budget until another render.
    if ((void *)pipe->backbuf == (void *)pipe->omaraw_print_buffer) pipe->backbuf = NULL;
    dt_free_align(pipe->omaraw_print_buffer); pipe->omaraw_print_buffer = NULL;
    pipe->input = NULL;
    dt_mipmap_cache_release(&input);
    g_preview_stats.peak_bytes = MAX(g_preview_stats.peak_bytes, MAX(pipe->cache.allmem, pipe->cache.max_allmem));
    trim_sources(imgid);
    // The export backbuf aliases a cache line; the caller now owns a copy.
    // Share the configured context budget with other previews. A fixed
    // 256 MiB per-pipe cap discarded the native demosaic/denoise results
    // after every edit, even with gigabytes available in this budget.
    if (!result && cache->reusable) {
        trim_preview_pipe(cache, g_pipe_budget);
    }
    trim_preview_contexts(cache);
    if (result == OMA_ENGINE_CANCELLED && cache->reusable) {
        // The engine has already dropped the step it was stopped in. Keep the
        // finished RAW stages, which the next edit starts from; let go of the
        // adjustments, where several steps can be under way as one.
        dt_iop_module_t *exposure = preview_module_named(cache, "exposure");
        dt_dev_pixelpipe_cache_invalidate_later(pipe, exposure ? exposure->iop_order : 0, "cancelled preview");
        dt_atomic_set_int(&pipe->shutdown, DT_DEV_PIXELPIPE_STOP_NO);
    } else if (result) {
        clear_preview(cache);
        if (result != OMA_ENGINE_CANCELLED) set_error("preview render failed", NULL);
    }
    return result;
}
// How far, in output pixels, a region's edge disturbs the pixels inside it.
// The engine takes the edge of a requested region for the edge of the picture:
// demosaicing falls back to its border interpolation there (measured on a
// 102 MP Bayer RAW: up to 0.11 linear within 9 sensor pixels, none from 16),
// and a mask is feathered or blurred without the pixels beyond it. Tiles
// rendered alone therefore meet at visible edges.
// The guided filter's window is the engine's own (_get_required_w) and 3x
// that is the overlap its internal tiling trusts; the blur is recursive, so
// six sigma limits its tail for bright RAWs and strong local corrections
// (five left 4.9e-4 between two areas in the D50 nativeTileReuse fixture).
static int region_margin(oma_preview_cache *cache, double scale) {
    if (!g_strcmp0(g_getenv("OMARAW_DETAIL_MARGIN"), "0")) return 0;
    const char *base = g_getenv("OMARAW_DETAIL_BASE_MARGIN"); // sensor pixels, for measurements
    int margin = (int)ceil((base && *base ? MAX(0, atoi(base)) : 16) * scale), refine = 0;
    for (GList *l = cache->dev.iop; l; l = l->next) {
        const dt_iop_module_t *m = l->data;
        const dt_develop_blend_params_t *bp = m->blend_params;
        if (!m->enabled || !bp || !(bp->mask_mode & DEVELOP_MASK_ENABLED)
            || !(bp->mask_mode & (DEVELOP_MASK_MASK | DEVELOP_MASK_CONDITIONAL | DEVELOP_MASK_RASTER))) continue;
        int reach = 0;
        if (bp->feathering_radius > 0.1f) reach += 16 * ((3 * MAX(1, (int)(2.0f * bp->feathering_radius * scale + 0.5f)) + 15) / 16);
        if (bp->blur_radius > 0.1f) reach += (int)ceil(6.0 * bp->blur_radius * scale);
        refine = MAX(refine, reach);
    }
    // Spatial modules that do not ask for a larger input themselves (glow,
    // bloom, local contrast, softening, texture…) only ever see the padded
    // area, so their reach must be in the margin or a bright source just
    // outside it never lights the area. Each says how far it reaches in its
    // tiling overlap; reaches of modules in sequence add up.
    int spatial = 0;
    const int full_w = MAX(1, preview_scaled_extent(cache, cache->pipe.processed_width, scale)), full_h = MAX(1, preview_scaled_extent(cache, cache->pipe.processed_height, scale));
    for (GList *node = cache->pipe.nodes; node; node = node->next) {
        dt_dev_pixelpipe_iop_t *piece = node->data;
        dt_iop_module_t *m = piece->module;
        if (!piece->enabled || !m || !m->tiling_callback || !m->modify_roi_in || !piece->data) continue;
        const dt_iop_roi_t out = {0, 0, full_w, full_h, (float)scale};
        dt_iop_roi_t in = out;
        m->modify_roi_in(m, piece, &out, &in);
        if (in.width > out.width || in.height > out.height) continue;   // it takes its own neighbours
        dt_develop_tiling_t tiling = {0};
        m->tiling_callback(m, piece, &in, &out, &tiling);
        if (tiling.overlap > 0) spatial += tiling.overlap;
        if (spatial >= 1024) break;
    }
    return MIN(margin + refine + spatial, 1024);
}
static float *copy_region(const float *from, int from_width, int x, int y, int width, int height) {
    float *pixels = malloc((size_t)width * height * 4 * sizeof(float));
    if (pixels) for (int row = 0; row < height; ++row)
        memcpy(pixels + (size_t)row * width * 4, from + ((size_t)(y + row) * from_width + x) * 4, (size_t)width * 4 * sizeof(float));
    return pixels;
}
static int render_region(oma_preview_cache *cache, int x, int y, int width, int height, double scale,
                         const int *hint, float **out, int *w, int *h) {
    cache->used = ++g_context_clock;
    const int full_w = preview_scaled_extent(cache, cache->pipe.processed_width, scale), full_h = preview_scaled_extent(cache, cache->pipe.processed_height, scale);
    width = MIN(width, full_w - x); height = MIN(height, full_h - y);
    // The whole picture has no neighbours to borrow from.
    const int margin = width > 0 && height > 0 && (x > 0 || y > 0 || width < full_w || height < full_h) ? region_margin(cache, scale) : 0;
    if (!margin) return render_region_direct(cache, x, y, width, height, scale, out, w, h);
    // Render a whole area with the margin around it and cut tiles from the
    // result, so the margin is paid once and not per tile. Any area that
    // holds the tile will do: each is exact, whichever rectangle it covers.
    for (int i = 0; i < PREVIEW_AREAS; ++i) {
        typeof(cache->areas[0]) *area = &cache->areas[i];
        if (!area->pixels || area->scale != scale || g_strcmp0(area->key, cache->key) || x < area->x || y < area->y
            || x + width > area->x + area->width || y + height > area->y + area->height) continue;
        float *pixels = copy_region(area->pixels, area->width, x - area->x, y - area->y, width, height);
        if (!pixels) { set_error("out of memory", NULL); return -1; }
        area->used = ++cache->area_clock;
        ++g_preview_stats.region_area_hits;
        *out = pixels; *w = width; *h = height;
        return 0;
    }
    // The caller's own block of tiles when it named one, else a fixed grid.
    const int side = margin <= 256 ? 1024 : 2048;
    int ax = x / side * side, ay = y / side * side, aw = MIN(side, full_w - ax), ah = MIN(side, full_h - ay);
    if (hint && hint[2] > 0 && hint[3] > 0) {
        const int hx = MAX(0, hint[0]), hy = MAX(0, hint[1]);
        const int hw = MIN(hint[2], full_w - hx), hh = MIN(hint[3], full_h - hy);
        if (x >= hx && y >= hy && x + width <= hx + hw && y + height <= hy + hh
            && (int64_t)(hw + 2 * margin) * (hh + 2 * margin) <= 32 * 1024 * 1024) { ax = hx; ay = hy; aw = hw; ah = hh; }
    }
    const gboolean shared = x >= ax && y >= ay && x + width <= ax + aw && y + height <= ay + ah;
    if (!shared) { ax = x; ay = y; aw = width; ah = height; }
    const int px = MAX(0, ax - margin), py = MAX(0, ay - margin);
    const int pw = MIN(full_w, ax + aw + margin) - px, ph = MIN(full_h, ay + ah + margin) - py;
    float *padded = NULL; int rw = 0, rh = 0;
    const int rc = render_region_direct(cache, px, py, pw, ph, scale, &padded, &rw, &rh);
    if (rc) return rc; // the failure already cleared the context
    if (rw != pw || rh != ph) { free(padded); set_error("preview render failed", NULL); return -1; }
    float *pixels = copy_region(padded, pw, x - px, y - py, width, height);
    // A request that is the whole area has nothing left to share.
    float *kept = cache->ready && shared && pixels && (aw > width || ah > height)
        && (size_t)aw * ah * 4 * sizeof(float) <= g_area_budget ? copy_region(padded, pw, ax - px, ay - py, aw, ah) : NULL;
    free(padded);
    if (!pixels) { set_error("out of memory", NULL); return -1; }
    if (kept) {
        int oldest = 0;
        for (int i = 0; i < PREVIEW_AREAS; ++i) {
            // Anything rendered under another edit can never be asked for again.
            if (cache->areas[i].pixels && g_strcmp0(cache->areas[i].key, cache->key)) {
                g_free(cache->areas[i].key); free(cache->areas[i].pixels);
                memset(&cache->areas[i], 0, sizeof cache->areas[i]);
            }
            if (cache->areas[i].used < cache->areas[oldest].used) oldest = i;
        }
        typeof(cache->areas[0]) *area = &cache->areas[oldest];
        g_free(area->key); free(area->pixels);
        area->x = ax; area->y = ay; area->width = aw; area->height = ah; area->scale = scale;
        area->key = g_strdup(cache->key); area->pixels = kept; area->used = ++cache->area_clock;
        // The tiles cut from an area live on in the viewer's cache, so older
        // areas are only worth 256 MiB. The newest always stays: it is being cut.
        for (;;) {
            size_t bytes = 0; int stale = -1;
            for (int i = 0; i < PREVIEW_AREAS; ++i) if (cache->areas[i].pixels) {
                bytes += (size_t)cache->areas[i].width * cache->areas[i].height * 4 * sizeof(float);
                if (&cache->areas[i] != area && (stale < 0 || cache->areas[i].used < cache->areas[stale].used)) stale = i;
            }
            if (bytes <= g_area_budget || stale < 0) break;
            g_free(cache->areas[stale].key); free(cache->areas[stale].pixels);
            memset(&cache->areas[stale], 0, sizeof cache->areas[stale]);
        }
    }
    trim_preview_contexts(cache);
    *out = pixels; *w = width; *h = height;
    return 0;
}
static int g_region_hint[4];
void oma_engine_region_hint(int x, int y, int width, int height) {
    g_region_hint[0] = x; g_region_hint[1] = y; g_region_hint[2] = width; g_region_hint[3] = height;
}
int oma_engine_render_region_mode(int imgid, int original, int uncropped,
                                  int x, int y, int width, int height, double scale,
                                  float **out, int *w, int *h) {
    int hint[4]; memcpy(hint, g_region_hint, sizeof hint); memset(g_region_hint, 0, sizeof g_region_hint);
    if (!g_inited || !out || !w || !h || !isfinite(scale) || scale <= 0 || scale > 1
        || x < 0 || y < 0 || width <= 0 || height <= 0 || width > 4096 || height > 4096) {
        set_error("invalid detail region", NULL); return -1;
    }
    *out = NULL; *w = *h = 0;
    if (preview_cancelled()) return OMA_ENGINE_CANCELLED;
    oma_colour_engine_check(1, NULL, 0);
    // Detail needs a reusable context even when the fitted overview uses
    // the separate reduced mosaic. Preserve a surrounding overview scope.
    const gboolean previous_reuse = g_reusable_preview;
    if (g_strcmp0(g_getenv("OMARAW_DETAIL_REUSE"), "0")) g_reusable_preview = TRUE;
    oma_preview_cache *cache = prepare_preview(imgid, original, uncropped, 0);
    g_reusable_preview = previous_reuse;
    if (preview_cancelled()) return OMA_ENGINE_CANCELLED;
    if (!cache) return -1;
    return render_region(cache, x, y, width, height, scale, hint, out, w, h);
}
int oma_engine_render_region(int imgid, int x, int y, int width, int height, double scale,
                             float **out, int *w, int *h) {
    return oma_engine_render_region_mode(imgid, 0, 0, x, y, width, height, scale, out, w, h);
}
static int render_preview(int imgid, int original, int uncropped, int max_w, int max_h, float **out, int *w, int *h) {
    if (out) *out = NULL;
    if (w) *w = 0;
    if (h) *h = 0;
    if (preview_cancelled()) return OMA_ENGINE_CANCELLED;
    int fw = 0, fh = 0;
    const dt_mipmap_cache_t *mips = darktable.mipmap_cache;
    // During a drag only the reduced context is brought up to date: it knows
    // the full size too, and doing both took longer than many tools.
    if (g_interactive_preview && g_reusable_preview && !original && !uncropped && g_reduced_previews && mips && !oma_engine_using_smart_preview(imgid)) {
        const oma_preview_cache *open = &g_previews[preview_slot(0, 0)];
        if (open->ready && open->imgid == imgid
            && (open->pipe.iwidth > (int)mips->max_width[DT_MIPMAP_F] || open->pipe.iheight > (int)mips->max_height[DT_MIPMAP_F]))
            prepare_preview(imgid, 5, 0, 1);
    }
    if (max_w <= 0 || max_h <= 0 || oma_engine_preview_dimensions(imgid, original, uncropped, &fw, &fh) || fw <= 0 || fh <= 0) return -1;
    const gboolean smart = oma_engine_using_smart_preview(imgid);
    oma_preview_cache *geometry = &g_previews[preview_slot(original, 0)];
    if (smart && geometry->ready) {
        fw = geometry->reference_width; fh = geometry->reference_height;
        max_w = MIN(max_w, geometry->pipe.processed_width);
        max_h = MIN(max_h, geometry->pipe.processed_height);
    }
    const double scale = fmin(1.0, fmin((double)MIN(max_w, 4096) / fw, (double)MIN(max_h, 4096) / fh));
    const int width = MAX(1, (int)floor(fw * scale)), height = MAX(1, (int)floor(fh * scale));
    char *overview_key = NULL;
    const gboolean ahead = original == PREVIEW_AHEAD;
    if (g_reusable_preview && !g_interactive_preview && (!original || ahead) && !uncropped && g_strcmp0(g_getenv("OMARAW_OVERVIEW_CACHE"), "0")) {
        // Preparing dimensions has verified source availability/identity,
        // synchronized history and checked the active external LUT files.
        const oma_preview_cache *cache = &g_previews[preview_slot(original, 0)];
        overview_key = g_strconcat(cache->key, ":", cache->resources_key, NULL);
        if (recall_overview(imgid, overview_key, width, height, out)) {
            *w = width; *h = height; g_free(overview_key); return 0;
        }
    }
    // A fitted overview of a source larger than the engine's reduced mosaic
    // renders from that mosaic instead: rawprepare, white balance, highlight
    // reconstruction and demosaic then run on a few megapixels. The full pipe
    // still answers dimensions, native detail tiles and exports. Convert the
    // original's physical scale with iscale; recomputing it from rounded
    // reduced crop dimensions moves edges and rotated images by a pixel.
    int result = -1;
    oma_preview_cache *full = &g_previews[preview_slot(original, 0)];
    oma_preview_cache *reduced = NULL;
    if (g_reduced_previews && !oma_engine_using_smart_preview(imgid) && full->ready && mips
        && (full->pipe.iwidth > (int)mips->max_width[DT_MIPMAP_F] || full->pipe.iheight > (int)mips->max_height[DT_MIPMAP_F])) {
        reduced = prepare_preview(imgid, g_interactive_preview && !original && !uncropped ? PREVIEW_DRAG : original, uncropped, 1);
        if (reduced && !(reduced->pipe.processed_width >= width && reduced->pipe.processed_height >= height)) reduced = NULL;
    }
    if (preview_cancelled()) { g_free(overview_key); return OMA_ENGINE_CANCELLED; }
    if (reduced) {
        const double reduced_scale = fmin(1.0, scale * reduced->pipe.iscale);
        oma_colour_engine_check(1, NULL, 0);
        result = render_region(reduced, 0, 0, width, height, reduced_scale, NULL, out, w, h);
        if (!result) ++g_preview_stats.reduced_renders;
        else if (result != OMA_ENGINE_CANCELLED) { g_error[0] = 0; result = -1; }
    }
    if (result && result != OMA_ENGINE_CANCELLED) {
        const double source_scale = smart ? fmin(1.0, scale * geometry->pipe.iscale) : scale;
        result = oma_engine_render_region_mode(imgid, original, uncropped, 0, 0,
                                              width, height, source_scale, out, w, h);
    }
    if (!result && overview_key && !preview_cancelled()) remember_overview(imgid, overview_key, *w, *h, *out);
    g_free(overview_key);
    return result;
}
int oma_engine_render_cached(int imgid, int max_w, int max_h, float **out, int *w, int *h) {
    if (!g_inited || !out || !w || !h || max_w <= 0 || max_h <= 0) {
        set_error("invalid cached render request", NULL); return -1;
    }
    *out = NULL; *w = *h = 0;
    g_reusable_preview = TRUE;
    const int result = render_preview(imgid, 0, 0, max_w, max_h, out, w, h);
    g_reusable_preview = FALSE;
    if (result == OMA_ENGINE_CANCELLED || preview_cancelled()) {
        free(*out); *out = NULL; *w = *h = 0;
        return OMA_ENGINE_CANCELLED;
    }
    if (!result) return 0;
    ++g_preview_stats.fallbacks;
    clear_preview_cache();
    return oma_engine_render(imgid, max_w, max_h, out, w, h);
}
// Makes the fitted overview of a photo that is likely to be opened next, for
// oma_engine_render_cached to find. The open photo keeps its own contexts and
// stays the last decoded source to be let go.
int oma_engine_render_ahead(int imgid, int max_w, int max_h) {
    if (!g_inited || max_w <= 0 || max_h <= 0) return -1;
    if (preview_cancelled()) return OMA_ENGINE_CANCELLED;
    if (oma_engine_using_smart_preview(imgid)) return 0;
    float *out = NULL; int w = 0, h = 0;
    g_reusable_preview = TRUE;
    const int result = render_preview(imgid, PREVIEW_AHEAD, 0, max_w, max_h, &out, &w, &h);
    g_reusable_preview = FALSE;
    free(out);
    clear_preview(&g_previews[preview_slot(PREVIEW_AHEAD, 0)]);
    clear_preview(&g_previews[preview_slot(PREVIEW_AHEAD, 1)]);
    if (g_dev_imgid >= 0 && g_dev_imgid != imgid) { note_source(g_dev_imgid); trim_sources(g_dev_imgid); }
    return preview_cancelled() ? OMA_ENGINE_CANCELLED : result;
}
void oma_engine_preview_stats(oma_preview_stats *stats) {
    if (!stats) return;
    *stats = g_preview_stats; stats->retained_bytes = stats->largest_context_bytes = stats->region_area_bytes = 0;
    stats->overview_entries = g_overviews.length;
    for (int i = 0; i < PREVIEW_SLOTS; ++i) {
        if (g_previews[i].ready) {
            stats->retained_bytes += g_previews[i].pipe.cache.allmem;
            stats->largest_context_bytes = MAX(stats->largest_context_bytes, g_previews[i].pipe.cache.allmem);
        }
        for (int area = 0; area < PREVIEW_AREAS; ++area) if (g_previews[i].areas[area].pixels)
            stats->region_area_bytes += (size_t)g_previews[i].areas[area].width * g_previews[i].areas[area].height * 4 * sizeof(float);
    }
}

static dt_iop_module_t *find_instance(const char *op, int priority);
static dt_masks_form_t *instance_group(dt_iop_module_t *m);
#define OMA_STACK_MAX 16
static int stack_members(dt_iop_module_t *anchor, dt_iop_module_t **out, int max);
static float entry_opacity(const dt_masks_point_group_t *pt);
static void entry_set_opacity(dt_masks_point_group_t *pt, float v);

// Extract the engine's final drawn/parametric/refined mask, then transform
// it through the same downstream geometry as the photo. The private context
// uses CURRENT history, never rewinds or writes the catalog.
static int render_local_mask(int imgid, const char *op, int priority, int channel, int max_w, int max_h,
                              float **out, int *w, int *h) {
    if (!out || !w || !h || max_w <= 0 || max_h <= 0) return -1;
    *out = NULL; *w = *h = 0;
    oma_preview_cache *cache = prepare_preview(imgid, 3, 0, 0);
    if (!cache) return -1;
    dt_dev_pixelpipe_iop_t *source = NULL, *last = NULL;
    for (GList *n = cache->pipe.nodes; n; n = n->next) {
        dt_dev_pixelpipe_iop_t *piece = n->data;
        if (!strcmp(piece->module->op, op) && piece->module->multi_priority == priority) source = piece;
        if (piece->enabled) last = piece;
    }
    if (!source || !last) { clear_preview(cache); set_error("local mask unavailable", NULL); return -1; }
    source->enabled = TRUE; // a disabled adjustment's mask can still be inspected
    cache->pipe.omaraw_range_priority = priority;
    cache->pipe.omaraw_range_channel = channel;
    dt_dev_pixelpipe_cache_flush(&cache->pipe);
    const double scale = MIN(1.0, MIN((double)max_w / cache->pipe.processed_width,
                                     (double)max_h / cache->pipe.processed_height));
    const int width = MAX(1, (int)floor(cache->pipe.processed_width * scale));
    const int height = MAX(1, (int)floor(cache->pipe.processed_height * scale));
    float *render = NULL; int rw = 0, rh = 0;
    int rc = render_region_direct(cache, 0, 0, width, height, scale, &render, &rw, &rh);
    free(render);
    if (!rc) {
        gboolean free_mask = FALSE;
        float *mask = dt_dev_get_raster_mask(last, source->module, channel < 0 ? BLEND_RASTER_ID : -100, NULL, &free_mask);
        if (mask) {
            float *coverage = malloc((size_t)rw * rh * 4 * sizeof(float));
            if (coverage) {
                for (size_t i = 0; i < (size_t)rw * rh; ++i) {
                    coverage[4*i] = coverage[4*i+1] = coverage[4*i+2] = CLAMP(mask[i], 0.f, 1.f);
                    coverage[4*i+3] = 1.f;
                }
                *out = coverage; *w = rw; *h = rh;
            } else rc = -1;
            if (free_mask) dt_free_align(mask);
        } else { set_error("local mask unavailable", NULL); rc = -1; }
    }
    clear_preview(cache);
    return rc;
}

int oma_engine_render_mask(int imgid, const char *op, int priority, int max_w, int max_h,
                           float **out, int *w, int *h) {
    return render_local_mask(imgid, op, priority, -1, max_w, max_h, out, w, h);
}
static int compare_samples(const void *a, const void *b) {
    const float aa = *(const float *)a, bb = *(const float *)b;
    return (aa > bb) - (aa < bb);
}
int oma_engine_pick_range_area(int imgid, int priority, int channel, float x, float y, float x2, float y2,
                               float *value, float *spread) {
    if (!value || !spread || channel < 0 || channel > 2 || !isfinite(x) || !isfinite(y)
        || !isfinite(x2) || !isfinite(y2)) return -1;
    float *samples = NULL; int w = 0, h = 0;
    if (render_local_mask(imgid, "exposure", priority, channel, 1024, 1024, &samples, &w, &h)) return -1;
    int left = CLAMP((int)(MIN(x,x2)*w), 0, w-1), right = CLAMP((int)(MAX(x,x2)*w), 0, w-1);
    int top = CLAMP((int)(MIN(y,y2)*h), 0, h-1), bottom = CLAMP((int)(MAX(y,y2)*h), 0, h-1);
    if (right-left < 4) { left = MAX(0,left-2); right = MIN(w-1,right+2); }
    if (bottom-top < 4) { top = MAX(0,top-2); bottom = MIN(h-1,bottom+2); }
    const int step = MAX(1, (MAX(right-left+1,bottom-top+1)+127)/128);
    float values[128*128];
    double sum = 0, sine = 0, cosine = 0; int count = 0;
    for (int iy = top; iy <= bottom; iy += step)
        for (int ix = left; ix <= right; ix += step) {
            const float v = samples[4*((size_t)iy*w+ix)];
            if (!isfinite(v)) continue;
            values[count++] = v; sum += v; sine += sin(v*2*M_PI); cosine += cos(v*2*M_PI);
        }
    if (!count) { free(samples); set_error("no usable colour samples", NULL); return -1; }
    *value = channel == 1 ? fmod(atan2(sine, cosine)/(2*M_PI)+1, 1) : sum/count;
    for (int i = 0; i < count; ++i) {
        float distance = fabsf(values[i] - *value);
        values[i] = channel == 1 ? MIN(distance, 1.f-distance) : distance;
    }
    qsort(values, count, sizeof(float), compare_samples);
    *spread = values[MIN(count-1, (int)(count*.9))];
    free(samples); return 0;
}
int oma_engine_pick_range(int imgid, int priority, int channel, float x, float y, float *value) {
    float spread = 0;
    return oma_engine_pick_range_area(imgid, priority, channel, x, y, x, y, value, &spread);
}

int oma_engine_render_original(int imgid, int max_w, int max_h, float **out, int *w, int *h) {
    return render_preview(imgid, 1, 0, max_w, max_h, out, w, h);
}

int oma_engine_format_available(const char *name) {
    return g_inited && dt_imageio_get_format_by_name(name) != NULL;
}

const char *oma_engine_format_extension(const char *name) {
    dt_imageio_module_format_t *format = g_inited ? dt_imageio_get_format_by_name(name) : NULL;
    if (!format) return "";
    dt_imageio_module_data_t *d = format->get_params(format);
    const char *ext = d ? format->extension(d) : "";
    static char buf[16];
    g_strlcpy(buf, ext ? ext : "", sizeof buf);
    if (d) format->free_params(format, d);
    return buf;
}

int oma_engine_export_jpeg(int imgid, const char *path, int max_w, int max_h, int quality) {
    char out[PATH_MAX];
    return oma_engine_export(imgid, path, "jpeg", max_w, max_h, quality, 8, out, sizeof out);
}

int oma_engine_export(int imgid, const char *path, const char *name, int max_w, int max_h, int quality, int bpp,
                      char *out_path, int out_len) {
    return oma_engine_export_meta(imgid, path, name, max_w, max_h, quality, bpp, -1, out_path, out_len);
}

int oma_engine_export_meta(int imgid, const char *path, const char *name, int max_w, int max_h, int quality, int bpp,
                           int meta_flags, char *out_path, int out_len) {
    return oma_engine_export_profile(imgid, path, name, max_w, max_h, quality, bpp, meta_flags, 0, NULL, 0, 0, out_path, out_len);
}

// All bridge calls are serialized on the engine worker. This adapter asks the
// pixelpipe for float linear Rec.709, then hands the real writer its own bit
// depth and target ICC. Disk storage and metadata policy stay engine-owned.
static struct {
    dt_imageio_module_format_t *format;
    int profile, intent;
    dt_colorspaces_color_profile_type_t type;
    const char *filename;
    void *source_icc, *target_icc;
    cmsUInt32Number source_size, target_size;
    const char *description;
    char *source_xmp;
    int meta, native_metadata;
    oma_export_hook_fn finish;
    void *finish_data;
    int interchange_ready;
} g_output;

static void colour_finish(float *pixels, int w, int h, int bpp, void *unused) {
    (void)unused;
    g_output.interchange_ready = !interchange_image(pixels, w, h);
    if (g_output.interchange_ready && g_output.finish)
        g_output.finish(pixels, w, h, bpp, g_output.finish_data);
}

static void *profile_bytes(cmsHPROFILE profile, cmsUInt32Number *size) {
    if (!profile || !cmsSaveProfileToMem(profile, NULL, size) || !*size) return NULL;
    void *bytes = malloc(*size);
    if (!bytes || !cmsSaveProfileToMem(profile, bytes, size)) { free(bytes); return NULL; }
    return bytes;
}

static int colour_write(dt_imageio_module_data_t *data, const char *filename, const void *in,
                         dt_colorspaces_color_profile_type_t over_type, const char *over_filename,
                         void *exif, int exif_len, dt_imgid_t imgid, int num, int total,
                         struct dt_dev_pixelpipe_t *pipe, const gboolean export_masks) {
    (void)over_type; (void)over_filename;
    if (oma_colour_engine_check(0, g_error, sizeof g_error)) return 1;
    if (!g_output.interchange_ready) {
        if (!g_error[0]) set_error("export interchange conversion was not completed", NULL);
        return 1;
    }
    float *pixels = (float *)in;
    const int depth = g_output.format->bpp(data);
    if (!pixels || data->width <= 0 || data->height <= 0 || (size_t)data->width > 268435456 / (size_t)data->height || (depth != 8 && depth != 16 && depth != 32)) {
        set_error("unsupported colour output bit depth", NULL); return 1;
    }
    if (oma_colour_output(pixels, data->width, data->height, g_output.profile,
                           g_output.source_icc, g_output.source_size, g_output.target_icc, g_output.target_size,
                           g_output.intent, g_error, sizeof g_error)) return 1;
    const size_t count = (size_t)data->width * data->height;
    // Quantise only after OCIO. Writing towards the start is safe because
    // the float source is larger than either integer destination.
    for (size_t i = 0; i < count; ++i) {
        for (int c = 0; c < 3; ++c) {
            const float v = isfinite(pixels[4*i+c]) ? pixels[4*i+c] : 0.f;
            if (depth == 8) ((uint8_t *)pixels)[4*i+c] = (uint8_t)roundf(CLAMP(v, 0.f, 1.f) * 255.f);
            else if (depth == 16) ((uint16_t *)pixels)[4*i+c] = (uint16_t)roundf(CLAMP(v, 0.f, 1.f) * 65535.f);
            else pixels[4*i+c] = v;
        }
        if (depth == 8) ((uint8_t *)pixels)[4*i+3] = 255;
        else if (depth == 16) ((uint16_t *)pixels)[4*i+3] = 65535;
        else pixels[4*i+3] = 1.f;
    }
    void *encoded_exif = NULL;
    char *encoded_xmp = NULL;
    if (g_output.native_metadata) {
        int size = 0;
        if (oma_export_metadata(exif, exif_len, g_output.source_xmp, g_output.meta, g_output.description,
                                &encoded_exif, &size, &encoded_xmp, g_error, sizeof g_error)) return 1;
        exif = encoded_exif; exif_len = size;
        g_set_export_xmp(encoded_xmp);
    }
    const int result = g_output.format->write_image(data, filename, pixels, g_output.type, g_output.filename,
                                                   exif, exif_len, imgid, num, total, pipe, export_masks);
    if (g_output.native_metadata) g_set_export_xmp(NULL);
    free(encoded_exif); free(encoded_xmp);
    return result;
}

int oma_engine_export_profile(int imgid, const char *path, const char *name, int max_w, int max_h, int quality, int bpp,
                              int meta_flags, int profile, const void *icc, int icc_size, int intent, char *out_path, int out_len) {
    return oma_engine_export_described(imgid, path, name, max_w, max_h, quality, bpp, meta_flags, profile, icc, icc_size,
                                       intent, NULL, out_path, out_len);
}

void oma_engine_set_export_hook(oma_export_hook_fn hook, void *data) {
    dt_omaraw_export_hook = hook;
    dt_omaraw_export_hook_data = data;
}

// Validate the entire table container before export, including cached profiles.
// A missing/truncated external profile must not silently export the plain image.
static int camera_tables_valid(const char *path) {
    FILE *f = g_fopen(path, "rb");
    if (!f) return 0;
    char magic[4]; uint32_t head[3]; float values[17];
    int ok = fread(magic, 1, 4, f) == 4 && !memcmp(magic, "OMPT", 4)
        && fread(head, 4, 3, f) == 3 && head[0] == 3 && head[1] >= 2 && head[1] <= 256
        && head[2] >= 2 && head[2] <= 65536 && fread(values, 4, 17, f) == 17;
    if (ok) {
        for (int i = 0; i < 17; ++i) ok = ok && isfinite(values[i]);
        ok = ok && values[0] > 0 && values[3] > values[2] && values[5] > 0 && values[7] < 0;
        const uint64_t expected = 84 + 12ULL * ((uint64_t)head[1] * head[1] * head[1] + head[2]);
        ok = ok && !fseek(f, 0, SEEK_END) && ftell(f) >= 0 && (uint64_t)ftell(f) == expected;
    }
    fclose(f); return ok;
}

int oma_engine_export_described(int imgid, const char *path, const char *name, int max_w, int max_h, int quality, int bpp,
                                int meta_flags, int profile, const void *icc, int icc_size, int intent,
                                const char *description_json, char *out_path, int out_len) {
    if (!g_inited) { set_error("engine not initialised", NULL); return -1; }
    if (!path || !*path || !name || !*name) { set_error("invalid export destination or format", NULL); return -1; }
    if (oma_engine_repair_check(imgid)) return -1;
    if (source_available(imgid)) return -1;
    if (oma_engine_using_smart_preview(imgid)) {
        set_error("Reconnect the original or its full offline copy to export; only a Smart Preview is available", NULL); return -1;
    }
    g_error[0] = 0;
    const uint64_t working_failures = oma_working_get_stats().failures;
    oma_param_info camera_stock = {0};
    oma_engine_param_get(imgid, "omarawprint", "stock", &camera_stock);
    if (camera_stock.found && camera_stock.enabled && camera_stock.value == 22) {
        char tables[1024] = {0};
        if (oma_engine_param_get_string(imgid, "omarawprint", "profile", tables, sizeof tables)
            || !camera_tables_valid(tables)) {
            set_error("Camera profile tables are missing or invalid; select or import the profile again before exporting", NULL);
            return -1;
        }
    }
    char dng_source[PATH_MAX]; gboolean dng_cache = FALSE;
    dt_image_full_path(imgid, dng_source, sizeof dng_source, &dng_cache);
    const char *dng_suffix = strrchr(dng_source, '.');
    if (dng_suffix && !g_ascii_strcasecmp(dng_suffix, ".dng")) {
        oma_dng_gain gain = {0};
        const int gain_status = oma_dng_gain_read(dng_source, &gain);
        oma_dng_gain_clear(&gain);
        if (gain_status < 0) { set_error("DNG profile gain metadata is malformed; export was stopped", NULL); return -1; }
    }
    oma_param_info creative = {0}, amount = {0};
    oma_engine_param_get(imgid, "omarawprofile", "look", &creative);
    oma_engine_param_get(imgid, "omarawprofile", "amount", &amount);
    if (creative.found && creative.enabled && creative.value == 7) {
        char resource[512] = {0}; oma_creative_data cube = {0};
        const int valid = oma_engine_param_get_string(imgid, "omarawprofile", "filepath", resource, sizeof resource) == 0
                          && oma_creative_read(resource, &cube);
        const int supported = !cube.enhanced || (oma_engine_is_scene_referred(imgid)>0 ? cube.scene : cube.output);
        oma_creative_clear(&cube);
        if (!supported) { set_error("Creative XMP profile does not support this photo type", NULL); return -1; }
        if (!valid) { set_error("Creative profile LUT is missing or invalid; import it again before exporting", NULL); return -1; }
    }
    oma_colour_engine_check(1, NULL, 0);
    if (profile < 0 || profile > 3 || intent < 0 || intent > 3) { set_error("invalid output colour settings", NULL); return -1; }
    const dt_colorspaces_color_profile_type_t types[] = {DT_COLORSPACE_SRGB, DT_COLORSPACE_ADOBERGB, DT_COLORSPACE_PROPHOTO_RGB, DT_COLORSPACE_FILE};
    const dt_colorspaces_color_profile_type_t output_type = types[profile];
    char profile_name[128] = {0};
    if (profile == 3) {
        if (!icc || icc_size <= 0) { set_error("missing output ICC profile", NULL); return -1; }
        gchar *hash = g_compute_checksum_for_data(G_CHECKSUM_SHA256, icc, icc_size);
        snprintf(profile_name, sizeof profile_name, "/omaraw-profiles/%s.icc", hash);
        g_free(hash);
        if (!dt_colorspaces_get_profile(DT_COLORSPACE_FILE, profile_name, DT_PROFILE_DIRECTION_OUT)) {
            cmsHPROFILE handle = cmsOpenProfileFromMem(icc, icc_size);
            if (!handle || cmsGetColorSpace(handle) != cmsSigRgbData) {
                if (handle) cmsCloseProfile(handle);
                set_error("output ICC must be a readable RGB profile", NULL); return -1;
            }
            dt_colorspaces_color_profile_t *p = calloc(1, sizeof(*p));
            if (!p) { cmsCloseProfile(handle); set_error("cannot allocate output profile", NULL); return -1; }
            p->type = DT_COLORSPACE_FILE;
            p->profile = handle;
            g_strlcpy(p->filename, profile_name, sizeof(p->filename));
            cmsGetProfileInfoASCII(handle, cmsInfoDescription, "en", "US", p->name, sizeof(p->name));
            p->in_pos = p->display_pos = p->display2_pos = p->category_pos = p->work_pos = -1;
            p->out_pos = 0;
            darktable.color_profiles->profiles = g_list_append(darktable.color_profiles->profiles, p);
        }
    }
    const dt_colorspaces_color_profile_t *selected_profile = dt_colorspaces_get_profile(output_type, profile_name, DT_PROFILE_DIRECTION_OUT);
    if (!selected_profile) {
        set_error("output profile is unavailable", NULL); return -1;
    }
    if (!cmsIsIntentSupported(selected_profile->profile, intent, LCMS_USED_AS_OUTPUT)) {
        set_error("the output profile does not support this rendering intent", NULL); return -1;
    }
    dt_imageio_module_format_t *format = dt_imageio_get_format_by_name(name);
    dt_imageio_module_storage_t *storage = dt_imageio_get_storage_by_name("disk");
    if (!format || !storage) { set_error("format %s or disk storage missing", name); return -1; }
    // Each format reads its options from conf when get_params runs.
    char key[128];
    snprintf(key, sizeof key, "plugins/imageio/format/%s/quality", name);
    dt_conf_set_int(key, quality);
    snprintf(key, sizeof key, "plugins/imageio/format/%s/bpp", name);
    dt_conf_set_int(key, bpp);
    if (!strcmp(name, "tiff")) dt_conf_set_int("plugins/imageio/format/tiff/compress", 1);
    if (!strcmp(name, "png")) dt_conf_set_int("plugins/imageio/format/png/compression", 5);
    // 0 = a unique name beside an existing file, 1 = replace it (disk.c).
    dt_conf_set_int("plugins/imageio/storage/disk/overwrite", g_export_overwrite ? 1 : 0);
    dt_imageio_module_data_t *fdata = format->get_params(format);
    dt_imageio_module_data_t *sdata = storage->get_params(storage);
    if (!fdata || !sdata) {
        if (fdata) format->free_params(format, fdata);
        if (sdata) storage->free_params(storage, sdata);
        set_error("cannot get export params", NULL); return -1;
    }
    // The disk storage's params begin with the filename template; darktable-cli
    // writes the target path straight into it, and so do we. The storage
    // appends the format's extension itself, so hand it the stem. Callers
    // pass stems, and a stem may hold dots ("2026.09.26 Holiday"): only the
    // format's own extension is taken off ("look.jpg" for a JPEG).
    const char *fext = format->extension(fdata);
    char *stem = g_strdup(path);
    char *dot = strrchr(stem, '.');
    if (dot && !strchr(dot, '/') && dot[1]
        && ((fext && !g_ascii_strcasecmp(dot + 1, fext)) || !g_ascii_strcasecmp(dot + 1, name)
            || (!strcmp(name, "jpeg") && !g_ascii_strcasecmp(dot + 1, "jpg")) || (!strcmp(name, "tiff") && !g_ascii_strcasecmp(dot + 1, "tif"))))
        *dot = 0;
    g_strlcpy((char *)sdata, stem, DT_MAX_PATH_FOR_PARAMS);
    // An existing file is replaced only when the caller asked for that;
    // otherwise the storage picks "name_01.ext", and the caller is told the
    // name it really wrote (the same search the storage makes).
    char written[PATH_MAX];
    snprintf(written, sizeof written, "%s.%s", stem, fext ? fext : name);
    if (!g_export_overwrite)
        for (int seq = 1; g_file_test(written, G_FILE_TEST_EXISTS) && seq < 10000; ++seq)
            snprintf(written, sizeof written, "%s_%.2d.%s", stem, seq, fext ? fext : name);
    g_free(stem);
    fdata->max_width = max_w;
    fdata->max_height = max_h;
    fdata->style[0] = 0;
    fdata->style_append = 1;
    GList *ids = g_list_append(NULL, GINT_TO_POINTER(imgid));
    if (storage->initialize_store)
        storage->initialize_store(storage, sdata, &format, &fdata, &ids, TRUE, FALSE);
    dt_export_metadata_t metadata;
    metadata.flags = meta_flags < 0 ? dt_lib_export_metadata_default_flags() : (uint32_t)meta_flags;
    metadata.list = NULL;
    memset(&g_output, 0, sizeof g_output);
    g_output.format = format; g_output.profile = profile; g_output.intent = intent;
    g_output.type = output_type; g_output.filename = profile_name;
    g_output.description = description_json;
    g_output.meta = metadata.flags;
    g_output.native_metadata = !strcmp(name, "avif") || !strcmp(name, "jpegxl");
    if (g_output.native_metadata) g_output.source_xmp = dt_exif_xmp_read_string(imgid);
    int interchange_size = 0;
    const void *interchange = oma_colour_interchange_profile(&interchange_size);
    if (interchange && interchange_size > 0) {
        g_output.source_icc = malloc(interchange_size);
        if (g_output.source_icc) {
            memcpy(g_output.source_icc, interchange, interchange_size);
            g_output.source_size = interchange_size;
        }
    }
    g_output.target_icc = profile_bytes(selected_profile->profile, &g_output.target_size);
    dt_imageio_module_format_t adapter = *format;
    adapter.bpp = mem_bpp; adapter.levels = mem_levels; adapter.write_image = colour_write;
    // The engine normally suppresses all AVIF/JXL metadata unless every
    // metadata flag is set. Our writer filters the packets before encoding,
    // so request the ordinary source EXIF path and apply the chosen policy.
    if (g_output.native_metadata) adapter.mime = metadata_mime;
    int res = 1;
    g_output.finish = dt_omaraw_export_hook;
    g_output.finish_data = dt_omaraw_export_hook_data;
    dt_omaraw_export_hook = colour_finish;
    dt_omaraw_export_hook_data = NULL;
    if (g_output.source_icc && g_output.target_icc)
        res = storage->store(storage, sdata, imgid, &adapter, fdata, 1, 1, g_export_full_resolution, FALSE, FALSE, 1.0, FALSE,
                              DT_COLORSPACE_LIN_REC709, NULL, DT_INTENT_RELATIVE_COLORIMETRIC, &metadata);
    else set_error("cannot read output colour profiles", NULL);
    dt_omaraw_export_hook = g_output.finish;
    dt_omaraw_export_hook_data = g_output.finish_data;
    free(g_output.source_icc); free(g_output.target_icc); g_free(g_output.source_xmp);
    memset(&g_output, 0, sizeof g_output);
    if (storage->finalize_store) storage->finalize_store(storage, sdata);
    if (out_path && out_len > 0) g_strlcpy(out_path, written, (size_t)out_len);
    storage->free_params(storage, sdata);
    format->free_params(format, fdata);
    g_list_free(ids);
    if (res && oma_working_get_stats().failures != working_failures)
        set_error("Not enough working memory or disk cache space. Free cache space or increase the cache allowance and retry.", NULL);
    if (res && !g_error[0]) set_error("export failed", NULL);
    return res ? -1 : 0;
}

