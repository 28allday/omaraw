// ── local adjustments ───────────────────────────────────────────────────
// A fresh instance made headlessly comes with ZEROED default params:
// nothing reloads them for the image the way the base module's were. For
// exposure that happens to be sane; for colour balance it means a grey
// fulcrum of 0 and a black render inside the mask. The base module's
// defaults are the ones darktable prepared, so the instance adopts them.
static void adopt_defaults(dt_iop_module_t *m, const dt_iop_module_t *base) {
    if (!m->default_params || !base->default_params || m->params_size != base->params_size) return;
    memcpy(m->default_params, base->default_params, base->params_size);
    memcpy(m->params, base->default_params, base->params_size);
}

static dt_iop_module_t *find_instance(const char *op, int priority) {
    for (GList *l = g_dev.iop; l; l = g_list_next(l)) {
        dt_iop_module_t *m = (dt_iop_module_t *)l->data;
        if (!strcmp(m->op, op) && m->multi_priority == priority) return m;
    }
    return NULL;
}

// The drawn shape behind an instance's mask group, or NULL.
static dt_masks_form_t *instance_shape(dt_iop_module_t *m, dt_masks_form_t **group) {
    if (group) *group = NULL;
    if (!m->blend_params || !m->blend_params->mask_id) return NULL;
    dt_masks_form_t *grp = dt_masks_get_from_id(&g_dev, m->blend_params->mask_id);
    if (!grp || !(grp->type & DT_MASKS_GROUP) || !grp->points) return NULL;
    if (group) *group = grp;
    dt_masks_point_group_t *pt = (dt_masks_point_group_t *)grp->points->data;
    return dt_masks_get_from_id(&g_dev, pt->formid);
}

// A local exists in the picture only once a step at or below the history end
// made it and while it has its mask: Undo past its creation leaves the
// instance in the engine, off, and Reset (to a look it was not part of)
// returns its blending to the default, without a mask. Neither is listed;
// a full reset discards the old local history and masks.
static gboolean in_active_history(const dt_iop_module_t *m) {
    if (!m->blend_params || !m->blend_params->mask_id) return FALSE;
    int i = 0;
    for (GList *l = g_dev.history; l && i < g_dev.history_end; l = l->next, ++i)
        if (((dt_dev_history_item_t *)l->data)->module == m) return TRUE;
    return FALSE;
}

int oma_engine_local_count(int imgid, const char *op) {
    if (load(imgid)) return -1;
    int n = 0;
    for (GList *l = g_dev.iop; l; l = g_list_next(l)) {
        dt_iop_module_t *m = (dt_iop_module_t *)l->data;
        if (!strcmp(m->op, op) && m->multi_priority > 0 && in_active_history(m)) ++n;
    }
    return n;
}

int oma_engine_local_get(int imgid, const char *op, int index, oma_local_info *info) {
    memset(info, 0, sizeof *info);
    if (load(imgid)) return -1;
    // Oldest first = ascending priority; the base (0) is not a local.
    int best = 0;
    dt_iop_module_t *pick = NULL;
    for (int want = 0; want <= index; ++want) {
        int lowest = 0x7fffffff; dt_iop_module_t *cand = NULL;
        for (GList *l = g_dev.iop; l; l = g_list_next(l)) {
            dt_iop_module_t *m = (dt_iop_module_t *)l->data;
            if (strcmp(m->op, op) || m->multi_priority <= best || !in_active_history(m)) continue;
            if (m->multi_priority < lowest) { lowest = m->multi_priority; cand = m; }
        }
        if (!cand) return -1;
        best = lowest; pick = cand;
    }
    info->found = 1;
    info->priority = pick->multi_priority;
    info->enabled = pick->enabled;
    snprintf(info->name, sizeof info->name, "%s", pick->multi_name);
    dt_masks_form_t *grp = NULL;
    dt_masks_form_t *form = instance_shape(pick, &grp);
    if (getenv("OMARAW_LOCAL_DEBUG"))
        fprintf(stderr, "[local] %s/%d mask_mode=%u mask_id=%d forms=%u grp=%p form=%p type=%d hist=%u end=%d\n", pick->op, pick->multi_priority,
                pick->blend_params ? pick->blend_params->mask_mode : 0u, pick->blend_params ? (int)pick->blend_params->mask_id : -1,
                g_list_length(g_dev.forms), (void *)grp, (void *)form, form ? (int)form->type : -1, g_list_length(g_dev.history), g_dev.history_end);
    info->opacity = grp && grp->points ? entry_opacity((dt_masks_point_group_t *)grp->points->data) : 1.f;
    info->shapes = grp ? (int)g_list_length(grp->points) : 0;
    if (!form) return 0;
    if (form->type & DT_MASKS_CIRCLE && form->points) {
        dt_masks_point_circle_t *c = (dt_masks_point_circle_t *)form->points->data;
        info->shape = 1; info->cx = c->center[0]; info->cy = c->center[1]; info->radius = c->radius; info->border = c->border;
    } else if (form->type & DT_MASKS_GRADIENT && form->points) {
        dt_masks_point_gradient_t *g = (dt_masks_point_gradient_t *)form->points->data;
        info->shape = 2; info->cx = g->anchor[0]; info->cy = g->anchor[1]; info->rotation = g->rotation; info->compression = g->compression;
    } else if (form->type & DT_MASKS_PATH && form->points) {
        const dt_masks_point_path_t *p = form->points->data;
        info->shape = OMA_SHAPE_PATH; info->cx = p->corner[0]; info->cy = p->corner[1]; info->border = p->border[0];
    }
    return 0;
}

static void fill_shape(dt_masks_form_t *form, int shape, float cx, float cy, float a, float b, float rotation) {
    if (!form) return;
    if (!isfinite(cx)) cx = 0.5f;
    if (!isfinite(cy)) cy = 0.5f;
    if (!isfinite(a)) a = 0.1f;
    if (!isfinite(b)) b = 0.05f;
    if (!isfinite(rotation)) rotation = 0.f;
    if (shape == 1) {
        dt_masks_point_circle_t *c = form->points ? (dt_masks_point_circle_t *)form->points->data : calloc(1, sizeof(dt_masks_point_circle_t));
        if (!c) return;
        // A border of exactly 0 leaves darktable with no falloff to build and
        // the mask comes out empty — the module then looks switched off. The
        // Feather slider reaches 0, so hold it just above, as for paths.
        // The former .002 floor forced a 10px feather on a 5000px short side.
        c->center[0] = cx; c->center[1] = cy; c->radius = fmaxf(0.005f, a); c->border = fmaxf(0.0001f, b);
        if (!form->points) form->points = g_list_append(form->points, c);
    } else {
        dt_masks_point_gradient_t *g = form->points ? (dt_masks_point_gradient_t *)form->points->data : calloc(1, sizeof(dt_masks_point_gradient_t));
        if (!g) return;
        g->anchor[0] = cx; g->anchor[1] = cy; g->rotation = rotation; g->compression = fminf(1.f, fmaxf(0.001f, a));
        g->steepness = 0.f; g->curvature = 0.f; g->state = DT_MASKS_GRADIENT_STATE_SIGMOIDAL;
        if (!form->points) form->points = g_list_append(form->points, g);
    }
}

static int local_add_form(int imgid, const char *op, int shape, float cx, float cy, float a, float b, float rotation, dt_masks_form_t *drawn) {
    if (load(imgid)) { if (drawn) dt_masks_free_form(drawn); return -1; }
    dt_iop_module_t *base = find_instance(op, 0);
    if (!base) base = find_module(op);
    if (!base) { if (drawn) dt_masks_free_form(drawn); set_error("no module %s", op); return -1; }
    dt_iop_module_t *m = dt_dev_module_duplicate_ext(&g_dev, base, TRUE);
    if (!m) { if (drawn) dt_masks_free_form(drawn); set_error("could not add an instance of %s", op); return -1; }
    adopt_defaults(m, base);
    // A new mask starts neutral. The main exposure module's defaults for a
    // RAW carry the scene-referred +0.7 EV and the camera's exposure-bias
    // compensation; copied into a mask they brightened its area the moment
    // it was added. Its defaults are neutral too, so a reset lands here.
    if(!strcmp(op, "exposure") && m->so->get_p)
    {
        void *const blocks[2] = { m->params, m->default_params };
        for(int k = 0; k < 2; k++)
        {
            if(!blocks[k]) continue;
            float *ev = m->so->get_p(blocks[k], "exposure"), *black = m->so->get_p(blocks[k], "black");
            gboolean *bias = m->so->get_p(blocks[k], "compensate_exposure_bias"), *hilite = m->so->get_p(blocks[k], "compensate_hilite_pres");
            if(ev) *ev = 0.f;
            if(black) *black = 0.f;
            if(bias) *bias = FALSE;
            if(hilite) *hilite = FALSE;
        }
    }
    const int n = oma_engine_local_count(imgid, op);
    snprintf(m->multi_name, sizeof m->multi_name, "%s %d", shape == 1 ? "Radial" : shape == OMA_SHAPE_PATH ? "Pen" : "Gradient", shape == OMA_SHAPE_PATH ? n + 1 : n);
    m->multi_name_hand_edited = TRUE;
    // The shape, then a group that carries it for this instance.
    dt_masks_form_t *form = drawn ? drawn : dt_masks_create(shape == 1 ? DT_MASKS_CIRCLE : DT_MASKS_GRADIENT);
    if (!drawn) fill_shape(form, shape, cx, cy, a, b, rotation);
    if (form->functions && form->functions->set_form_name) form->functions->set_form_name(form, (size_t)g_list_length(g_dev.forms) + 1);
    if (form->type & DT_MASKS_PATH) snprintf(form->name, sizeof form->name, "Pen shape");
    g_dev.forms = g_list_append(g_dev.forms, form);
    dt_masks_form_t *grp = dt_masks_create(DT_MASKS_GROUP);
    snprintf(grp->name, sizeof grp->name, "grp %s", m->multi_name);
    g_dev.forms = g_list_append(g_dev.forms, grp);
    dt_masks_point_group_t *pt = calloc(1, sizeof(dt_masks_point_group_t));
    pt->formid = form->formid; pt->parentid = grp->formid; pt->state = DT_MASKS_STATE_SHOW | DT_MASKS_STATE_USE; pt->opacity = 1.f;
    grp->points = g_list_append(grp->points, pt);
    m->blend_params->mask_id = grp->formid;
    m->blend_params->mask_mode = DEVELOP_MASK_ENABLED | DEVELOP_MASK_MASK;
    oma_add_masks_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    const int priority = m->multi_priority;
    reload();
    return priority;
}

