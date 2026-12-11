// ── lens profiles (lensfun) ─────────────────────────────────────────────
// The module matches lenses itself at pipe time from `camera`/`lens` (or
// the EXIF when they are empty); this mirrors that lookup so the panel
// can say what it found, and lists the database for a manual pick.
#include <lensfun.h>
static lfDatabase *g_lf = NULL;
static char **g_lens_names = NULL;
static int g_lens_count = 0, g_lens_imgid = -1;

static void cleanup_lens_cache(void) {
    for (int i = 0; i < g_lens_count; ++i) free(g_lens_names[i]);
    free(g_lens_names); g_lens_names = NULL; g_lens_count = 0; g_lens_imgid = -1;
    if (g_lf) { lf_db_destroy(g_lf); g_lf = NULL; }
}

// The same char[] field in the module's DEFAULT params: darktable fills
// `camera`/`lens` from its own match at load, so "overridden" means
// "differs from the default", not "non-empty".
static const char *char_array_default(dt_iop_module_t *m, const char *field) {
    if (!m || !m->so->get_f || !m->so->get_p) return NULL;
    dt_introspection_field_t *f = m->so->get_f(field);
    if (!f || f->header.type != DT_INTROSPECTION_TYPE_ARRAY || f->Array.type != DT_INTROSPECTION_TYPE_CHAR) return NULL;
    return (const char *)m->so->get_p(m->default_params, field);
}

static lfDatabase *lens_db(void) {
    if (g_lf) return g_lf;
    lfDatabase *db = lf_db_new();
    if (!db) { set_error("lensfun: no database object", NULL); return NULL; }
    if (lf_db_load(db) != LF_NO_ERROR) { lf_db_destroy(db); set_error("lensfun: database not found", NULL); return NULL; }
    g_lf = db;
    return db;
}

static const lfCamera *lens_camera_for(const char *maker, const char *model) {
    if (!model || !model[0]) return NULL;
    const lfCamera **cams = lf_db_find_cameras_ext(g_lf, maker && maker[0] ? maker : NULL, model, 0);
    const lfCamera *cam = cams ? cams[0] : NULL;
    lf_free(cams);
    return cam;
}

static void lens_trim_copy(char *out, int len, const char *a, const char *b) {
    // "Maker Model" with the maker dropped when the model already starts with it.
    const char *ma = a ? a : "", *mo = b ? b : "";
    if (ma[0] && g_ascii_strncasecmp(mo, ma, strlen(ma)) != 0) snprintf(out, (size_t)len, "%s %s", ma, mo);
    else snprintf(out, (size_t)len, "%s", mo);
}

int oma_engine_camera(int imgid, char *normalised, int nlen, char *exif, int elen) {
    if (normalised && nlen > 0) normalised[0] = 0;
    if (exif && elen > 0) exif[0] = 0;
    if (load(imgid)) return -1;
    const dt_image_t *img = &g_dev.image_storage;
    if (normalised && nlen > 0) {
        if (img->camera_makermodel[0]) snprintf(normalised, (size_t)nlen, "%s", img->camera_makermodel);
        else lens_trim_copy(normalised, nlen, img->camera_maker, img->camera_model);
    }
    if (exif && elen > 0) lens_trim_copy(exif, elen, img->exif_maker, img->exif_model);
    return 0;
}

int oma_engine_lens_info(int imgid, oma_lens_info *out) {
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module("lens");
    if (!m) return 0;
    out->found = 1;
    const dt_image_t *img = &g_dev.image_storage;
    lens_trim_copy(out->exif_camera, sizeof out->exif_camera, img->exif_maker, img->exif_model);
    snprintf(out->exif_lens, sizeof out->exif_lens, "%s", img->exif_lens);
    if (!lens_db()) return 0;
    int n = 0;
    const char *pcam = char_array_field(m, "camera", &n);
    const char *plens = char_array_field(m, "lens", &n);
    const char *pdef = char_array_default(m, "lens");
    const lfCamera *cam = NULL;
    if (pcam && pcam[0]) cam = lens_camera_for(NULL, pcam);
    if (!cam) cam = lens_camera_for(img->exif_maker, img->exif_model);
    if (cam) {
        out->camera_found = 1;
        lens_trim_copy(out->camera, sizeof out->camera, lf_mlstr_get(cam->Maker), lf_mlstr_get(cam->Model));
    }
    out->overridden = plens && strncmp(plens, pdef ? pdef : "", (size_t)n) != 0;
    const char *want = plens && plens[0] ? plens : img->exif_lens;
    if (want && want[0]) {
        const lfLens **ls = lf_db_find_lenses_hd(g_lf, cam, NULL, want, 0);
        if (ls && ls[0]) { out->lens_found = 1; snprintf(out->lens, sizeof out->lens, "%s", lf_mlstr_get(ls[0]->Model)); }
        lf_free(ls);
    }
    return 0;
}