int oma_engine_local_add(int imgid, const char *op, int shape, float cx, float cy, float a, float b, float rotation) {
    return local_add_form(imgid, op, shape, cx, cy, a, b, rotation, NULL);
}

int oma_engine_local_set_mask(int imgid, const char *op, int priority, float cx, float cy, float a, float b, float rotation, float opacity) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m) { set_error("no such instance of %s", op); return -1; }
    dt_masks_form_t *grp = NULL;
    dt_masks_form_t *form = instance_shape(m, &grp);
    if (!form || !grp) { set_error("instance has no drawn mask", NULL); return -1; }
    if (!(form->type & (DT_MASKS_CIRCLE | DT_MASKS_GRADIENT))) {
        set_error("use the shape editor for this mask", NULL); return -1;
    }
    fill_shape(form, form->type & DT_MASKS_CIRCLE ? 1 : 2, cx, cy, a, b, rotation);
    entry_set_opacity((dt_masks_point_group_t *)grp->points->data, opacity);
    oma_add_masks_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

// Drops a module instance: its history items go, the end pointer
// follows, then the module itself.
static void drop_instance(dt_iop_module_t *m) {
    GList *elem = g_dev.history;
    int pos = 0;
    while (elem) {
        GList *next = g_list_next(elem);
        dt_dev_history_item_t *h = (dt_dev_history_item_t *)elem->data;
        if (h->module == m) {
            dt_dev_free_history_item(h);
            g_dev.history = g_list_delete_link(g_dev.history, elem);
            if (pos < g_dev.history_end) g_dev.history_end--;
        } else ++pos;
        elem = next;
    }
    g_dev.iop = g_list_remove(g_dev.iop, m);
    dt_iop_cleanup_module(m);
    free(m);
}

// Removing a local is a History step like any other, so Undo brings it
// back: the local and the tools riding on its mask go off and let go of
// the mask (their blending returns to the default), which is what takes a
// local off the list (in_active_history). Nothing is deleted; the
// instances stay in the engine, off, and cost no rendering.
static void retire_instance(dt_iop_module_t *m) {
    m->enabled = FALSE;
    if (m->blend_params && m->default_blendop_params)
        memcpy(m->blend_params, m->default_blendop_params, sizeof(dt_develop_blend_params_t));
    ++g_dev.focus_hash;
    g_new_step = TRUE;
    oma_add_history_item(&g_dev, m, FALSE, TRUE);
}

int oma_engine_local_remove(int imgid, const char *op, int priority) {
    if (load(imgid) || priority <= 0) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m) { set_error("no such instance of %s", op); return -1; }
    // The stack goes with the local; its members are found by the mask, so
    // they are listed before the anchor lets go of it.
    dt_iop_module_t *members[OMA_STACK_MAX];
    const int n = stack_members(m, members, OMA_STACK_MAX);
    for (int i = 0; i < n; ++i) retire_instance(members[i]);
    retire_instance(m);
    dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

// ── shapes inside one local's mask group ────────────────────────────────
// The group that carries an instance's drawn shapes, or NULL.
// The group is found by id whatever the MASK bit says: a range-only local
// keeps an EMPTY group, so the id still ties its stack members to it.
static dt_masks_form_t *instance_group(dt_iop_module_t *m) {
    if (!m->blend_params || !m->blend_params->mask_id) return NULL;
    dt_masks_form_t *grp = dt_masks_get_from_id(&g_dev, m->blend_params->mask_id);
    if (!grp || !(grp->type & DT_MASKS_GROUP)) return NULL;
    return grp;
}

// Modules riding on `anchor`'s mask: any other instance (priority > 0)
// whose blend params point at the same group.
static int stack_members(dt_iop_module_t *anchor, dt_iop_module_t **out, int max) {
    int n = 0;
    if (!anchor->blend_params || !anchor->blend_params->mask_id) return 0;
    for (GList *l = g_dev.iop; l && n < max; l = g_list_next(l)) {
        dt_iop_module_t *o = (dt_iop_module_t *)l->data;
        if (o == anchor || o->multi_priority <= 0 || !o->blend_params) continue;
        if (o->blend_params->mask_id == anchor->blend_params->mask_id) out[n++] = o;
    }
    return n;
}

// The drawn half of the mask is on while the group holds a shape; the
// anchor and every member agree.
static void sync_mask_mode(dt_iop_module_t *anchor) {
    dt_masks_form_t *grp = instance_group(anchor);
    const int drawn = grp && grp->points;
    dt_iop_module_t *mods[OMA_STACK_MAX + 1]; mods[0] = anchor;
    const int n = 1 + stack_members(anchor, mods + 1, OMA_STACK_MAX);
    for (int i = 0; i < n; ++i) {
        if (drawn) mods[i]->blend_params->mask_mode |= DEVELOP_MASK_ENABLED | DEVELOP_MASK_MASK;
        else mods[i]->blend_params->mask_mode &= ~DEVELOP_MASK_MASK;
    }
}

// The group entry at `index` and, through `form`, the shape it points at.
static dt_masks_point_group_t *group_entry(dt_masks_form_t *grp, int index, dt_masks_form_t **form) {
    if (form) *form = NULL;
    if (!grp) return NULL;
    GList *l = g_list_nth(grp->points, index);
    if (!l) return NULL;
    dt_masks_point_group_t *pt = (dt_masks_point_group_t *)l->data;
    if (form) *form = dt_masks_get_from_id(&g_dev, pt->formid);
    return pt;
}

// ── bypass bookkeeping ──────────────────────────────────────────────────
// darktable has no switch on a group entry, and the pixelpipe combines
// every entry it finds. A bypassed shape therefore stays in the group but
// is made a no-op: its operator reads as a union and its opacity goes
// negative, since max(buffer, negative) leaves the buffer alone. The real
// operator lives in bits 8..12 of the state (darktable uses 0..7) for every
// entry, and the real opacity of a bypassed one is -(opacity + 1). The low
// operator bits are derived from that truth by normalize_group(): a
// bypassed entry, and the first live entry (nothing under it), are unions.
// The pinned engine patch initializes group destinations to an empty mask
// before any union, including groups whose shapes are all bypassed.
#define OMA_STASH_SHIFT 5
#define OMA_STASH_MASK  (DT_MASKS_STATE_OP << OMA_STASH_SHIFT)
#define OMA_STATE_BYPASS (1 << 13)

static int op_bits_to_combine(int bits) {
    if (bits & DT_MASKS_STATE_INTERSECTION) return OMA_MASK_INTERSECT;
    if (bits & DT_MASKS_STATE_DIFFERENCE) return OMA_MASK_DIFFERENCE;
    if (bits & DT_MASKS_STATE_EXCLUSION) return OMA_MASK_EXCLUSION;
    return OMA_MASK_UNION;
}
static int combine_to_op_bits(int combine) {
    switch (combine) {
    case OMA_MASK_INTERSECT: return DT_MASKS_STATE_INTERSECTION;
    case OMA_MASK_DIFFERENCE: return DT_MASKS_STATE_DIFFERENCE;
    case OMA_MASK_EXCLUSION: return DT_MASKS_STATE_EXCLUSION;
    default: return DT_MASKS_STATE_UNION;
    }
}
// The operator the user chose, whatever the pipe is currently shown.
static int combine_of(dt_masks_points_states_t state) {
    const int stash = (state & OMA_STASH_MASK) >> OMA_STASH_SHIFT;
    return op_bits_to_combine(stash ? stash : (state & DT_MASKS_STATE_OP));
}
static int entry_bypassed(const dt_masks_point_group_t *pt) { return (pt->state & OMA_STATE_BYPASS) ? 1 : 0; }
static float entry_opacity(const dt_masks_point_group_t *pt) { return pt->opacity < 0.f ? -pt->opacity - 1.f : pt->opacity; }
static void entry_set_opacity(dt_masks_point_group_t *pt, float v) {
    v = fminf(1.f, fmaxf(0.f, v));
    pt->opacity = entry_bypassed(pt) ? -(v + 1.f) : v;
}

// Truth in, pipe state out: the stash always holds the chosen operator,
// and the low bits are what darktable will actually run.
static void normalize_group(dt_masks_form_t *grp) {
    int live_seen = 0;
    for (GList *l = grp ? grp->points : NULL; l; l = g_list_next(l)) {
        dt_masks_point_group_t *pt = (dt_masks_point_group_t *)l->data;
        const int real = combine_to_op_bits(combine_of(pt->state));
        const int bypass = entry_bypassed(pt);
        const int inverse = pt->state & DT_MASKS_STATE_INVERSE;
        const float opacity = entry_opacity(pt);
        int eff = real;
        if (bypass || !live_seen) eff = DT_MASKS_STATE_UNION;
        pt->state = DT_MASKS_STATE_SHOW | (bypass ? 0 : DT_MASKS_STATE_USE) | inverse | eff
                    | (real << OMA_STASH_SHIFT) | (bypass ? OMA_STATE_BYPASS : 0);
        pt->opacity = bypass ? -(opacity + 1.f) : opacity;
        if (!bypass) live_seen = 1;
    }
}

static dt_masks_points_states_t state_for(int combine, int inverse, int first) {
    // Nothing sits under shape 0, so it can only be a union.
    const int real = combine_to_op_bits(first ? OMA_MASK_UNION : combine);
    dt_masks_points_states_t s = DT_MASKS_STATE_SHOW | DT_MASKS_STATE_USE | real | (real << OMA_STASH_SHIFT);
    if (inverse) s |= DT_MASKS_STATE_INVERSE;
    return s;
}

// Catmull-Rom tangents as bezier handles, the way brush.c does it for the
// GUI; forms we build in memory never pass through its event handlers.
static void catmull_to_bezier(float x1, float y1, float x2, float y2, float x3, float y3,
                              float x4, float y4, float *bx1, float *by1, float *bx2, float *by2) {
    *bx1 = (-x1 + 6 * x2 + x3) / 6; *by1 = (-y1 + 6 * y2 + y3) / 6;
    *bx2 = (x2 + 6 * x3 - x4) / 6;  *by2 = (y2 + 6 * y3 - y4) / 6;
}