static int lens_name_cmp(const void *a, const void *b) { return g_ascii_strcasecmp(*(char *const *)a, *(char *const *)b); }

static int lens_mount_ok(const lfLens *l, const lfCamera *cam, const lfMount *mount) {
    if (!cam || !cam->Mount || !l->Mounts) return 1;
    for (char **mt = l->Mounts; *mt; ++mt) {
        if (!strcmp(*mt, cam->Mount)) return 1;
        if (mount && mount->Compat) for (char **c = mount->Compat; *c; ++c) if (!strcmp(*mt, *c)) return 1;
    }
    return 0;
}

int oma_engine_lens_candidate_count(int imgid) {
    if (load(imgid)) return -1;
    if (!lens_db()) return -1;
    if (g_lens_imgid == imgid && g_lens_names) return g_lens_count;
    for (int i = 0; i < g_lens_count; ++i) free(g_lens_names[i]);
    free(g_lens_names); g_lens_names = NULL; g_lens_count = 0;
    const dt_image_t *img = &g_dev.image_storage;
    const lfCamera *cam = lens_camera_for(img->exif_maker, img->exif_model);
    const lfMount *mount = cam && cam->Mount ? lf_db_find_mount(g_lf, cam->Mount) : NULL;
    const lfLens *const *all = lf_db_get_lenses(g_lf);
    int n = 0;
    while (all && all[n]) ++n;
    g_lens_names = calloc((size_t)(n > 0 ? n : 1), sizeof(char *));
    if (!g_lens_names) { set_error("out of memory", NULL); return -1; }
    for (int i = 0; i < n; ++i) {
        const lfLens *l = all[i];
        if (!lens_mount_ok(l, cam, mount)) continue;
        // A lens made for a smaller sensor vignettes on this body: lensfun skips it too.
        if (cam && cam->CropFactor > 0 && l->CropFactor > cam->CropFactor * 1.01f) continue;
        const char *model = lf_mlstr_get(l->Model);
        if (!model || !model[0]) continue;
        char *copy = strdup(model);
        if (!copy) continue;
        g_lens_names[g_lens_count++] = copy;
    }
    qsort(g_lens_names, (size_t)g_lens_count, sizeof(char *), lens_name_cmp);
    // Drop repeats (variants of the same model share a name).
    int w = 0;
    for (int i = 0; i < g_lens_count; ++i) {
        if (w > 0 && !strcmp(g_lens_names[w - 1], g_lens_names[i])) { free(g_lens_names[i]); continue; }
        g_lens_names[w++] = g_lens_names[i];
    }
    g_lens_count = w;
    g_lens_imgid = imgid;
    return g_lens_count;
}

int oma_engine_lens_candidate(int imgid, int index, char *out, int len) {
    if (out && len > 0) out[0] = 0;
    if (g_lens_imgid != imgid && oma_engine_lens_candidate_count(imgid) < 0) return -1;
    if (index < 0 || index >= g_lens_count) { snprintf(g_error, sizeof g_error, "no lens %d", index); return -1; }
    if (out && len > 0) snprintf(out, (size_t)len, "%s", g_lens_names[index]);
    return 0;
}