static void brush_init_ctrl_points(dt_masks_form_t *form) {
    if (g_list_shorter_than(form->points, 2)) return;
    dt_masks_point_brush_t start[2], end[2];
    memset(start, 0, sizeof start);
    memset(end, 0, sizeof end);
    for (int i = 0; i < 2; ++i) {
        start[i].ctrl1[0] = start[i].ctrl1[1] = start[i].ctrl2[0] = start[i].ctrl2[1] = -1.f;
        end[i].ctrl1[0] = end[i].ctrl1[1] = end[i].ctrl2[0] = end[i].ctrl2[1] = -1.f;
    }
    for (GList *l = form->points; l; l = g_list_next(l)) {
        dt_masks_point_brush_t *p3 = (dt_masks_point_brush_t *)l->data;
        GList *prev = g_list_previous(l), *pp = prev ? g_list_previous(prev) : NULL;
        GList *next = g_list_next(l), *nn = next ? g_list_next(next) : NULL;
        dt_masks_point_brush_t *p1 = pp ? pp->data : NULL, *p2 = prev ? prev->data : NULL;
        dt_masks_point_brush_t *p4 = next ? next->data : NULL, *p5 = nn ? nn->data : NULL;
        // The ends mirror their neighbourhood so the spline has tangents.
        if (!p1 && !p2) {
            start[0].corner[0] = start[1].corner[0] = 2 * p3->corner[0] - p4->corner[0];
            start[0].corner[1] = start[1].corner[1] = 2 * p3->corner[1] - p4->corner[1];
            p1 = &start[0]; p2 = &start[1];
        } else if (!p1) {
            start[0].corner[0] = 2 * p2->corner[0] - p3->corner[0];
            start[0].corner[1] = 2 * p2->corner[1] - p3->corner[1];
            p1 = &start[0];
        }
        if (!p4 && !p5) {
            end[0].corner[0] = end[1].corner[0] = 2 * p3->corner[0] - p2->corner[0];
            end[0].corner[1] = end[1].corner[1] = 2 * p3->corner[1] - p2->corner[1];
            p4 = &end[0]; p5 = &end[1];
        } else if (!p5) {
            end[0].corner[0] = 2 * p4->corner[0] - p3->corner[0];
            end[0].corner[1] = 2 * p4->corner[1] - p3->corner[1];
            p5 = &end[0];
        }
        float bx1 = 0.f, by1 = 0.f, bx2 = 0.f, by2 = 0.f;
        catmull_to_bezier(p1->corner[0], p1->corner[1], p2->corner[0], p2->corner[1],
                          p3->corner[0], p3->corner[1], p4->corner[0], p4->corner[1], &bx1, &by1, &bx2, &by2);
        if (p2->ctrl2[0] == -1.f) p2->ctrl2[0] = bx1;
        if (p2->ctrl2[1] == -1.f) p2->ctrl2[1] = by1;
        p3->ctrl1[0] = bx2; p3->ctrl1[1] = by2;
        catmull_to_bezier(p2->corner[0], p2->corner[1], p3->corner[0], p3->corner[1],
                          p4->corner[0], p4->corner[1], p5->corner[0], p5->corner[1], &bx1, &by1, &bx2, &by2);
        if (p4->ctrl1[0] == -1.f) p4->ctrl1[0] = bx2;
        if (p4->ctrl1[1] == -1.f) p4->ctrl1[1] = by2;
        p3->ctrl2[0] = bx1; p3->ctrl2[1] = by1;
    }
}

int oma_engine_shape_count(int imgid, const char *op, int priority) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m) { set_error("no such instance of %s", op); return -1; }
    dt_masks_form_t *grp = instance_group(m);
    return grp ? (int)g_list_length(grp->points) : 0;
}

int oma_engine_shape_get(int imgid, const char *op, int priority, int index, oma_shape_info *info) {
    memset(info, 0, sizeof *info);
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m) { set_error("no such instance of %s", op); return -1; }
    dt_masks_form_t *form = NULL;
    dt_masks_point_group_t *pt = group_entry(instance_group(m), index, &form);
    if (!pt || !form) return 0;
    info->found = 1;
    info->opacity = entry_opacity(pt);
    info->combine = index == 0 ? OMA_MASK_UNION : combine_of(pt->state);
    info->inverse = (pt->state & DT_MASKS_STATE_INVERSE) ? 1 : 0;
    info->enabled = entry_bypassed(pt) ? 0 : 1;
    snprintf(info->name, sizeof info->name, "%s", form->name);
    if (form->type & DT_MASKS_CIRCLE && form->points) {
        dt_masks_point_circle_t *c = (dt_masks_point_circle_t *)form->points->data;
        info->shape = OMA_SHAPE_CIRCLE; info->cx = c->center[0]; info->cy = c->center[1];
        info->radius = c->radius; info->border = c->border;
    } else if (form->type & DT_MASKS_GRADIENT && form->points) {
        dt_masks_point_gradient_t *g = (dt_masks_point_gradient_t *)form->points->data;
        info->shape = OMA_SHAPE_GRADIENT; info->cx = g->anchor[0]; info->cy = g->anchor[1];
        info->rotation = g->rotation; info->compression = g->compression;
    } else if (form->type & DT_MASKS_BRUSH && form->points) {
        dt_masks_point_brush_t *b = (dt_masks_point_brush_t *)form->points->data;
        info->shape = OMA_SHAPE_BRUSH; info->cx = b->corner[0]; info->cy = b->corner[1];
        info->size = b->border[0]; info->hardness = b->hardness; info->density = b->density;
        info->points = (int)g_list_length(form->points);
    } else if (form->type & DT_MASKS_PATH && form->points) {
        const dt_masks_point_path_t *p = form->points->data;
        info->shape = OMA_SHAPE_PATH; info->cx = p->corner[0]; info->cy = p->corner[1];
        info->border = p->border[0]; info->points = (int)g_list_length(form->points);
    }
    return 0;
}

// Builds a shape, hangs it off the instance's group and records the history.
static int append_shape(dt_iop_module_t *m, dt_masks_form_t *form) {
    dt_masks_form_t *grp = instance_group(m);
    if (!grp) { set_error("instance has no mask group", NULL); dt_masks_free_form(form); return -1; }
    if (form->functions && form->functions->set_form_name)
        form->functions->set_form_name(form, (size_t)g_list_length(g_dev.forms) + 1);
    if (form->type & DT_MASKS_PATH) snprintf(form->name, sizeof form->name, "Pen shape %u", g_list_length(grp->points) + 1);
    g_dev.forms = g_list_append(g_dev.forms, form);
    dt_masks_point_group_t *pt = calloc(1, sizeof(dt_masks_point_group_t));
    pt->formid = form->formid; pt->parentid = grp->formid; pt->opacity = 1.f;
    pt->state = state_for(OMA_MASK_UNION, 0, g_list_length(grp->points) == 0);
    grp->points = g_list_append(grp->points, pt);
    normalize_group(grp);
    sync_mask_mode(m);
    const int index = (int)g_list_length(grp->points) - 1;
    oma_add_masks_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    reload();
    return index;
}

int oma_engine_shape_add(int imgid, const char *op, int priority, int shape, float cx, float cy, float a, float b, float rotation) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m) { set_error("no such instance of %s", op); return -1; }
    dt_masks_form_t *form = dt_masks_create(shape == OMA_SHAPE_CIRCLE ? DT_MASKS_CIRCLE : DT_MASKS_GRADIENT);
    fill_shape(form, shape == OMA_SHAPE_CIRCLE ? 1 : 2, cx, cy, a, b, rotation);
    return append_shape(m, form);
}

static int valid_path(const oma_path_node *nodes, int count, float feather) {
    if (!nodes || count < 3 || count > 512 || !isfinite(feather) || feather < 0.f || feather > 1.f) return 0;
    for (int i = 0; i < count; ++i) {
        const float values[] = {nodes[i].x, nodes[i].y, nodes[i].in_x, nodes[i].in_y, nodes[i].out_x, nodes[i].out_y};
        for (int k = 0; k < 6; ++k) if (!isfinite(values[k]) || fabsf(values[k]) > 8.f) return 0;
    }
    return 1;
}
static void fill_path(dt_masks_form_t *form, const oma_path_node *nodes, int count, float feather) {
    g_list_free_full(form->points, free); form->points = NULL;
    for (int i = 0; i < count; ++i) {
        dt_masks_point_path_t *p = calloc(1, sizeof *p);
        p->corner[0] = nodes[i].x; p->corner[1] = nodes[i].y;
        p->ctrl1[0] = nodes[i].in_x; p->ctrl1[1] = nodes[i].in_y;
        p->ctrl2[0] = nodes[i].out_x; p->ctrl2[1] = nodes[i].out_y;
        p->border[0] = p->border[1] = fmaxf(.0001f, feather);
        p->state = DT_MASKS_POINT_STATE_USER;
        form->points = g_list_append(form->points, p);
    }
}
int oma_engine_local_add_path(int imgid, const char *op, const oma_path_node *nodes, int count, float feather) {
    if (!valid_path(nodes, count, feather) || load(imgid)) return -1;
    dt_masks_form_t *form = dt_masks_create(DT_MASKS_PATH);
    fill_path(form, nodes, count, feather);
    return local_add_form(imgid, op, OMA_SHAPE_PATH, 0, 0, 0, 0, 0, form);
}

int oma_engine_local_add_selection(int imgid, const uint8_t *mask, int width, int height, int stride) {
    if (!mask || width < 1 || height < 1 || width > 4096 || height > 4096 || stride < width || load(imgid)) return -1;
    float *raster = malloc((size_t)width * height * sizeof(float));
    if (!raster) return -1;
    int selected = 0;
    for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
        const int inside = mask[(size_t)y * stride + x] > 127;
        selected += inside;
        raster[(size_t)y * width + x] = inside ? 0.f : 1.f;
    }
    // Microscopic islands/pinholes become conspicuous independent path
    // handles even when they were barely visible in the selection overlay.
    // Scale the area cutoff with resolution (at most 16 pixels at 4096),
    // and cap it to 0.1% of selected coverage so small subjects survive.
    // Filter by contour area, not width: long thin details remain intact.
    const double edge = MAX(width, height);
    const int speck_area = MAX(1, MIN((int)ceil(edge * edge / (1024.0 * 1024.0)), selected / 1000));
    GList *signs = NULL;
    GList *forms = ras2forms(raster, width, height, NULL, .5f, speck_area, 1.0, &signs);
    // Detailed AI edges can exceed the editable path's node budget even
    // though their coverage is perfectly usable. Retry the same bitmap
    // with Potrace's smooth corner setting before refusing the selection.
    // The usual trace, islands and holes stay untouched when it already fits.
    const double smooth_retry[] = { 1.1, 1.2, 1.3 };
    for (int attempt = 0; forms && attempt < 3 && g_list_length(forms) <= 128; ++attempt) {
        int dense_outline = 0;
        for (GList *l = forms; l; l = l->next)
            if (g_list_length(((dt_masks_form_t *)l->data)->points) > 513) dense_outline = 1;
        if (!dense_outline) break;
        g_list_free_full(forms, (GDestroyNotify)dt_masks_free_form); g_list_free(signs); signs = NULL;
        forms = ras2forms(raster, width, height, NULL, .5f, speck_area, smooth_retry[attempt], &signs);
    }
    free(raster);
    int valid = forms && g_list_length(forms) <= 128;
    // Validate and inverse-map every node before recording any edit.
    for (GList *l = forms; valid && l; l = l->next) {
        dt_masks_form_t *form = l->data;
        GList *last = g_list_last(form->points);
        if (last && last != form->points) {
            dt_masks_point_path_t *a = form->points->data, *b = last->data;
            if (fabsf(a->corner[0] - b->corner[0]) < .0001f && fabsf(a->corner[1] - b->corner[1]) < .0001f) {
                memcpy(a->ctrl1, b->ctrl1, sizeof a->ctrl1);
                free(b); form->points = g_list_delete_link(form->points, last);
            }
        }
        const int n = g_list_length(form->points);
        if (n < 3 || n > 512) { valid = 0; break; }
        float xy[512 * 6]; int j = 0;
        for (GList *p = form->points; p; p = p->next) {
            const dt_masks_point_path_t *point = p->data;
            xy[j++] = point->corner[0] / width; xy[j++] = point->corner[1] / height;
            xy[j++] = point->ctrl1[0] / width; xy[j++] = point->ctrl1[1] / height;
            xy[j++] = point->ctrl2[0] / width; xy[j++] = point->ctrl2[1] / height;
        }
        if (oma_engine_mask_coordinates(imgid, xy, n * 3, 0)) { valid = 0; break; }
        j = 0;
        for (GList *p = form->points; p; p = p->next) {
            dt_masks_point_path_t *point = p->data;
            point->corner[0] = xy[j++]; point->corner[1] = xy[j++];
            point->ctrl1[0] = xy[j++]; point->ctrl1[1] = xy[j++];
            point->ctrl2[0] = xy[j++]; point->ctrl2[1] = xy[j++];
            point->border[0] = point->border[1] = .0001f;
        }
    }
    if (!valid) {
        g_list_free_full(forms, (GDestroyNotify)dt_masks_free_form); g_list_free(signs);
        set_error("Selection is empty, too detailed, or cannot follow this geometry. Refine the selection and try again.", NULL);
        return -1;
    }
    dt_masks_form_t *first = forms->data;
    forms = g_list_delete_link(forms, forms);
    signs = g_list_delete_link(signs, signs);
    const int priority = local_add_form(imgid, "exposure", OMA_SHAPE_PATH, 0, 0, 0, 0, 0, first);
    if (priority < 0 || load(imgid)) {
        g_list_free_full(forms, (GDestroyNotify)dt_masks_free_form); g_list_free(signs); return -1;
    }
    dt_iop_module_t *m = find_instance("exposure", priority);
    dt_masks_form_t *grp = m ? instance_group(m) : NULL;
    if (!m || !grp) {
        g_list_free_full(forms, (GDestroyNotify)dt_masks_free_form); g_list_free(signs);
        set_error("could not attach AI selection mask", NULL); return -1;
    }
    for (GList *l = forms, *s = signs; l; l = l->next, s = s->next) {
        dt_masks_form_t *form = l->data;
        snprintf(form->name, sizeof form->name, "AI selection %u", g_list_length(grp->points) + 1);
        dt_masks_point_group_t *pt = calloc(1, sizeof *pt);
        if (!pt) { dt_masks_free_form(form); continue; }
        g_dev.forms = g_list_append(g_dev.forms, form);
        pt->formid = form->formid; pt->parentid = grp->formid; pt->opacity = 1.f;
        pt->state = state_for(GPOINTER_TO_INT(s->data) == '-' ? OMA_MASK_DIFFERENCE : OMA_MASK_UNION, 0, 0);
        grp->points = g_list_append(grp->points, pt);
    }
    g_list_free(forms); g_list_free(signs);
    snprintf(m->multi_name, sizeof m->multi_name, "AI mask %d", priority);
    normalize_group(grp); sync_mask_mode(m);
    oma_add_masks_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev); reload();
    return priority;
}
int oma_engine_shape_add_path(int imgid, const char *op, int priority, const oma_path_node *nodes, int count, float feather) {
    if (!valid_path(nodes, count, feather) || load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority); if (!m) return -1;
    dt_masks_form_t *form = dt_masks_create(DT_MASKS_PATH);
    fill_path(form, nodes, count, feather);
    return append_shape(m, form);
}
int oma_engine_shape_path_nodes(int imgid, const char *op, int priority, int index, oma_path_node *out, int capacity) {
    if (!out || capacity < 1 || load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority); dt_masks_form_t *form = NULL;
    if (!m || !group_entry(instance_group(m), index, &form) || !form || !(form->type & DT_MASKS_PATH)) return -1;
    int n = 0;
    for (GList *l = form->points; l && n < capacity; l = l->next, ++n) {
        const dt_masks_point_path_t *p = l->data;
        out[n] = (oma_path_node){p->corner[0], p->corner[1], p->ctrl1[0], p->ctrl1[1], p->ctrl2[0], p->ctrl2[1]};
    }
    return n;
}
int oma_engine_shape_set_path(int imgid, const char *op, int priority, int index, const oma_path_node *nodes, int count, float feather) {
    if (!valid_path(nodes, count, feather) || load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority); dt_masks_form_t *form = NULL;
    if (!m || !group_entry(instance_group(m), index, &form) || !form || !(form->type & DT_MASKS_PATH)) return -1;
    fill_path(form, nodes, count, feather);
    oma_add_masks_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev); reload(); return 0;
}

int oma_engine_shape_add_brush(int imgid, const char *op, int priority, const float *pts, int n, float size, float hardness, float density) {
    if (load(imgid)) return -1;
    if (!pts || n < 1 || n > 4096 || !isfinite(size) || !isfinite(hardness) || !isfinite(density)) {
        set_error("invalid brush stroke", NULL); return -1;
    }
    for (int i = 0; i < n * 2; ++i) if (!isfinite(pts[i])) { set_error("invalid brush stroke", NULL); return -1; }
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m) { set_error("no such instance of %s", op); return -1; }
    dt_masks_form_t *form = dt_masks_create(DT_MASKS_BRUSH);
    if (!form) return -1;
    for (int i = 0; i < n; ++i) {
        dt_masks_point_brush_t *p = calloc(1, sizeof(dt_masks_point_brush_t));
        if (!p) { dt_masks_free_form(form); return -1; }
        p->corner[0] = pts[i * 2]; p->corner[1] = pts[i * 2 + 1];
        p->ctrl1[0] = p->ctrl1[1] = p->ctrl2[0] = p->ctrl2[1] = -1.f;
        p->border[0] = p->border[1] = fmaxf(0.0005f, size);
        p->hardness = fminf(1.f, fmaxf(0.05f, hardness));
        p->density = fminf(2.f, fmaxf(0.f, density));
        p->state = DT_MASKS_POINT_STATE_NORMAL;
        form->points = g_list_append(form->points, p);
    }
    brush_init_ctrl_points(form);
    return append_shape(m, form);
}

int oma_engine_shape_brush_points(int imgid, const char *op, int priority, int index, float *out, int max) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m) { set_error("no such instance of %s", op); return -1; }
    dt_masks_form_t *form = NULL;
    if (!group_entry(instance_group(m), index, &form) || !form || !(form->type & DT_MASKS_BRUSH)) return 0;
    int n = 0;
    for (GList *l = form->points; l && n < max; l = g_list_next(l), ++n) {
        dt_masks_point_brush_t *p = (dt_masks_point_brush_t *)l->data;
        out[n * 2] = p->corner[0]; out[n * 2 + 1] = p->corner[1];
    }
    return n;
}

int oma_engine_shape_set(int imgid, const char *op, int priority, int index, float cx, float cy, float a, float b, float rotation, float opacity) {
    if (!isfinite(cx) || !isfinite(cy) || !isfinite(a) || !isfinite(b) || !isfinite(rotation) || !isfinite(opacity)) {
        set_error("invalid shape parameters", NULL); return -1;
    }
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m) { set_error("no such instance of %s", op); return -1; }
    dt_masks_form_t *form = NULL;
    dt_masks_point_group_t *pt = group_entry(instance_group(m), index, &form);
    if (!pt || !form) { set_error("no such shape", NULL); return -1; }
    if (form->type & DT_MASKS_BRUSH) {
        if (!form->points) { set_error("brush shape has no points", NULL); return -1; }
        // A stroke moves as a whole: shift every node by the drag, and take
        // `a` as the new node size when it is positive.
        dt_masks_point_brush_t *first = (dt_masks_point_brush_t *)form->points->data;
        const float dx = cx - first->corner[0], dy = cy - first->corner[1];
        for (GList *l = form->points; l; l = g_list_next(l)) {
            dt_masks_point_brush_t *p = (dt_masks_point_brush_t *)l->data;
            p->corner[0] += dx; p->corner[1] += dy;
            p->ctrl1[0] += dx; p->ctrl1[1] += dy;
            p->ctrl2[0] += dx; p->ctrl2[1] += dy;
            if (a > 0.f) p->border[0] = p->border[1] = a;
            if (b > 0.f) p->hardness = fminf(1.f, b);
        }
    } else if (form->type & DT_MASKS_PATH) {
        if (!form->points) { set_error("path shape has no points", NULL); return -1; }
        const dt_masks_point_path_t *first = form->points->data;
        const float dx = cx - first->corner[0], dy = cy - first->corner[1];
        for (GList *l = form->points; l; l = l->next) {
            dt_masks_point_path_t *p = l->data;
            p->corner[0] += dx; p->corner[1] += dy;
            p->ctrl1[0] += dx; p->ctrl1[1] += dy; p->ctrl2[0] += dx; p->ctrl2[1] += dy;
            if (a >= 0.f) p->border[0] = p->border[1] = fmaxf(.0001f, a);
        }
    } else {
        fill_shape(form, form->type & DT_MASKS_CIRCLE ? 1 : 2, cx, cy, a, b, rotation);
    }
    entry_set_opacity(pt, opacity);
    oma_add_masks_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