int oma_engine_lens_override(int imgid, const char *lens) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module("lens");
    if (!m) { set_error("no lens module", NULL); return -1; }
    int n = 0;
    char *p = char_array_field(m, "lens", &n);
    if (!p) { set_error("no text field %s", "lens"); return -1; }
    const char *pdef = char_array_default(m, "lens");
    memset(p, 0, (size_t)n);
    if (lens && lens[0]) snprintf(p, (size_t)n, "%s", lens);
    else if (pdef) snprintf(p, (size_t)n, "%.*s", n, pdef);   // back to darktable's own match
    oma_add_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    // A named lens only means something to the database method; clearing
    // goes back to the module's default method as well.
    if (lens && lens[0]) return oma_engine_param_set(imgid, "lens", "method", 1.0f);
    const int *dm = m->so->get_p ? (const int *)m->so->get_p(m->default_params, "method") : NULL;
    return dm ? oma_engine_param_set(imgid, "lens", "method", (float)*dm) : 0;
}

// Discards every step above the end, as a new edit would, without adding one.
int oma_engine_history_truncate(int imgid) {
    if (load(imgid)) return -1;
    drop_redo_tail(&g_dev);
    dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

int oma_engine_history_set_end(int imgid, int end) {
    if (load(imgid)) return -1;
    const int n = (int)g_list_length(g_dev.history);
    if (end < 0) end = 0;
    if (end > n) end = n;
    dt_dev_pop_history_items_ext(&g_dev, end);
    dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

// The native bootstrap ends after its first run of built-in steps. Later
// edits may acquire built-in names too, so they are never part of the baseline.
static int bootstrap_history_end(void) {
    int start = 0, i = 0;
    gboolean in_run = FALSE;
    GList *l = g_dev.history;
    for (; l && i < g_dev.history_end; l = l->next, ++i) {
        const dt_dev_history_item_t *h = l->data;
        const gboolean builtin = g_str_has_prefix(h->multi_name, "_builtin_");
        if (!in_run && builtin && !strcmp(h->op_name, "rawprepare")) continue;
        if (builtin) { in_run = TRUE; start = i + 1; }
        else if (in_run) break;
    }
    // Keep the automatic first edit, just like Reset all: these steps are
    // written together immediately after the native bootstrap on first open.
    // Each module occurs once in that batch. Do not absorb a user's first
    // lens/noise/sharpening edit just because it immediately follows it.
    if (in_run && l && l->next && i + 1 < g_dev.history_end
        && !strcmp(((dt_dev_history_item_t *)l->data)->op_name, "demosaic")
        && !strcmp(((dt_dev_history_item_t *)l->next->data)->op_name, "denoiseprofile")) {
        start = i + 2; l = l->next->next;
        if (l && start < g_dev.history_end && !strcmp(((dt_dev_history_item_t *)l->data)->op_name, "lens")) { ++start; l = l->next; }
        // The batch finishes by storing the measured capture radius.
        if (l && start < g_dev.history_end) {
            const dt_dev_history_item_t *h = l->data;
            dt_iop_module_t *demosaic = find_module("demosaic");
            if (!strcmp(h->op_name, "demosaic") && demosaic && demosaic->so->get_p) {
                const gboolean *on = demosaic->so->get_p(h->params, "cs_enabled");
                const float *radius = demosaic->so->get_p(h->params, "cs_radius");
                if (h->enabled && on && *on && radius && *radius > 0) ++start;
            }
        }
    }
    return start;
}

int oma_engine_module_reset(int imgid, const char *op, const char *const *fields, int count) {
    if (count < 0 || (count && !fields) || load(imgid)) return -1;
    dt_iop_module_t *m = find_module(op);
    if (!m || !m->params) { set_error("no module %s", op); return -1; }
    const int end = g_dev.history_end;
    const gboolean was_on = m->enabled;
    dt_dev_pop_history_items_ext(&g_dev, bootstrap_history_end());
    void *baseline = g_memdup2(m->params, m->params_size);
    const gboolean baseline_on = m->enabled;
    const char *tones[] = {"sigmoid", "filmicrgb", "basecurve"};
    gboolean tone_on[3];
    for (int i = 0; i < 3; ++i) { dt_iop_module_t *tone = find_module(tones[i]); tone_on[i] = tone && tone->enabled; }
    dt_dev_pop_history_items_ext(&g_dev, end);
    void *next = g_memdup2(m->params, m->params_size);
    if (!count) memcpy(next, baseline, m->params_size);
    for (int i = 0; i < count; ++i) {
        dt_introspection_field_t *f = NULL;
        void *current = numeric_field(m, fields[i], &f);
        const ptrdiff_t offset = current ? (char *)current - (char *)m->params : -1;
        if (!f || offset < 0 || f->header.size <= 0 || offset + f->header.size > m->params_size) {
            g_free(next); g_free(baseline); set_error("cannot reset field %s", fields[i]); return -1;
        }
        memcpy((char *)next + offset, (char *)baseline + offset, f->header.size);
    }
    if (count && !strcmp(op, "ashift")) {
        // Perspective and rotation share the derived internal crop. Recompute
        // it after resetting either part, otherwise the old crop stays behind.
        oma_geometry_fn fn = geometry_function(m);
        oma_preview_cache *cache = prepare_preview(imgid, 0, 0, 0);
        dt_dev_pixelpipe_iop_t *piece = geometry_piece(cache);
        if (!piece || load(imgid)) { g_free(next); g_free(baseline); return geometry_error(1); }
        m = find_module(op);
        fn = geometry_function(m);
        const int *mode = m && m->so->get_p ? m->so->get_p(next, "cropmode") : NULL;
        if (!m || !fn || !mode || fn(next, piece->buf_in.width, piece->buf_in.height,
            NULL, 0, 0, 0, CLAMP(*mode, 0, 2), NULL, 0)) {
            g_free(next); g_free(baseline); return geometry_error(1);
        }
    }
    // A shared module remains on while its other tool still has an effect.
    gboolean on = !count || !memcmp(next, baseline, m->params_size) ? baseline_on : m->enabled;
    // Reset a parked mapper's settings without enabling a second mapper.
    if (!was_on && (!strcmp(op, "sigmoid") || !strcmp(op, "filmicrgb") || !strcmp(op, "basecurve"))) {
        for (int i = 0; i < 3; ++i) {
            dt_iop_module_t *tone = find_module(tones[i]);
            if (tone && tone != m && tone->enabled) on = FALSE;
        }
    }
    const gboolean changed = m->enabled != on || memcmp(m->params, next, m->params_size);
    if (changed) {
        memcpy(m->params, next, m->params_size); m->enabled = on;
        ++g_dev.focus_hash; g_new_step = TRUE;
        oma_add_history_item(&g_dev, m, on, TRUE);
    }
    g_free(next); g_free(baseline);
    // Resetting an alternative tone mapper restores the normal mapper it
    // parked, keeping that mapper's own settings. A print keeps owning tone.
    gboolean tones_active = FALSE;
    for (int i = 0; i < 3; ++i) { dt_iop_module_t *tone = find_module(tones[i]); tones_active |= tone && tone->enabled; }
    dt_iop_module_t *print = find_module("omarawprint");
    if (was_on && !on && !tones_active && !(print && print->enabled)
        && (!strcmp(op, "sigmoid") || !strcmp(op, "filmicrgb") || !strcmp(op, "basecurve"))) {
        for (int i = 0; i < 3; ++i) if (tone_on[i]) {
            dt_iop_module_t *tone = find_module(tones[i]);
            tone->enabled = TRUE; g_new_step = TRUE; ++g_dev.focus_hash;
            oma_add_history_item(&g_dev, tone, TRUE, TRUE);
        }
    }
    if (changed) dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

// Preset state belongs to a history prefix, never just a numeric cursor.
// Keeping this in the native catalogue gives backups and variants the same
// semantics as the edit itself, without path-keyed application caches.
static int preset_schema(void) {
    return sqlite3_exec(dt_database_get(darktable.db),
        "CREATE TABLE IF NOT EXISTS main.omaraw_preset_state"
        " (imgid INTEGER NOT NULL, history_end INTEGER NOT NULL, signature TEXT NOT NULL,"
        " state TEXT NOT NULL, PRIMARY KEY(imgid,history_end));"
        "CREATE TRIGGER IF NOT EXISTS main.omaraw_preset_state_remove AFTER DELETE ON main.images BEGIN"
        " DELETE FROM omaraw_preset_state WHERE imgid=OLD.id; END;",
        NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
}
static char *preset_signature(int imgid, int end) {
    GChecksum *hash = g_checksum_new(G_CHECKSUM_SHA256);
    const char *queries[] = {
        "SELECT * FROM main.history WHERE imgid=?1 AND num<?2 ORDER BY num",
        "SELECT * FROM main.masks_history WHERE imgid=?1 AND num<?2 ORDER BY num,formid"
    };
    for (int i = 0; i < 2; ++i) {
        sqlite3_stmt *stmt = NULL;
        if (sqlite3_prepare_v2(dt_database_get(darktable.db), queries[i], -1, &stmt, NULL) != SQLITE_OK) {
            g_checksum_free(hash); return NULL;
        }
        sqlite3_bind_int(stmt, 1, imgid); sqlite3_bind_int(stmt, 2, end);
        int rc;
        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            for (int c = 0; c < sqlite3_column_count(stmt); ++c) {
                const char *name = sqlite3_column_name(stmt, c);
                if (!strcmp(name, "imgid")) continue; // variants have the same history
                const int type = sqlite3_column_type(stmt, c);
                const void *bytes = sqlite3_column_blob(stmt, c);
                const int size = sqlite3_column_bytes(stmt, c);
                char frame[128];
                const int n = snprintf(frame, sizeof frame, "%d:%s:%d:%d:", i, name, type, size);
                g_checksum_update(hash, (const guchar *)frame, n);
                if (size) g_checksum_update(hash, bytes, size);
            }
        }
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) { g_checksum_free(hash); return NULL; }
    }
    char *out = g_strdup(g_checksum_get_string(hash)); g_checksum_free(hash); return out;
}
int oma_engine_preset_state_get(int imgid, char **json) {
    if (!json) return -1;
    *json = NULL;
    if (load(imgid) || preset_schema()) return -1;
    dt_dev_write_history(&g_dev);
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(dt_database_get(darktable.db),
        "SELECT history_end,signature,state FROM main.omaraw_preset_state"
        " WHERE imgid=?1 AND history_end<=?2 ORDER BY history_end DESC", -1, &stmt, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_int(stmt,1,imgid); sqlite3_bind_int(stmt,2,g_dev.history_end);
    int rc;
    while ((rc=sqlite3_step(stmt)) == SQLITE_ROW) {
        char *signature=preset_signature(imgid,sqlite3_column_int(stmt,0));
        const gboolean match=signature && !g_strcmp0(signature,(const char *)sqlite3_column_text(stmt,1));
        g_free(signature);
        if (match) { *json=g_strdup((const char *)sqlite3_column_text(stmt,2)); break; }
    }
    sqlite3_finalize(stmt);
    return *json ? 1 : rc==SQLITE_DONE ? 0 : -1;
}
static int preset_state_insert(int imgid, int end, const char *json) {
    char *signature=preset_signature(imgid,end);
    if (!signature) return SQLITE_ERROR;
    sqlite3_stmt *stmt=NULL;
    int rc=sqlite3_prepare_v2(dt_database_get(darktable.db),
        "INSERT OR REPLACE INTO main.omaraw_preset_state VALUES(?1,?2,?3,?4)",-1,&stmt,NULL);
    if (rc==SQLITE_OK) {
        sqlite3_bind_int(stmt,1,imgid); sqlite3_bind_int(stmt,2,end);
        sqlite3_bind_text(stmt,3,signature,-1,SQLITE_TRANSIENT); sqlite3_bind_text(stmt,4,json,-1,SQLITE_TRANSIENT);
        rc=sqlite3_step(stmt);
    }
    sqlite3_finalize(stmt); g_free(signature);
    return rc==SQLITE_DONE ? SQLITE_OK : rc;
}
int oma_engine_preset_state_put(int imgid, int from_end, const char *json, const char *transition_json) {
    if (!json || !transition_json || strlen(json)>16*1024*1024 || strlen(transition_json)>16*1024*1024
        || load(imgid) || preset_schema()) return -1;
    dt_dev_write_history(&g_dev);
    if (from_end<0 || from_end>g_dev.history_end) return -1;
    sqlite3 *db=dt_database_get(darktable.db);
    if (sqlite3_exec(db,"SAVEPOINT omaraw_preset_save",NULL,NULL,NULL)!=SQLITE_OK) return -1;
    char *sql=sqlite3_mprintf("DELETE FROM main.omaraw_preset_state WHERE imgid=%d AND history_end>%d",imgid,from_end);
    int rc=sqlite3_exec(db,sql,NULL,NULL,NULL); sqlite3_free(sql);
    // A History click can land between the first write and the final preset.
    // Its baseline restores the union of the old and new preset's tools.
    if (rc==SQLITE_OK && from_end+1<g_dev.history_end)
        rc=preset_state_insert(imgid,from_end+1,transition_json);
    if (rc==SQLITE_OK) rc=preset_state_insert(imgid,g_dev.history_end,json);
    if (rc==SQLITE_OK && sqlite3_exec(db,"RELEASE omaraw_preset_save",NULL,NULL,NULL)==SQLITE_OK) return 0;
    set_error("could not save preset state: %s",sqlite3_errmsg(db));
    sqlite3_exec(db,"ROLLBACK TO omaraw_preset_save; RELEASE omaraw_preset_save",NULL,NULL,NULL);
    return -1;
}

// Keep the import baseline separately so Reset can restore it after Original
// has discarded the edit/redo history. Full resets clear preset ownership too.
int oma_engine_history_reset(int imgid, int to_start) {
    if (load(imgid) || preset_schema()) return -1;
    dt_dev_write_history(&g_dev);
    const int end = g_dev.history_end;
    // A reset from an earlier history position must still find the complete
    // import baseline, including an automatic first edit above that position.
    g_dev.history_end = g_list_length(g_dev.history);
    const int start = bootstrap_history_end();
    g_dev.history_end = end;
    sqlite3 *db = dt_database_get(darktable.db);
    if (sqlite3_exec(db,
        "CREATE TABLE IF NOT EXISTS main.omaraw_import_baselines (imgid INTEGER PRIMARY KEY, history_end INTEGER);"
        "CREATE TABLE IF NOT EXISTS main.omaraw_import_history AS SELECT * FROM main.history WHERE 0;"
        "CREATE INDEX IF NOT EXISTS main.omaraw_import_history_imgid ON omaraw_import_history(imgid);"
        "CREATE TRIGGER IF NOT EXISTS main.omaraw_import_baseline_remove AFTER DELETE ON main.images BEGIN"
        " DELETE FROM omaraw_import_history WHERE imgid=OLD.id;"
        " DELETE FROM omaraw_import_baselines WHERE imgid=OLD.id; END;"
        "SAVEPOINT omaraw_history_reset", NULL, NULL, NULL) != SQLITE_OK) {
        set_error("could not prepare history reset: %s", sqlite3_errmsg(db)); return -1;
    }
    char *sql = sqlite3_mprintf(
        "INSERT INTO main.omaraw_import_history SELECT * FROM main.history WHERE imgid=%d AND num<%d"
        " AND NOT EXISTS(SELECT 1 FROM main.omaraw_import_baselines WHERE imgid=%d);"
        "INSERT OR IGNORE INTO main.omaraw_import_baselines VALUES(%d,%d);"
        "DELETE FROM main.history WHERE imgid=%d;"
        "DELETE FROM main.masks_history WHERE imgid=%d;"
        "DELETE FROM main.omaraw_preset_state WHERE imgid=%d;"
        "INSERT INTO main.history SELECT * FROM main.omaraw_import_history WHERE imgid=%d AND %d;"
        "UPDATE main.images SET history_end=CASE WHEN %d THEN"
        " (SELECT history_end FROM main.omaraw_import_baselines WHERE imgid=%d) ELSE 0 END WHERE id=%d;",
        imgid, start, imgid, imgid, start, imgid, imgid, imgid, imgid, !!to_start, !!to_start, imgid, imgid);
    int rc = sqlite3_exec(db, sql, NULL, NULL, NULL); sqlite3_free(sql);
    if (rc == SQLITE_OK) rc = sqlite3_exec(db, "RELEASE omaraw_history_reset", NULL, NULL, NULL);
    if (rc != SQLITE_OK) {
        set_error("could not reset history: %s", sqlite3_errmsg(db));
        sqlite3_exec(db, "ROLLBACK TO omaraw_history_reset; RELEASE omaraw_history_reset", NULL, NULL, NULL);
        return -1;
    }
    // Reload reinstates only the required native default steps for Original.
    // No discarded edit, mask or redo row remains. Publish the resulting hash
    // and history cursor for export, sidecars and subsequent application runs.
    reload();
    dt_dev_write_history(&g_dev);
    clear_overviews(imgid);
    g_new_step = TRUE;
    return 0;
}