int oma_engine_shape_set_combine(int imgid, const char *op, int priority, int index, int combine, int inverse) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m) { set_error("no such instance of %s", op); return -1; }
    dt_masks_form_t *grp = instance_group(m);
    dt_masks_point_group_t *pt = group_entry(grp, index, NULL);
    if (!pt) { set_error("no such shape", NULL); return -1; }
    const int bypass = entry_bypassed(pt);
    const float opacity = entry_opacity(pt);
    pt->state = state_for(combine, inverse, index == 0) | (bypass ? OMA_STATE_BYPASS : 0);
    pt->opacity = opacity;
    normalize_group(grp);
    oma_add_masks_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

int oma_engine_shape_remove(int imgid, const char *op, int priority, int index) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m) { set_error("no such instance of %s", op); return -1; }
    dt_masks_form_t *grp = instance_group(m);
    dt_masks_form_t *form = NULL;
    dt_masks_point_group_t *pt = group_entry(grp, index, &form);
    if (!pt || !grp) { set_error("no such shape", NULL); return -1; }
    if (g_list_length(grp->points) < 2) {
        // Dropping the last drawn shape is only allowed when a range is
        // holding the mask together; otherwise the local would quietly
        // become a global adjustment.
        if (!(m->blend_params->blendif & 0x0000ffffu)) { set_error("a local keeps at least one shape unless a range narrows it", NULL); return -1; }
        grp->points = g_list_remove(grp->points, pt);
        free(pt);
        if (form) { g_dev.forms = g_list_remove(g_dev.forms, form); dt_masks_free_form(form); }
        // The group stays, empty: its id is what ties the stack to the local.
        sync_mask_mode(m);
        oma_add_masks_history_item(&g_dev, m, TRUE, TRUE);
        dt_dev_write_history(&g_dev);
        reload();
        return 0;
    }
    grp->points = g_list_remove(grp->points, pt);
    free(pt);
    // darktable's own unused-mask sweep reaches the GUI, so free it here.
    if (form) { g_dev.forms = g_list_remove(g_dev.forms, form); dt_masks_free_form(form); }
    // Whatever is first now can only be a union.
    normalize_group(grp);
    oma_add_masks_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

// ── shape housekeeping: duplicate, reorder, bypass, rename, brush ───────
static void nudge_form(dt_masks_form_t *form, float dx, float dy) {
    for (GList *l = form->points; l; l = g_list_next(l)) {
        if (form->type & DT_MASKS_CIRCLE) {
            dt_masks_point_circle_t *c = (dt_masks_point_circle_t *)l->data;
            c->center[0] += dx; c->center[1] += dy;
        } else if (form->type & DT_MASKS_GRADIENT) {
            dt_masks_point_gradient_t *g = (dt_masks_point_gradient_t *)l->data;
            g->anchor[0] += dx; g->anchor[1] += dy;
        } else if (form->type & DT_MASKS_BRUSH) {
            dt_masks_point_brush_t *p = (dt_masks_point_brush_t *)l->data;
            p->corner[0] += dx; p->corner[1] += dy;
            p->ctrl1[0] += dx; p->ctrl1[1] += dy;
            p->ctrl2[0] += dx; p->ctrl2[1] += dy;
        } else if (form->type & DT_MASKS_PATH) {
            dt_masks_point_path_t *p = l->data;
            p->corner[0] += dx; p->corner[1] += dy;
            p->ctrl1[0] += dx; p->ctrl1[1] += dy; p->ctrl2[0] += dx; p->ctrl2[1] += dy;
        }
    }
}

int oma_engine_shape_duplicate(int imgid, const char *op, int priority, int index) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m) { set_error("no such instance of %s", op); return -1; }
    dt_masks_form_t *grp = instance_group(m);
    dt_masks_form_t *form = NULL;
    dt_masks_point_group_t *pt = group_entry(grp, index, &form);
    if (!pt || !form) { set_error("no such shape", NULL); return -1; }
    dt_masks_form_t *copy = dt_masks_dup_masks_form(form);
    if (!copy) { set_error("could not copy the shape", NULL); return -1; }
    // A fresh id the way darktable hands them out, then a fresh name.
    dt_masks_form_t *idsrc = dt_masks_create(form->type);
    copy->formid = idsrc->formid;
    dt_masks_free_form(idsrc);
    if (copy->functions && copy->functions->set_form_name) copy->functions->set_form_name(copy, (size_t)g_list_length(g_dev.forms) + 1);
    if (copy->type & DT_MASKS_PATH) snprintf(copy->name, sizeof copy->name, "Pen shape copy");
    // Nudged a little so the two are not on top of each other.
    nudge_form(copy, 0.03f, 0.03f);
    g_dev.forms = g_list_append(g_dev.forms, copy);
    dt_masks_point_group_t *npt = calloc(1, sizeof(dt_masks_point_group_t));
    *npt = *pt;
    npt->formid = copy->formid;
    grp->points = g_list_insert(grp->points, npt, index + 1);
    normalize_group(grp);
    oma_add_masks_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    reload();
    return index + 1;
}

int oma_engine_shape_move(int imgid, const char *op, int priority, int from, int to) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m) { set_error("no such instance of %s", op); return -1; }
    dt_masks_form_t *grp = instance_group(m);
    if (!grp) { set_error("instance has no mask group", NULL); return -1; }
    const int n = (int)g_list_length(grp->points);
    if (from < 0 || from >= n || to < 0 || to >= n) { set_error("no such shape", NULL); return -1; }
    if (from == to) return 0;
    GList *elem = g_list_nth(grp->points, from);
    dt_masks_point_group_t *pt = (dt_masks_point_group_t *)elem->data;
    grp->points = g_list_delete_link(grp->points, elem);
    grp->points = g_list_insert(grp->points, pt, to);
    normalize_group(grp);
    oma_add_masks_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

int oma_engine_shape_set_enabled(int imgid, const char *op, int priority, int index, int enabled) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m) { set_error("no such instance of %s", op); return -1; }
    dt_masks_form_t *grp = instance_group(m);
    dt_masks_point_group_t *pt = group_entry(grp, index, NULL);
    if (!pt) { set_error("no such shape", NULL); return -1; }
    if (entry_bypassed(pt) == !enabled) return 0;
    const float opacity = entry_opacity(pt);
    if (enabled) pt->state &= ~OMA_STATE_BYPASS; else pt->state |= OMA_STATE_BYPASS;
    pt->opacity = opacity;
    normalize_group(grp);
    oma_add_masks_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

int oma_engine_shape_rename(int imgid, const char *op, int priority, int index, const char *name) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m) { set_error("no such instance of %s", op); return -1; }
    dt_masks_form_t *form = NULL;
    if (!group_entry(instance_group(m), index, &form) || !form) { set_error("no such shape", NULL); return -1; }
    snprintf(form->name, sizeof form->name, "%s", name ? name : "");
    oma_add_masks_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

int oma_engine_shape_set_brush(int imgid, const char *op, int priority, int index, float size, float hardness, float density) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m) { set_error("no such instance of %s", op); return -1; }
    dt_masks_form_t *form = NULL;
    if (!group_entry(instance_group(m), index, &form) || !form || !(form->type & DT_MASKS_BRUSH)) { set_error("no such brush stroke", NULL); return -1; }
    for (GList *l = form->points; l; l = g_list_next(l)) {
        dt_masks_point_brush_t *p = (dt_masks_point_brush_t *)l->data;
        if (size > 0.f) p->border[0] = p->border[1] = fmaxf(0.0005f, size);
        if (hardness > 0.f) p->hardness = fminf(1.f, fmaxf(0.05f, hardness));
        if (density >= 0.f) p->density = fminf(1.f, fmaxf(0.f, density));
    }
    oma_add_masks_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

int oma_engine_local_rename(int imgid, const char *op, int priority, const char *name) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m || !m->blend_params) { set_error("no such instance of %s", op); return -1; }
    const int mask_id = m->blend_params->mask_id;
    // Every module riding on the same mask carries the name, so History
    // reads as one local.
    for (GList *l = g_dev.iop; l; l = g_list_next(l)) {
        dt_iop_module_t *o = (dt_iop_module_t *)l->data;
        if (o != m && !(o->multi_priority > 0 && o->blend_params && mask_id && o->blend_params->mask_id == mask_id)) continue;
        snprintf(o->multi_name, sizeof o->multi_name, "%s", name ? name : "");
        o->multi_name_hand_edited = TRUE;
        oma_add_history_item(&g_dev, o, o->enabled, TRUE);
    }
    dt_masks_form_t *grp = instance_group(m);
    if (grp) {
        snprintf(grp->name, sizeof grp->name, "grp %s", name ? name : "");
        // A rename must not switch a bypassed local back on.
        oma_add_masks_history_item(&g_dev, m, m->enabled, TRUE);
    }
    dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

// ── retouch spots ───────────────────────────────────────────────────────
// The retouch module keeps its shapes in the group its blend params point
// at (mask_id) - the blend itself stays off, the module reads the group -
// and a parallel rt_forms[] array with the per-shape algorithm. Both are
// kept in step here the way rt_resynch_params does it in the GUI.
#define RT_NO_FORMS 300
typedef struct rt_form_data {
    int formid;
    int scale;
    int algorithm;
    int blur_type;
    float blur_radius;
    int fill_mode;
    float fill_color[3];
    float fill_brightness;
    int distort_mode;
} rt_form_data;

static dt_iop_module_t *retouch_module(void) {
    dt_iop_module_t *m = find_instance("retouch", 0);
    return m ? m : find_module("retouch");
}
// The rt_forms array lives at the head of the params struct.
static rt_form_data *rt_forms_of(dt_iop_module_t *m) {
    if (!m || !m->params || m->params_size < (int)(sizeof(rt_form_data) * RT_NO_FORMS)) return NULL;
    return (rt_form_data *)m->params;
}
static dt_masks_form_t *retouch_group(dt_iop_module_t *m, int create) {
    if (!m->blend_params) return NULL;
    dt_masks_form_t *grp = m->blend_params->mask_id ? dt_masks_get_from_id(&g_dev, m->blend_params->mask_id) : NULL;
    if (grp && !(grp->type & DT_MASKS_GROUP)) grp = NULL;
    if (!grp && create) {
        grp = dt_masks_create(DT_MASKS_GROUP);
        snprintf(grp->name, sizeof grp->name, "grp retouch");
        g_dev.forms = g_list_append(g_dev.forms, grp);
        m->blend_params->mask_id = grp->formid;
    }
    return grp;
}
static int rt_index_of(dt_iop_module_t *m, int formid) {
    rt_form_data *f = rt_forms_of(m);
    if (!f) return -1;
    for (int i = 0; i < RT_NO_FORMS; ++i) if (f[i].formid == formid) return i;
    return -1;
}
static dt_masks_point_group_t *spot_entry(dt_iop_module_t *m, int index, dt_masks_form_t **form) {
    return group_entry(retouch_group(m, 0), index, form);
}

int oma_engine_spot_count(int imgid) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = retouch_module();
    if (!m) return 0;
    dt_masks_form_t *grp = retouch_group(m, 0);
    return grp ? (int)g_list_length(grp->points) : 0;
}

int oma_engine_spot_get(int imgid, int index, oma_spot_info *info) {
    memset(info, 0, sizeof *info);
    if (load(imgid)) return -1;
    dt_iop_module_t *m = retouch_module();
    if (!m) { set_error("no retouch module", NULL); return -1; }
    dt_masks_form_t *form = NULL;
    dt_masks_point_group_t *pt = spot_entry(m, index, &form);
    if (!pt || !form || !form->points) return 0;
    info->found = 1;
    if(form->type & DT_MASKS_CIRCLE) {
        const dt_masks_point_circle_t *c=form->points->data;
        info->shape=1;info->cx=c->center[0];info->cy=c->center[1];info->radius=c->radius;info->border=c->border;
    } else if(form->type & DT_MASKS_BRUSH) {
        const dt_masks_point_brush_t *b=form->points->data;
        info->shape=3;info->cx=b->corner[0];info->cy=b->corner[1];info->radius=b->border[0];info->border=b->border[0]*(1-b->hardness);
    } else if(form->type & DT_MASKS_PATH) {
        const dt_masks_point_path_t *p=form->points->data;
        info->shape=4;info->cx=p->corner[0];info->cy=p->corner[1];info->radius=.02f;info->border=p->border[0];
    } else {info->found=0;return 0;}
    info->points=g_list_length(form->points);
    info->sx = form->source[0]; info->sy = form->source[1];
    info->opacity = pt->opacity;
    const int i = rt_index_of(m, form->formid);
    rt_form_data *f = rt_forms_of(m);
    if (i >= 0 && f) { info->algorithm = f[i].algorithm; info->blur_radius = f[i].blur_radius; info->fill_brightness = f[i].fill_brightness; info->scale=f[i].scale; }
    return 0;
}

static void rt_fill(rt_form_data *d, int formid, int algorithm, float blur_radius, float fill_brightness) {
    memset(d, 0, sizeof *d);
    d->formid = formid;
    d->scale = 0;
    d->algorithm = algorithm;
    d->distort_mode = 2;
    d->blur_type = 0;                                   // gaussian
    d->blur_radius = fminf(200.f, fmaxf(0.1f, blur_radius > 0.f ? blur_radius : 10.f));
    d->fill_mode = 0;                                   // erase
    d->fill_brightness = fminf(1.f, fmaxf(-1.f, fill_brightness));
}

int oma_engine_spot_add(int imgid, int algorithm, float cx, float cy, float radius, float border, float sx, float sy) {
    if (!isfinite(cx) || !isfinite(cy) || !isfinite(radius) || !isfinite(border) || !isfinite(sx) || !isfinite(sy)) {
        set_error("invalid spot parameters", NULL); return -1;
    }
    if (load(imgid)) return -1;
    dt_iop_module_t *m = retouch_module();
    if (!m || !m->blend_params) { set_error("no retouch module", NULL); return -1; }
    rt_form_data *forms = rt_forms_of(m);
    if (!forms) { set_error("retouch params are not the shape expected", NULL); return -1; }
    int slot = -1;
    for (int i = 0; i < RT_NO_FORMS; ++i) if (forms[i].formid == 0) { slot = i; break; }
    if (slot < 0) { set_error("no room for another spot", NULL); return -1; }
    dt_masks_form_t *grp = retouch_group(m, 1);
    if (algorithm < OMA_SPOT_CLONE || algorithm > OMA_SPOT_FILL) algorithm = OMA_SPOT_HEAL;
    const int clone = algorithm == OMA_SPOT_CLONE || algorithm == OMA_SPOT_HEAL;
    dt_masks_form_t *form = dt_masks_create(DT_MASKS_CIRCLE | (clone ? DT_MASKS_CLONE : DT_MASKS_NON_CLONE));
    fill_shape(form, 1, cx, cy, radius, border, 0.f);
    form->source[0] = sx; form->source[1] = sy; form->source[2] = 0.f;
    if (form->functions && form->functions->set_form_name) form->functions->set_form_name(form, (size_t)g_list_length(g_dev.forms) + 1);
    g_dev.forms = g_list_append(g_dev.forms, form);
    dt_masks_point_group_t *pt = calloc(1, sizeof(dt_masks_point_group_t));
    pt->formid = form->formid; pt->parentid = grp->formid; pt->state = DT_MASKS_STATE_USE; pt->opacity = 1.f;
    grp->points = g_list_append(grp->points, pt);
    // Writing history and reloading the develop context destroys this group.
    const int index = (int)g_list_length(grp->points) - 1;
    rt_fill(&forms[slot], form->formid, algorithm, 10.f, 0.f);
    m->enabled = TRUE;
    oma_add_masks_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    reload();
    return index;
}

int oma_engine_spot_set(int imgid, int index, float cx, float cy, float radius, float border, float sx, float sy, float opacity) {
    if (!isfinite(cx) || !isfinite(cy) || !isfinite(radius) || !isfinite(border) || !isfinite(sx) || !isfinite(sy) || !isfinite(opacity)) {
        set_error("invalid spot parameters", NULL); return -1;
    }
    if (load(imgid)) return -1;
    dt_iop_module_t *m = retouch_module();
    if (!m) { set_error("no retouch module", NULL); return -1; }
    dt_masks_form_t *form = NULL;
    dt_masks_point_group_t *pt = spot_entry(m, index, &form);
    if (!pt || !form) { set_error("no such spot", NULL); return -1; }
    if(form->type & DT_MASKS_CIRCLE) fill_shape(form, 1, cx, cy, radius, border, 0.f);
    else if(form->type & (DT_MASKS_BRUSH|DT_MASKS_PATH)) {
        if (!form->points) { set_error("spot has no points", NULL); return -1; }
        float *first=form->points->data;const float dx=cx-first[0],dy=cy-first[1];
        for(GList *l=form->points;l;l=l->next) {
            // Both mask structures start with corner, ctrl1, ctrl2.
            float *p=l->data;for(int k=0;k<6;k+=2){p[k]+=dx;p[k+1]+=dy;}
            if(form->type & DT_MASKS_BRUSH) {dt_masks_point_brush_t *b=l->data;b->border[0]=b->border[1]=fmaxf(.0005f,radius);b->hardness=fmaxf(.05f,1-border/fmaxf(radius,.0005f));}
            else {dt_masks_point_path_t *p=l->data;p->border[0]=p->border[1]=fmaxf(0,border);}
        }
    }
    form->source[0] = sx; form->source[1] = sy;
    pt->opacity = fminf(1.f, fmaxf(0.f, opacity));
    oma_add_masks_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

int oma_engine_spot_set_algorithm(int imgid, int index, int algorithm, float blur_radius, float fill_brightness) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = retouch_module();
    if (!m) { set_error("no retouch module", NULL); return -1; }
    dt_masks_form_t *form = NULL;
    if (!spot_entry(m, index, &form) || !form) { set_error("no such spot", NULL); return -1; }
    rt_form_data *forms = rt_forms_of(m);
    const int i = rt_index_of(m, form->formid);
    if (!forms || i < 0) { set_error("spot has no retouch entry", NULL); return -1; }
    if (algorithm < OMA_SPOT_CLONE || algorithm > OMA_SPOT_FILL) algorithm = OMA_SPOT_HEAL;
    const int scale=forms[i].scale;
    rt_fill(&forms[i], form->formid, algorithm, blur_radius, fill_brightness);
    forms[i].scale=scale;
    // The form's type says whether it has a source.
    const int clone = algorithm == OMA_SPOT_CLONE || algorithm == OMA_SPOT_HEAL;
    form->type = (form->type & ~(DT_MASKS_CLONE|DT_MASKS_NON_CLONE)) | (clone ? DT_MASKS_CLONE : DT_MASKS_NON_CLONE);
    oma_add_masks_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

int oma_engine_spot_remove(int imgid, int index) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = retouch_module();
    if (!m) { set_error("no retouch module", NULL); return -1; }
    dt_masks_form_t *grp = retouch_group(m, 0);
    dt_masks_form_t *form = NULL;
    dt_masks_point_group_t *pt = group_entry(grp, index, &form);
    if (!pt || !grp) { set_error("no such spot", NULL); return -1; }
    rt_form_data *forms = rt_forms_of(m);
    const int i = form ? rt_index_of(m, form->formid) : -1;
    if (forms && i >= 0) {
        // Compact the array the way the GUI does, so no hole is left.
        memmove(&forms[i], &forms[i + 1], sizeof(rt_form_data) * (RT_NO_FORMS - 1 - i));
        memset(&forms[RT_NO_FORMS - 1], 0, sizeof(rt_form_data));
    }
    grp->points = g_list_remove(grp->points, pt);
    free(pt);
    if (form) { g_dev.forms = g_list_remove(g_dev.forms, form); dt_masks_free_form(form); }
    if (!grp->points) m->enabled = FALSE;          // nothing left to do
    oma_add_masks_history_item(&g_dev, m, m->enabled, TRUE);
    dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

// ── parametric range masks ──────────────────────────────────────────────
// blendif packs one channel per bit, the same bit + 16 meaning "inverted",
// and four trapezoid nodes per channel in blendif_parameters. Which index
// holds luminance, hue and chroma depends on the module's blend
// colourspace, so ask the module rather than assuming.
static int range_channel(dt_iop_module_t *m, int channel) {
    const int cst = m->blend_params ? m->blend_params->blend_cst : DEVELOP_BLEND_CS_NONE;
    switch (channel) {
    case OMA_RANGE_LUMA:
        // L in Lab, gray in both RGB pipelines: index 0 either way.
        return cst == DEVELOP_BLEND_CS_NONE ? -1 : 0;
    case OMA_RANGE_HUE:
        if (cst == DEVELOP_BLEND_CS_LAB) return DEVELOP_BLENDIF_h_in;
        if (cst == DEVELOP_BLEND_CS_RGB_DISPLAY) return DEVELOP_BLENDIF_H_in;
        if (cst == DEVELOP_BLEND_CS_RGB_SCENE) return DEVELOP_BLENDIF_hz_in;
        return -1;
    case OMA_RANGE_CHROMA:
        if (cst == DEVELOP_BLEND_CS_LAB) return DEVELOP_BLENDIF_C_in;
        if (cst == DEVELOP_BLEND_CS_RGB_DISPLAY) return DEVELOP_BLENDIF_S_in;
        if (cst == DEVELOP_BLEND_CS_RGB_SCENE) return DEVELOP_BLENDIF_Cz_in;
        return -1;
    default: return -1;
    }
}

// The scene-referred luminance channel is LINEAR, so a slider straight
// onto it spends its first half on the deepest shadows: 0.22 linear is
// already mid-grey on screen. The UI works in display terms and the
// bridge applies the gamma, so "half way" means half way to a reader.
static int range_is_linear(dt_iop_module_t *m, int channel) {
    return channel == OMA_RANGE_LUMA && m->blend_params
           && m->blend_params->blend_cst == DEVELOP_BLEND_CS_RGB_SCENE;
}
static float range_to_engine(float v) { return powf(fmaxf(0.f, fminf(1.f, v)), 2.2f); }
static float range_to_ui(float v) { return powf(fmaxf(0.f, fminf(1.f, v)), 1.f / 2.2f); }

// One channel of one module's blendif, in UI terms, no history.
static int range_read(dt_iop_module_t *m, int channel, oma_range_info *info) {
    memset(info, 0, sizeof *info);
    const int ch = range_channel(m, channel);
    if (ch < 0) return -1;
    const dt_develop_blend_params_t *bp = m->blend_params;
    info->active = (bp->mask_mode & DEVELOP_MASK_CONDITIONAL) && (bp->blendif & (1u << ch)) ? 1 : 0;
    info->inverse = (bp->blendif & (1u << (ch + 16))) ? 1 : 0;
    const int lin = range_is_linear(m, channel);
    info->p0 = lin ? range_to_ui(bp->blendif_parameters[ch * 4 + 0]) : bp->blendif_parameters[ch * 4 + 0];
    info->p1 = lin ? range_to_ui(bp->blendif_parameters[ch * 4 + 1]) : bp->blendif_parameters[ch * 4 + 1];
    info->p2 = lin ? range_to_ui(bp->blendif_parameters[ch * 4 + 2]) : bp->blendif_parameters[ch * 4 + 2];
    info->p3 = lin ? range_to_ui(bp->blendif_parameters[ch * 4 + 3]) : bp->blendif_parameters[ch * 4 + 3];
    return 0;
}
static int range_write(dt_iop_module_t *m, int channel, int active, int inverse, float p0, float p1, float p2, float p3) {
    if (!isfinite(p0) || !isfinite(p1) || !isfinite(p2) || !isfinite(p3)) return -1;
    p0 = fminf(1.f, fmaxf(0.f, p0));
    p1 = fminf(1.f, fmaxf(0.f, p1));
    p2 = fminf(1.f, fmaxf(0.f, p2));
    p3 = fminf(1.f, fmaxf(0.f, p3));
    const int ch = range_channel(m, channel);
    if (ch < 0) return -1;
    dt_develop_blend_params_t *bp = m->blend_params;
    // Nodes must climb, or the trapezoid folds in on itself.
    if (p1 < p0) p1 = p0;
    if (p2 < p1) p2 = p1;
    if (p3 < p2) p3 = p2;
    const int lin = range_is_linear(m, channel);
    bp->blendif_parameters[ch * 4 + 0] = lin ? range_to_engine(p0) : p0;
    bp->blendif_parameters[ch * 4 + 1] = lin ? range_to_engine(p1) : p1;
    bp->blendif_parameters[ch * 4 + 2] = lin ? range_to_engine(p2) : p2;
    bp->blendif_parameters[ch * 4 + 3] = lin ? range_to_engine(p3) : p3;
    if (active) bp->blendif |= (1u << ch); else bp->blendif &= ~(1u << ch);
    if (inverse) bp->blendif |= (1u << (ch + 16)); else bp->blendif &= ~(1u << (ch + 16));
    // Any active channel switches the parametric half of the mask on; none
    // switches it off again, so a cleared range does not dim the module.
    const uint32_t any = bp->blendif & 0x0000ffffu;
    if (any) bp->mask_mode |= DEVELOP_MASK_ENABLED | DEVELOP_MASK_CONDITIONAL;
    else bp->mask_mode &= ~DEVELOP_MASK_CONDITIONAL;
    return 0;
}
// A member's blend follows the anchor: same group, same ranges (mapped
// into the member's own colourspace), same polarity.
static void stack_follow(dt_iop_module_t *anchor, dt_iop_module_t *member) {
    member->blend_params->mask_id = anchor->blend_params->mask_id;
    member->blend_params->mask_mode = DEVELOP_MASK_ENABLED
        | (anchor->blend_params->mask_mode & (DEVELOP_MASK_MASK | DEVELOP_MASK_CONDITIONAL));
    member->blend_params->mask_combine = anchor->blend_params->mask_combine;
    member->blend_params->blur_radius = anchor->blend_params->blur_radius;
    member->blend_params->feathering_radius = anchor->blend_params->feathering_radius;
    member->blend_params->feathering_guide = anchor->blend_params->feathering_guide;
    member->blend_params->feather_version = anchor->blend_params->feather_version;
    member->blend_params->contrast = anchor->blend_params->contrast;
    member->blend_params->brightness = anchor->blend_params->brightness;
    for (int ch = 0; ch < 3; ++ch) {
        oma_range_info ri;
        if (range_read(anchor, ch, &ri) == 0) range_write(member, ch, ri.active, ri.inverse, ri.p0, ri.p1, ri.p2, ri.p3);
    }
}
static void stack_follow_all(dt_iop_module_t *anchor) {
    dt_iop_module_t *members[OMA_STACK_MAX];
    const int n = stack_members(anchor, members, OMA_STACK_MAX);
    for (int i = 0; i < n; ++i) {
        stack_follow(anchor, members[i]);
        oma_add_masks_history_item(&g_dev, members[i], members[i]->enabled, TRUE);
    }
}

int oma_engine_range_get(int imgid, const char *op, int priority, int channel, oma_range_info *info) {
    memset(info, 0, sizeof *info);
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m || !m->blend_params) { set_error("no such instance of %s", op); return -1; }
    range_read(m, channel, info);
    return 0;
}

int oma_engine_range_set(int imgid, const char *op, int priority, int channel, int active, int inverse,
                         float p0, float p1, float p2, float p3) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m || !m->blend_params) { set_error("no such instance of %s", op); return -1; }
    if (range_write(m, channel, active, inverse, p0, p1, p2, p3) != 0) { set_error("%s cannot mask on that channel", op); return -1; }
    oma_add_masks_history_item(&g_dev, m, TRUE, TRUE);
    stack_follow_all(m);
    dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

int oma_engine_mask_get_invert(int imgid, const char *op, int priority) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m || !m->blend_params) { set_error("no such instance of %s", op); return -1; }
    return (m->blend_params->mask_combine & DEVELOP_COMBINE_INV) ? 1 : 0;
}

int oma_engine_mask_set_invert(int imgid, const char *op, int priority, int invert) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m || !m->blend_params) { set_error("no such instance of %s", op); return -1; }
    dt_develop_blend_params_t *bp = m->blend_params;
    // NORM_EXCL and INV_INCL are darktable's own inclusive/exclusive pair:
    // flipping the mask flips how the drawn and parametric halves meet too.
    bp->mask_combine = invert ? DEVELOP_COMBINE_INV_INCL : DEVELOP_COMBINE_NORM_EXCL;
    oma_add_masks_history_item(&g_dev, m, TRUE, TRUE);
    stack_follow_all(m);
    dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

int oma_engine_refine_get(int imgid, const char *op, int priority, oma_refine_info *info) {
    memset(info, 0, sizeof *info);
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m || !m->blend_params) { set_error("no such instance of %s", op); return -1; }
    const dt_develop_blend_params_t *bp = m->blend_params;
    info->blur = bp->blur_radius;
    info->feather = bp->feathering_radius;
    info->guide = (bp->feathering_guide == DEVELOP_MASK_GUIDE_OUT_BEFORE_BLUR || bp->feathering_guide == DEVELOP_MASK_GUIDE_OUT_AFTER_BLUR)
                  ? OMA_GUIDE_OUTPUT : OMA_GUIDE_INPUT;
    info->contrast = bp->contrast;
    info->brightness = bp->brightness;
    return 0;
}

int oma_engine_refine_set(int imgid, const char *op, int priority, const oma_refine_info *info) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m || !m->blend_params) { set_error("no such instance of %s", op); return -1; }
    dt_develop_blend_params_t *bp = m->blend_params;
    bp->blur_radius = fminf(100.f, fmaxf(0.f, info->blur));
    bp->feathering_radius = fminf(250.f, fmaxf(0.f, info->feather));
    // Feathering before the blur, the way darktable's GUI defaults it.
    bp->feathering_guide = info->guide == OMA_GUIDE_OUTPUT ? DEVELOP_MASK_GUIDE_OUT_BEFORE_BLUR : DEVELOP_MASK_GUIDE_IN_BEFORE_BLUR;
    bp->feather_version = 1;
    bp->contrast = fminf(1.f, fmaxf(-1.f, info->contrast));
    bp->brightness = fminf(1.f, fmaxf(-1.f, info->brightness));
    bp->mask_mode |= DEVELOP_MASK_ENABLED;
    oma_add_masks_history_item(&g_dev, m, TRUE, TRUE);
    stack_follow_all(m);
    dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

int oma_engine_image_size(int imgid, int *width, int *height) {
    if (width) *width = 0;
    if (height) *height = 0;
    if (load(imgid)) return -1;
    const dt_image_t *img = dt_image_cache_get(imgid, 'r');
    if (!img) { set_error("no such image", NULL); return -1; }
    const int w = img->final_width > 0 ? img->final_width : img->width;
    const int h = img->final_height > 0 ? img->final_height : img->height;
    dt_image_cache_read_release(img);
    if (width) *width = w;
    if (height) *height = h;
    return 0;
}

int oma_engine_is_scene_referred(int imgid) {
    if (load(imgid)) return -1;
    // Match the engine's automatic scene-referred preset selection. Linear
    // camera files (e.g. demosaiced DxO DNGs) carry S_RAW rather than RAW and
    // need the same exposure/tone treatment even though demosaic is off.
    return dt_image_is_rawprepare_supported(&g_dev.image_storage) ? 1 : 0;
}

int oma_engine_raw_calibration(int imgid, float matrix[9], float *white, float *highlight_bias, int geometry[6]) {
    if (load(imgid)) return -1;
    dt_iop_module_t *raw = find_module("rawprepare");
    const uint16_t *level = raw && raw->so->get_p ? raw->so->get_p(raw->params, "raw_white_point") : NULL;
    if (!level || *level <= 1) return -1;
    *white = *level;
    const dt_image_t *img = dt_image_cache_get(imgid, 'r');
    if (!img) return -1;
    geometry[0] = img->width; geometry[1] = img->height;
    const char *crop_fields[] = {"left", "top", "right", "bottom"};
    for(int i = 0; i < 4; ++i) {
        const int32_t *value = raw->so->get_p(raw->params, crop_fields[i]);
        geometry[i + 2] = value ? *value : 0;
    }
    *highlight_bias = isfinite(img->exif_highlight_preservation) ? CLAMP(img->exif_highlight_preservation, 0.f, 4.f) : 0.f;
    float energy = 0.f;
    for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) {
        const float value = img->adobe_XYZ_to_CAM[r][c];
        matrix[r * 3 + c] = value; energy += fabsf(value);
    }
    dt_image_cache_read_release(img);
    return isfinite(energy) && energy > 0.f ? 0 : -1;
}

// ── the local's adjustment stack ────────────────────────────────────────
static dt_iop_module_t *stack_member(dt_iop_module_t *anchor, const char *op) {
    dt_iop_module_t *members[OMA_STACK_MAX];
    const int n = stack_members(anchor, members, OMA_STACK_MAX);
    for (int i = 0; i < n; ++i) if (!strcmp(members[i]->op, op)) return members[i];
    return NULL;
}
// Writes one introspected field; no history.
static int set_field(dt_iop_module_t *m, const char *field, float value) {
    if (!m->so->get_f || !m->so->get_p) { set_error("%s has no introspection", m->op); return -1; }
    dt_introspection_field_t *f = m->so->get_f(field);
    void *p = f ? m->so->get_p(m->params, field) : NULL;
    if (!p) { set_error("no field %s", field); return -1; }
    return store_field(f, p, field, value);
}

int oma_engine_stack_param_get(int imgid, const char *anchor_op, int priority, const char *op, const char *field, oma_param_info *info) {
    memset(info, 0, sizeof *info);
    if (load(imgid)) return -1;
    dt_iop_module_t *anchor = find_instance(anchor_op, priority);
    if (!anchor) { set_error("no such instance of %s", anchor_op); return -1; }
    dt_iop_module_t *member = stack_member(anchor, op);
    if (!member) return 0;
    // Two independent, zero-centred colour-cast controls represented by
    // the native midtone wheel. Keep the native parameters as the sole
    // saved state, so history, copies and exports all agree.
    if (!strcmp(op, "colorbalancergb") && (!strcmp(field, "omaraw_warmth") || !strcmp(field, "omaraw_tint"))) {
        const int rc = oma_engine_param_get_instance(imgid, op, member->multi_priority, "midtones_C", info);
        float *h = float_field(member, "midtones_H"), *c = float_field(member, "midtones_C");
        if (rc || !h || !c) return -1;
        const double angle = (*h - 50.f) * M_PI / 180.0;
        info->value = *c * 1000.f * (!strcmp(field, "omaraw_warmth") ? cos(angle) : -sin(angle));
        info->min = -100; info->max = 100; info->def = 0;
        return 0;
    }
    const int result = oma_engine_param_get_instance(imgid, op, member->multi_priority, field, info);
    if (!strcmp(op, "lowpass") && !strcmp(field, "radius") && member->blend_params) {
        info->min = 0; info->max = 100; info->def = 0;
        if (member->blend_params->opacity == 0.f) info->value = 0;
    }
    return result;
}

int oma_engine_stack_param_set(int imgid, const char *anchor_op, int priority, const char *op, const char *field, float value) {
    if (!isfinite(value)) { set_error("invalid local adjustment", NULL); return -1; }
    if (load(imgid)) return -1;
    dt_iop_module_t *anchor = find_instance(anchor_op, priority);
    if (!anchor || !anchor->blend_params || !anchor->blend_params->mask_id) { set_error("no such local of %s", anchor_op); return -1; }
    dt_iop_module_t *member = stack_member(anchor, op);
    const gboolean created = !member;
    if (!member) {
        dt_iop_module_t *base = find_instance(op, 0);
        if (!base) base = find_module(op);
        if (!base) { set_error("no module %s", op); return -1; }
        if (stack_members(anchor, (dt_iop_module_t *[OMA_STACK_MAX]){0}, OMA_STACK_MAX) >= OMA_STACK_MAX) { set_error("the stack is full", NULL); return -1; }
        member = dt_dev_module_duplicate_ext(&g_dev, base, TRUE);
        if (!member) { set_error("could not add an instance of %s", op); return -1; }
        adopt_defaults(member, base);
        snprintf(member->multi_name, sizeof member->multi_name, "%s", anchor->multi_name);
        member->multi_name_hand_edited = TRUE;
        member->enabled = anchor->enabled;
        stack_follow(anchor, member);
    }
    // A local lowpass is the colour moiré tool. Blur only Lab chroma;
    // the blend preserves luminance detail. Zero uses opacity so toggling
    // the whole local back on cannot reintroduce a hidden blur.
    if (!strcmp(op, "lowpass") && !strcmp(field, "radius")) {
        value = fminf(100.f, fmaxf(0.f, value));
        member->blend_params->blend_cst = DEVELOP_BLEND_CS_LAB;
        member->blend_params->blend_mode = DEVELOP_BLEND_LAB_COLOR;
        member->blend_params->opacity = value > 0.f ? 100.f : 0.f;
        value = fmaxf(0.1f, value);
        set_field(member, "lowpass_algo", 0);
        set_field(member, "order", 0);
        set_field(member, "contrast", 1);
        set_field(member, "brightness", 0);
        set_field(member, "saturation", 1);
        set_field(member, "unbound", 1);
    }
    if (!strcmp(op, "colorbalancergb") && (!strcmp(field, "omaraw_warmth") || !strcmp(field, "omaraw_tint"))) {
        float *h = float_field(member, "midtones_H"), *c = float_field(member, "midtones_C");
        if (!h || !c) { if (created) { dt_dev_module_remove(&g_dev, member); reload(); } set_error("local colour controls unavailable", NULL); return -1; }
        const double angle = (*h - 50.f) * M_PI / 180.0;
        double warmth = *c * cos(angle), tint = -*c * sin(angle);
        if (!strcmp(field, "omaraw_warmth")) warmth = CLAMP(value, -100.f, 100.f) / 1000.;
        else tint = CLAMP(value, -100.f, 100.f) / 1000.;
        *c = hypot(warmth, tint);
        *h = *c < 1e-8f ? 0.f : fmod(atan2(-tint, warmth) * 180. / M_PI + 410., 360.);
    } else if (set_field(member, field, value) != 0) {
        if (created) { dt_dev_module_remove(&g_dev, member); reload(); }
        return -1;
    }
    if (created) oma_add_masks_history_item(&g_dev, member, member->enabled, TRUE);
    else oma_add_history_item(&g_dev, member, member->enabled, TRUE);
    dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

int oma_engine_local_set_enabled(int imgid, const char *op, int priority, int enabled) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_instance(op, priority);
    if (!m) { set_error("no such instance of %s", op); return -1; }
    dt_iop_module_t *mods[OMA_STACK_MAX + 1]; mods[0] = m;
    const int n = 1 + stack_members(m, mods + 1, OMA_STACK_MAX);
    for (int i = 0; i < n; ++i) {
        mods[i]->enabled = enabled ? TRUE : FALSE;
        oma_add_history_item(&g_dev, mods[i], enabled ? TRUE : FALSE, TRUE);
    }
    dt_dev_write_history(&g_dev);
    reload();
    return 0;
}

int oma_engine_param_get_instance(int imgid, const char *op, int priority, const char *field, oma_param_info *info) {
    memset(info, 0, sizeof *info);
    if (load(imgid)) return -1;
    dt_iop_module_t *m = priority ? find_instance(op, priority) : find_module(op);
    if (!m || !m->so->get_f || !m->so->get_p) return 0;
    dt_introspection_field_t *f = m->so->get_f(field);
    void *p = f ? m->so->get_p(m->params, field) : NULL;
    if (!p) return 0;
    info->found = 1; info->enabled = m->enabled; info->type = field_type(f);
    switch (info->type) {
    case 0: info->value = *(float *)p; info->min = f->Float.Min; info->max = f->Float.Max; info->def = f->Float.Default; break;
    case 1:
        if (f->header.type == DT_INTROSPECTION_TYPE_UINT) {
            info->value = (float)*(unsigned int *)p; info->min = (float)f->UInt.Min; info->max = (float)f->UInt.Max; info->def = (float)f->UInt.Default;
        } else {
            info->value = (float)*(int *)p; info->min = (float)f->Int.Min; info->max = (float)f->Int.Max; info->def = (float)f->Int.Default;
        }
        break;
    case 2: info->value = *(gboolean *)p ? 1.f : 0.f; info->max = 1; break;
    case 3: info->value = (float)*(int *)p; break;
    default: break;
    }
    return 0;
}

int oma_engine_param_set_instance(int imgid, const char *op, int priority, const char *field, float value) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = priority ? find_instance(op, priority) : find_module(op);
    if (!m || !m->so->get_f || !m->so->get_p) { set_error("no such instance of %s", op); return -1; }
    dt_introspection_field_t *f = m->so->get_f(field);
    void *p = f ? m->so->get_p(m->params, field) : NULL;
    if (!p) { set_error("no field %s", field); return -1; }
    if (store_field(f, p, field, value)) return -1;
    oma_add_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    return 0;
}

int oma_engine_module_set_enabled_instance(int imgid, const char *op, int priority, int enabled) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = priority ? find_instance(op, priority) : find_module(op);
    if (!m) { set_error("no such instance of %s", op); return -1; }
    m->enabled = enabled ? TRUE : FALSE;
    oma_add_history_item(&g_dev, m, enabled ? TRUE : FALSE, TRUE);
    dt_dev_write_history(&g_dev);
    return 0;
}

