// ── parameters ──────────────────────────────────────────────────────────
static dt_iop_module_t *find_module(const char *op) {
    for (GList *l = g_dev.iop; l; l = g_list_next(l)) {
        dt_iop_module_t *m = (dt_iop_module_t *)l->data;
        if (!strcmp(m->op, op) && m->multi_priority == 0) return m;
    }
    for (GList *l = g_dev.iop; l; l = g_list_next(l)) {
        dt_iop_module_t *m = (dt_iop_module_t *)l->data;
        if (!strcmp(m->op, op)) return m;
    }
    return NULL;
}

static int field_type(const dt_introspection_field_t *f) {
    switch (f->header.type) {
    case DT_INTROSPECTION_TYPE_FLOAT: return 0;
    case DT_INTROSPECTION_TYPE_INT: case DT_INTROSPECTION_TYPE_UINT: return 1;
    case DT_INTROSPECTION_TYPE_BOOL: return 2;
    case DT_INTROSPECTION_TYPE_ENUM: return 3;
    default: return 4;
    }
}

// darktable's generated accessors only name element zero. Walk array
// descriptors for the other elements, checking every dimension before access.
static void *numeric_field(dt_iop_module_t *m, const char *name, dt_introspection_field_t **field) {
    *field = NULL;
    if (!m || !m->so->get_f || !m->so->get_p || !name) return NULL;
    const char *bracket = strchr(name, '[');
    if (!bracket) {
        *field = m->so->get_f(name);
        return *field ? m->so->get_p(m->params, name) : NULL;
    }
    char base[128];
    const size_t n = bracket - name;
    if (!n || n >= sizeof base) return NULL;
    memcpy(base, name, n); base[n] = 0;
    dt_introspection_field_t *f = m->so->get_f(base);
    void *p = f ? m->so->get_p(m->params, base) : NULL;
    const char *s = bracket;
    while (p && *s == '[') {
        ++s;
        if (!g_ascii_isdigit(*s)) return NULL;
        char *end = NULL;
        const guint64 index = g_ascii_strtoull(s, &end, 10);
        if (!end || *end != ']' || index > G_MAXUINT) return NULL;
        p = dt_introspection_access_array(f, p, (unsigned)index, &f);
        s = end + 1;
    }
    if (p && *s == '.') {
        p = dt_introspection_get_child(f, p, s+1, &f);
        s += strlen(s);
    }
    if (*s || !p || (char *)p < (char *)m->params
        || (char *)p + f->header.size > (char *)m->params + m->params_size) return NULL;
    *field = f;
    return p;
}

static void append_numeric_fields(GString *names, dt_introspection_field_t *f, const char *path) {
    if (!f) return;
    if (f->header.type == DT_INTROSPECTION_TYPE_STRUCT) {
        for (dt_introspection_field_t **c = f->Struct.fields; c && *c; ++c) {
            char *name = *path ? g_strdup_printf("%s.%s", path, (*c)->header.field_name) : g_strdup((*c)->header.field_name);
            append_numeric_fields(names, *c, name); g_free(name);
        }
    } else if (f->header.type == DT_INTROSPECTION_TYPE_ARRAY) {
        for (size_t i = 0; i < f->Array.count; ++i) {
            char *name = g_strdup_printf("%s[%zu]", path, i);
            append_numeric_fields(names, f->Array.field, name); g_free(name);
        }
    } else if (field_type(f) < 4) { g_string_append(names, path); g_string_append_c(names, '\n'); }
}
// Only the three known tone mappers are serialized this way. Typed numeric
// rows keep snapshots readable and use the ordinary validated setters.
int oma_engine_tone_fields(int imgid, const char *op, char *out, int length) {
    if (!out || length <= 0 || (strcmp(op,"sigmoid") && strcmp(op,"filmicrgb") && strcmp(op,"basecurve"))) return -1;
    out[0] = 0;
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module(op);
    if (!m || !m->so->get_introspection) return -1;
    GString *names = g_string_new("");
    append_numeric_fields(names, m->so->get_introspection()->field, "");
    const int fits = names->len < (size_t)length;
    if (fits) g_strlcpy(out, names->str, length);
    g_string_free(names, TRUE); return fits ? 0 : -1;
}

static gboolean camera_look_op(const char *op) {
    return op && (!strcmp(op, "sigmoid") || !strcmp(op, "filmicrgb")
                  || !strcmp(op, "basecurve") || !strcmp(op, "colorbalancergb"));
}

int oma_engine_module_enabled(int imgid, const char *op) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module(op);
    return m ? !!m->enabled : -1;
}

char *oma_engine_match_signature(int imgid) {
    if (load(imgid)) return NULL;
    return preview_key(imgid);
}
int oma_engine_match_set(int imgid, const float *values, int count, int enabled) {
    if (!values || count != (int)(sizeof(oma_match_params)/sizeof(float))) {
        set_error("Invalid Image Match parameter layout", NULL); return -1;
    }
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module("omarawmatch");
    if (!m || (size_t)m->params_size != (size_t)count * sizeof(float)) { set_error("Image Match needs the updated engine", NULL); return -1; }
    for (int i = 0; i < count; ++i) if (!isfinite(values[i])) return -1;
    oma_match_params clamped;
    memcpy(&clamped, values, sizeof clamped);
    clamped.exposure = oma_match_clamp(clamped.exposure, -20.f, 20.f);
    clamped.warmth = oma_match_clamp(clamped.warmth, -10.f, 10.f);
    clamped.tint = oma_match_clamp(clamped.tint, -10.f, 10.f);
    if (!memcmp(m->params, &clamped, sizeof clamped) && !!m->enabled == !!enabled) return 0;
    if (oma_engine_begin_edit(imgid)) return -1;
    memcpy(m->params, &clamped, sizeof clamped); m->enabled = !!enabled;
    oma_add_history_item(&g_dev, m, FALSE, TRUE);
    dt_dev_write_history(&g_dev);
    return 0;
}

int oma_engine_camera_look_fields(int imgid, const char *op, char *out, int length) {
    if (!out || length <= 0 || !camera_look_op(op) || load(imgid)) return -1;
    out[0] = 0;
    dt_iop_module_t *m = find_module(op);
    if (!m || !m->so->get_introspection) return -1;
    GString *names = g_string_new("");
    append_numeric_fields(names, m->so->get_introspection()->field, "");
    const int fits = names->len < (size_t)length;
    if (fits) g_strlcpy(out, names->str, length);
    g_string_free(names, TRUE);
    return fits ? 0 : -1;
}

char *oma_engine_camera_style_fields(int imgid, const char *op, int version, const char *encoded) {
    if (!camera_look_op(op) || !encoded || strlen(encoded) > 16384 || load(imgid)) return NULL;
    dt_iop_module_t *m = find_module(op);
    // The styles and engine are shipped at the same pinned revision. Refuse
    // incompatible data rather than guessing at a different module layout.
    if (!m || !m->so->get_introspection || version != m->version()) return NULL;
    int size = 0;
    unsigned char *blob = dt_exif_xmp_decode(encoded, strlen(encoded), &size);
    if (!blob || size != m->params_size) { g_free(blob); return NULL; }
    dt_iop_module_t copy = *m;
    copy.params = blob;
    GString *names = g_string_new(""), *rows = g_string_new("");
    append_numeric_fields(names, m->so->get_introspection()->field, "");
    gchar **fields = g_strsplit(names->str, "\n", -1);
    gboolean valid = TRUE;
    for (int i = 0; fields[i] && *fields[i]; ++i) {
        dt_introspection_field_t *field = NULL;
        void *p = numeric_field(&copy, fields[i], &field);
        if (!p) { valid = FALSE; break; }
        const int type = field_type(field);
        const double value = type == 0 ? *(float *)p : *(int *)p;
        if (!isfinite(value) || type > 3) { valid = FALSE; break; }
        char number[G_ASCII_DTOSTR_BUF_SIZE];
        g_ascii_dtostr(number, sizeof number, value);
        g_string_append_printf(rows, "%s\t%s\n", fields[i], number);
    }
    g_strfreev(fields); g_string_free(names, TRUE); g_free(blob);
    if (!valid) { g_string_free(rows, TRUE); return NULL; }
    return g_string_free(rows, FALSE);
}

int oma_engine_param_get(int imgid, const char *op, const char *field, oma_param_info *info) {
    memset(info, 0, sizeof *info);
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module(op);
    if (!m || !m->so->get_f || !m->so->get_p) return 0;
    dt_introspection_field_t *f = NULL;
    void *p = numeric_field(m, field, &f);
    if (!p) return 0;
    info->found = 1;
    info->enabled = m->enabled;
    info->type = field_type(f);
    switch (info->type) {
    case 0: info->value = *(float *)p; info->min = f->Float.Min; info->max = f->Float.Max; info->def = f->Float.Default; break;
    case 1:
        if (f->header.type == DT_INTROSPECTION_TYPE_UINT) {
            info->value = (float)*(unsigned int *)p; info->min = (float)f->UInt.Min; info->max = (float)f->UInt.Max; info->def = (float)f->UInt.Default;
        } else {
            info->value = (float)*(int *)p; info->min = (float)f->Int.Min; info->max = (float)f->Int.Max; info->def = (float)f->Int.Default;
        }
        break;
    case 2: info->value = *(gboolean *)p ? 1.f : 0.f; info->min = 0; info->max = 1; info->def = 0; break;
    case 3: {
        info->value = (float)*(int *)p; info->def = (float)f->Enum.Default;
        int lo = 0, hi = 0, first = 1;
        for (dt_introspection_type_enum_tuple_t *t = f->Enum.values; t && t->name; ++t) {
            if (first || t->value < lo) lo = t->value;
            if (first || t->value > hi) hi = t->value;
            first = 0;
        }
        info->min = (float)lo; info->max = (float)hi;
        break;
    }
    default: break;
    }
    if (!strcmp(op, "omarawprint") && !strcmp(field, "base_tone"))
        info->value = dt_omaraw_print_base_tone(&g_dev, m);
    // Choices such as demosaic and input profile also have image-specific
    // defaults; the introspection enum's compile-time default is not enough.
    if (m->default_params && info->type <= 3) {
        const void *d = (char *)m->default_params + ((char *)p - (char *)m->params);
        if (info->type == 0) info->def = *(const float *)d;
        else if (f->header.type == DT_INTROSPECTION_TYPE_UINT) info->def = (float)*(const unsigned int *)d;
        else info->def = (float)*(const int *)d;
    }
    return 0;
}

static dt_introspection_field_t *enum_field(int imgid, const char *op, const char *field) {
    if (load(imgid)) return NULL;
    dt_iop_module_t *m = find_module(op);
    if (!m || !m->so->get_f) return NULL;
    dt_introspection_field_t *f = m->so->get_f(field);
    return f && f->header.type == DT_INTROSPECTION_TYPE_ENUM ? f : NULL;
}

int oma_engine_param_enum_count(int imgid, const char *op, const char *field) {
    dt_introspection_field_t *f = enum_field(imgid, op, field);
    return f ? (int)f->Enum.entries : 0;
}

const char *oma_engine_param_enum_option(int imgid, const char *op, const char *field, int index, int *value) {
    dt_introspection_field_t *f = enum_field(imgid, op, field);
    if (!f || index < 0 || index >= (int)f->Enum.entries) return NULL;
    const dt_introspection_type_enum_tuple_t *t = &f->Enum.values[index];
    if (value) *value = t->value;
    return t->description && *t->description ? t->description : t->name;
}

int oma_engine_begin_edit(int imgid) {
    if (load(imgid)) return -1;
    ++g_dev.focus_hash;
    g_new_step = TRUE;
    return 0;
}

// One value into one introspected field, the same way for every writer
// (the photo's modules, a local's instance, its stack members): finite,
// within the module's own limits, rounded for whole-number fields.
static int store_field(dt_introspection_field_t *f, void *p, const char *field, float value) {
    if (!isfinite(value)) { set_error("non-finite value for %s", field); return -1; }
    if (f->header.type == DT_INTROSPECTION_TYPE_UINT) {
        if (value < 0.f || value >= (float)UINT_MAX) { set_error("value out of range for %s", field); return -1; }
        if (f->UInt.Max > f->UInt.Min) value = fmaxf((float)f->UInt.Min, fminf((float)f->UInt.Max, value));
        *(unsigned int *)p = (unsigned int)(value + 0.5f);
        return 0;
    }
    if ((field_type(f) == 1 || field_type(f) == 3) && (value < (float)INT_MIN || value >= (float)INT_MAX)) { set_error("value out of range for %s", field); return -1; }
    // Within the module's own limits, whoever asks: a hand-edited preset or
    // a scripted value must not store what the module was never built for.
    if (field_type(f) == 0 && f->Float.Max > f->Float.Min) value = fmaxf(f->Float.Min, fminf(f->Float.Max, value));
    if (f->header.type == DT_INTROSPECTION_TYPE_INT && f->Int.Max > f->Int.Min) value = fmaxf((float)f->Int.Min, fminf((float)f->Int.Max, value));
    switch (field_type(f)) {
    case 0: *(float *)p = value; break;
    case 1: case 3: *(int *)p = (int)(value + (value >= 0 ? 0.5f : -0.5f)); break;
    case 2: *(gboolean *)p = value != 0; break;
    default: set_error("unsupported field type for %s", field); return -1;
    }
    return 0;
}

static void capture_print_baseline(dt_iop_module_t *m) {
    if (strcmp(m->op, "omarawprint") || m->enabled || !m->so->get_p) return;
    int *saved = m->so->get_p(m->params, "base_tone");
    if (!saved) return;
    *saved = 0;
    const char *ops[] = {"sigmoid", "filmicrgb", "basecurve"};
    for (int i = 0; i < 3; ++i) {
        dt_iop_module_t *tone = find_module(ops[i]);
        if (tone && tone->enabled) *saved |= 1 << i;
    }
}

int oma_engine_param_set(int imgid, const char *op, const char *field, float value) {
    if (!isfinite(value)) { set_error("non-finite value for %s", field); return -1; }
    if (!strcmp(op, "ashift") && (!strcmp(field, "rotation") || !strcmp(field, "lensshift_v") || !strcmp(field, "lensshift_h") || !strcmp(field, "cropmode"))
        && oma_engine_geometry_available()) return geometry_param_set(imgid, field, value);
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module(op);
    if (!m || !m->so->get_f || !m->so->get_p) { set_error("no module %s", op); return -1; }
    dt_introspection_field_t *f = NULL;
    void *p = numeric_field(m, field, &f);
    if (!p) { set_error("no field %s", field); return -1; }
    if(!strcmp(op,"rgblevels") && !strncmp(field,"levels[",7)) {
        int channel=-1,index=-1,n=0;
        if(sscanf(field,"levels[%d][%d]%n",&channel,&index,&n)!=2 || field[n] || channel<0 || channel>2 || index<0 || index>2) return -1;
        float levels[3];
        for(int i=0;i<3;++i){char name[32];snprintf(name,sizeof name,"levels[%d][%d]",channel,i);dt_introspection_field_t *fi=NULL;float *v=numeric_field(m,name,&fi);if(!v)return -1;levels[i]=*v;}
        const float lo=index?levels[index-1]+.0001f:0, hi=index<2?levels[index+1]-.0001f:1;
        levels[index]=fmaxf(lo,fminf(hi,value));
        return oma_engine_levels_set(imgid,channel,levels[0],levels[1],levels[2]);
    }
    if((!strcmp(op,"denoiseprofile") || !strcmp(op,"atrous")) && !strncmp(field,"y[",2) && (value<0 || value>1)) return -1;
    if(!strcmp(op,"retouch") && ((!strcmp(field,"num_scales") && (value<0 || value>15)) || (!strcmp(field,"curr_scale") && (value<0 || value>16)))) return -1;
    if (strcmp(field, "base_tone")) capture_print_baseline(m);
    if (store_field(f, p, field, value)) return -1;
    // The native lens module otherwise renders its automatic defaults, even
    // when the stored scale/correction values have changed. Its GTK callbacks
    // set this flag; our controls and restored recipes must do the same.
    if (!strcmp(op, "lens")) {
        gboolean *configured = m->so->get_p(m->params, "has_been_set");
        if (configured) *configured = TRUE;
    }
    oma_add_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    return 0;
}

// ── tone curves over rgbcurve ───────────────────────────────────────────
#include "common/curve_tools.h"
#define OMA_CURVE_CHANNELS 3

typedef struct { float x, y; } oma_curve_node;
typedef struct {
    dt_iop_module_t *m;
    oma_curve_node *nodes;   // [3][20]
    int *num, *type, *autoscale;
    gboolean *compensate;
} oma_curve_fields;

static int curve_fields(int imgid, oma_curve_fields *cf) {
    memset(cf, 0, sizeof *cf);
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module("rgbcurve");
    if (!m || !m->so->get_f || !m->so->get_p) { set_error("no rgb curve module", NULL); return -1; }
    dt_introspection_field_t *fn = m->so->get_f("curve_nodes"), *fc = m->so->get_f("curve_num_nodes"),
                             *ft = m->so->get_f("curve_type"), *fa = m->so->get_f("curve_autoscale"),
                             *fg = m->so->get_f("compensate_middle_grey");
    if (!fn || !fc || !ft || !fa || !fg) { set_error("rgb curve fields missing", NULL); return -1; }
    char *base = (char *)m->params;
    cf->m = m;
    cf->nodes = (oma_curve_node *)(base + fn->header.offset);
    cf->num = (int *)(base + fc->header.offset);
    cf->type = (int *)(base + ft->header.offset);
    cf->autoscale = (int *)(base + fa->header.offset);
    cf->compensate = (gboolean *)(base + fg->header.offset);
    return 0;
}

int oma_engine_curve_get(int imgid, int channel, oma_curve_info *info) {
    memset(info, 0, sizeof *info);
    oma_curve_fields cf;
    if (curve_fields(imgid, &cf)) return -1;
    if (channel < 0 || channel >= OMA_CURVE_CHANNELS) { set_error("no such curve channel", NULL); return -1; }
    info->found = 1;
    info->enabled = cf.m->enabled;
    info->linked = *cf.autoscale == 0;
    info->type = cf.type[channel];
    int n = cf.num[channel];
    if (n < 0) n = 0;
    if (n > OMA_CURVE_MAX) n = OMA_CURVE_MAX;
    info->count = n;
    for (int i = 0; i < n; ++i) { info->x[i] = cf.nodes[channel * OMA_CURVE_MAX + i].x; info->y[i] = cf.nodes[channel * OMA_CURVE_MAX + i].y; }
    return 0;
}

static void curve_write(oma_curve_fields *cf, int channel, const float *x, const float *y, int count, int type) {
    // sorted by x, clamped to the unit square
    float xs[OMA_CURVE_MAX], ys[OMA_CURVE_MAX];
    for (int i = 0; i < count; ++i) { xs[i] = fminf(1.f, fmaxf(0.f, x[i])); ys[i] = fminf(1.f, fmaxf(0.f, y[i])); }
    for (int i = 1; i < count; ++i) {
        const float kx = xs[i], ky = ys[i]; int j = i - 1;
        while (j >= 0 && xs[j] > kx) { xs[j + 1] = xs[j]; ys[j + 1] = ys[j]; --j; }
        xs[j + 1] = kx; ys[j + 1] = ky;
    }
    for (int i = 0; i < count; ++i) { cf->nodes[channel * OMA_CURVE_MAX + i].x = xs[i]; cf->nodes[channel * OMA_CURVE_MAX + i].y = ys[i]; }
    cf->num[channel] = count;
    cf->type[channel] = type;
}

int oma_engine_curve_set(int imgid, int channel, const float *x, const float *y, int count, int type) {
    oma_curve_fields cf;
    if (curve_fields(imgid, &cf)) return -1;
    if (channel < 0 || channel >= OMA_CURVE_CHANNELS) { set_error("no such curve channel", NULL); return -1; }
    if (count < 2 || count > OMA_CURVE_MAX) { set_error("a curve needs 2 to 20 nodes", NULL); return -1; }
    if (type < CUBIC_SPLINE || type > MONOTONE_HERMITE) { set_error("unknown curve type", NULL); return -1; }
    // First touch of a fresh module: mid grey at 0.5, the way the editor draws it.
    if (!cf.m->enabled) *cf.compensate = TRUE;
    curve_write(&cf, channel, x, y, count, type);
    oma_add_history_item(&g_dev, cf.m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    return 0;
}

int oma_engine_curve_draw(int imgid, int which, const float *x, const float *y, int count, int type) {
    oma_curve_fields cf;
    if (curve_fields(imgid, &cf)) return -1;
    if (which < 0 || which > OMA_CURVE_CHANNELS) { set_error("no such curve", NULL); return -1; }
    if (count < 2 || count > OMA_CURVE_MAX) { set_error("a curve needs 2 to 20 nodes", NULL); return -1; }
    if (type < CUBIC_SPLINE || type > MONOTONE_HERMITE) { set_error("unknown curve type", NULL); return -1; }
    if (which && *cf.autoscale == 0) for (int ch = 1; ch < OMA_CURVE_CHANNELS; ++ch) {
        memcpy(cf.nodes + ch * OMA_CURVE_MAX, cf.nodes, OMA_CURVE_MAX * sizeof *cf.nodes);
        cf.num[ch] = cf.num[0]; cf.type[ch] = cf.type[0];
    }
    *cf.autoscale = which ? 1 : 0;
    if (!cf.m->enabled) *cf.compensate = TRUE;
    curve_write(&cf, which ? which - 1 : 0, x, y, count, type);
    oma_add_history_item(&g_dev, cf.m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    return 0;
}

int oma_engine_curve_set_linked(int imgid, int linked) {
    oma_curve_fields cf;
    if (curve_fields(imgid, &cf)) return -1;
    const int was = *cf.autoscale == 0;
    if (was == (linked != 0)) return 0;
    if (!linked) {
        // The shared curve becomes each channel's own.
        for (int ch = 1; ch < OMA_CURVE_CHANNELS; ++ch) {
            for (int i = 0; i < OMA_CURVE_MAX; ++i) cf.nodes[ch * OMA_CURVE_MAX + i] = cf.nodes[i];
            cf.num[ch] = cf.num[0]; cf.type[ch] = cf.type[0];
        }
    }
    *cf.autoscale = linked ? 0 : 1;
    if (!cf.m->enabled) *cf.compensate = TRUE;
    oma_add_history_item(&g_dev, cf.m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    return 0;
}

int oma_engine_curve_sample(int imgid, int channel, float *y, int res) {
    oma_curve_info ci;
    if (oma_engine_curve_get(imgid, channel, &ci)) return -1;
    if (res <= 0 || !y) return -1;
    if (ci.count < 2) { for (int k = 0; k < res; ++k) y[k] = res > 1 ? (float)k / (float)(res - 1) : 0.f; return 0; }
    float *tangents = interpolate_set(ci.count, ci.x, ci.y, (unsigned)ci.type);
    if (!tangents) { set_error("curve interpolation failed", NULL); return -1; }
    for (int k = 0; k < res; ++k) {
        const float x = res > 1 ? (float)k / (float)(res - 1) : 0.f;
        float v;
        if (x <= ci.x[0]) v = ci.y[0];
        else if (x >= ci.x[ci.count - 1]) v = ci.y[ci.count - 1];
        else v = interpolate_val(ci.count, ci.x, x, ci.y, tangents, (unsigned)ci.type);
        y[k] = fminf(1.f, fmaxf(0.f, v));
    }
    free(tangents);
    return 0;
}

// ── the Luma curve over omarawcurve ─────────────────────────────────────
static dt_iop_module_t *luma_curve_module(int imgid) {
    if (load(imgid)) return NULL;
    dt_iop_module_t *m = find_module("omarawcurve");
    if (!m || (size_t)m->params_size != sizeof(oma_luma_curve)) { set_error("The Luma curve needs the updated engine", NULL); return NULL; }
    return m;
}

int oma_engine_luma_curve_get(int imgid, oma_curve_info *info) {
    memset(info, 0, sizeof *info);
    dt_iop_module_t *m = luma_curve_module(imgid);
    if (!m) return -1;
    const oma_luma_curve *p = (const oma_luma_curve *)m->params;
    info->found = 1;
    info->enabled = m->enabled;
    info->type = CUBIC_SPLINE;
    info->count = CLAMP(p->count, 0, OMA_PC_NODES);
    for (int i = 0; i < info->count; ++i) { info->x[i] = p->x[i]; info->y[i] = p->y[i]; }
    return 0;
}

int oma_engine_luma_curve_set(int imgid, const float *x, const float *y, int count) {
    dt_iop_module_t *m = luma_curve_module(imgid);
    if (!m) return -1;
    if (count < 2 || count > OMA_PC_NODES) { set_error("a curve needs 2 to 20 nodes", NULL); return -1; }
    float xs[OMA_PC_NODES] = { 0 }, ys[OMA_PC_NODES] = { 0 };
    for (int i = 0; i < count; ++i) {
        if (!isfinite(x[i]) || !isfinite(y[i])) { set_error("non-finite curve node", NULL); return -1; }
        const float kx = oma_pc_clamp(x[i]), ky = oma_pc_clamp(y[i]);
        int j = i - 1;
        while (j >= 0 && xs[j] > kx) { xs[j + 1] = xs[j]; ys[j + 1] = ys[j]; --j; }
        xs[j + 1] = kx; ys[j + 1] = ky;
    }
    for (int i = 1; i < count; ++i) if (xs[i] - xs[i - 1] < 1e-4f) { set_error("two curve nodes share a position", NULL); return -1; }
    oma_luma_curve *p = (oma_luma_curve *)m->params;
    memcpy(p->x, xs, sizeof xs);
    memcpy(p->y, ys, sizeof ys);
    p->count = count;
    oma_add_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    return 0;
}

int oma_engine_luma_curve_sample(int imgid, float *y, int res) {
    oma_curve_info ci;
    if (res < 2 || !y || oma_engine_luma_curve_get(imgid, &ci)) return -1;
    oma_pc_sample(ci.x, ci.y, ci.count, y, res);
    return 0;
}

// ── parametric curve over tonecurve (L channel) ─────────────────────────
typedef struct { dt_iop_module_t *m; oma_curve_node *nodes; int *num, *type, *autoscale; } oma_lcurve_fields;

static int lcurve_fields(int imgid, oma_lcurve_fields *lf) {
    memset(lf, 0, sizeof *lf);
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module("tonecurve");
    if (!m || !m->so->get_f || !m->so->get_p) { set_error("no tone curve module", NULL); return -1; }
    dt_introspection_field_t *fn = m->so->get_f("tonecurve"), *fc = m->so->get_f("tonecurve_nodes"), *ft = m->so->get_f("tonecurve_type"),
                             *fa = m->so->get_f("tonecurve_autoscale_ab");
    if (!fn || !fc || !ft || !fa) { set_error("tone curve fields missing", NULL); return -1; }
    char *base = (char *)m->params;
    lf->m = m;
    lf->autoscale = (int *)(base + fa->header.offset);
    lf->nodes = (oma_curve_node *)(base + fn->header.offset);
    lf->num = (int *)(base + fc->header.offset);
    lf->type = (int *)(base + ft->header.offset);
    return 0;
}

int oma_engine_lcurve_get(int imgid, oma_curve_info *info) {
    memset(info, 0, sizeof *info);
    oma_lcurve_fields lf;
    if (lcurve_fields(imgid, &lf)) return -1;
    info->found = 1;
    info->enabled = lf.m->enabled;
    info->linked = 1;
    info->type = lf.type[0];
    int n = lf.num[0];
    if (n < 0) n = 0;
    if (n > OMA_CURVE_MAX) n = OMA_CURVE_MAX;
    info->count = n;
    for (int i = 0; i < n; ++i) { info->x[i] = lf.nodes[i].x; info->y[i] = lf.nodes[i].y; }
    return 0;
}

int oma_engine_lcurve_set(int imgid, const float *x, const float *y, int count) {
    oma_lcurve_fields lf;
    if (lcurve_fields(imgid, &lf)) return -1;
    if (count < 2 || count > OMA_CURVE_MAX) { set_error("a curve needs 2 to 20 nodes", NULL); return -1; }
    float xs[OMA_CURVE_MAX], ys[OMA_CURVE_MAX];
    for (int i = 0; i < count; ++i) { xs[i] = fminf(1.f, fmaxf(0.f, x[i])); ys[i] = fminf(1.f, fmaxf(0.f, y[i])); }
    for (int i = 1; i < count; ++i) {
        const float kx = xs[i], ky = ys[i]; int j = i - 1;
        while (j >= 0 && xs[j] > kx) { xs[j + 1] = xs[j]; ys[j + 1] = ys[j]; --j; }
        xs[j + 1] = kx; ys[j + 1] = ky;
    }
    for (int i = 0; i < count; ++i) { lf.nodes[i].x = xs[i]; lf.nodes[i].y = ys[i]; }
    lf.num[0] = count;
    lf.type[0] = MONOTONE_HERMITE;
    lf.m->enabled = TRUE;
    oma_add_history_item(&g_dev, lf.m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    return 0;
}

// ── Lab colour curves over tonecurve (a and b channels) ─────────────────
enum { OMA_TONECURVE_LAB_INDEPENDENT = 0, OMA_TONECURVE_RGB_LINKED = 3 }; // dt_iop_tonecurve_autoscale_t

static gboolean labcurve_straight(const oma_lcurve_fields *lf, int channel) {
    const int n = lf->num[channel];
    for (int i = 0; i < n && i < OMA_CURVE_MAX; ++i)
        if (fabsf(lf->nodes[channel * OMA_CURVE_MAX + i].y - lf->nodes[channel * OMA_CURVE_MAX + i].x) > 1e-5f) return FALSE;
    return TRUE;
}

int oma_engine_labcurve_get(int imgid, int channel, oma_curve_info *info) {
    memset(info, 0, sizeof *info);
    oma_lcurve_fields lf;
    if (lcurve_fields(imgid, &lf)) return -1;
    if (channel < 1 || channel > 2) { set_error("no such Lab curve", NULL); return -1; }
    info->found = 1;
    info->enabled = lf.m->enabled;
    info->linked = *lf.autoscale != OMA_TONECURVE_LAB_INDEPENDENT;
    info->type = lf.type[channel];
    int n = lf.num[channel];
    if (n < 0) n = 0;
    if (n > OMA_CURVE_MAX) n = OMA_CURVE_MAX;
    info->count = n;
    for (int i = 0; i < n; ++i) { info->x[i] = lf.nodes[channel * OMA_CURVE_MAX + i].x; info->y[i] = lf.nodes[channel * OMA_CURVE_MAX + i].y; }
    return 0;
}

static int labcurve_write(oma_lcurve_fields *lf, int channel, const float *x, const float *y, int count, int type) {
    if (channel < 1 || channel > 2) { set_error("no such Lab curve", NULL); return -1; }
    if (count < 2 || count > OMA_CURVE_MAX) { set_error("a curve needs 2 to 20 nodes", NULL); return -1; }
    if (type < CUBIC_SPLINE || type > MONOTONE_HERMITE) { set_error("unknown curve type", NULL); return -1; }
    float xs[OMA_CURVE_MAX], ys[OMA_CURVE_MAX];
    for (int i = 0; i < count; ++i) { xs[i] = fminf(1.f, fmaxf(0.f, x[i])); ys[i] = fminf(1.f, fmaxf(0.f, y[i])); }
    for (int i = 1; i < count; ++i) {
        const float kx = xs[i], ky = ys[i]; int j = i - 1;
        while (j >= 0 && xs[j] > kx) { xs[j + 1] = xs[j]; ys[j + 1] = ys[j]; --j; }
        xs[j + 1] = kx; ys[j + 1] = ky;
    }
    for (int i = 0; i < count; ++i) { lf->nodes[channel * OMA_CURVE_MAX + i].x = xs[i]; lf->nodes[channel * OMA_CURVE_MAX + i].y = ys[i]; }
    lf->num[channel] = count;
    lf->type[channel] = type;
    return 0;
}
static void labcurve_commit(oma_lcurve_fields *lf) {
    *lf->autoscale = labcurve_straight(lf, 1) && labcurve_straight(lf, 2) ? OMA_TONECURVE_RGB_LINKED : OMA_TONECURVE_LAB_INDEPENDENT;
    lf->m->enabled = TRUE;
    oma_add_history_item(&g_dev, lf->m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
}

int oma_engine_labcurve_set(int imgid, int channel, const float *x, const float *y, int count, int type) {
    oma_lcurve_fields lf;
    if (lcurve_fields(imgid, &lf)) return -1;
    if (labcurve_write(&lf, channel, x, y, count, type)) return -1;
    labcurve_commit(&lf);
    return 0;
}

int oma_engine_labcurves_set(int imgid, const float *xa, const float *ya, int na, const float *xb, const float *yb, int nb, int type) {
    oma_lcurve_fields lf;
    if (lcurve_fields(imgid, &lf)) return -1;
    if (na < 2 || na > OMA_CURVE_MAX || nb < 2 || nb > OMA_CURVE_MAX) { set_error("a curve needs 2 to 20 nodes", NULL); return -1; }
    if (labcurve_write(&lf, 1, xa, ya, na, type) || labcurve_write(&lf, 2, xb, yb, nb, type)) return -1;
    labcurve_commit(&lf);
    return 0;
}

int oma_engine_labcurve_sample(int imgid, int channel, float *y, int res) {
    oma_curve_info ci;
    if (oma_engine_labcurve_get(imgid, channel, &ci)) return -1;
    if (res <= 0 || !y) return -1;
    if (ci.count < 2) { for (int k = 0; k < res; ++k) y[k] = res > 1 ? (float)k / (float)(res - 1) : 0.f; return 0; }
    float *tangents = interpolate_set(ci.count, ci.x, ci.y, (unsigned)ci.type);
    if (!tangents) { set_error("curve interpolation failed", NULL); return -1; }
    for (int k = 0; k < res; ++k) {
        const float x = res > 1 ? (float)k / (float)(res - 1) : 0.f;
        float v;
        if (x <= ci.x[0]) v = ci.y[0];
        else if (x >= ci.x[ci.count - 1]) v = ci.y[ci.count - 1];
        else v = interpolate_val(ci.count, ci.x, x, ci.y, tangents, (unsigned)ci.type);
        y[k] = fminf(1.f, fmaxf(0.f, v));
    }
    free(tangents);
    return 0;
}

// ── crop ────────────────────────────────────────────────────────────────
static float *float_field(dt_iop_module_t *m, const char *field);
typedef struct { dt_iop_module_t *m; float *cx, *cy, *cw, *ch; int *rn, *rd; } oma_crop_fields;

static int crop_fields(int imgid, oma_crop_fields *cf) {
    memset(cf, 0, sizeof *cf);
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module("crop");
    if (!m || !m->so->get_f || !m->so->get_p) { set_error("no crop module", NULL); return -1; }
    cf->m = m;
    cf->cx = float_field(m, "cx"); cf->cy = float_field(m, "cy"); cf->cw = float_field(m, "cw"); cf->ch = float_field(m, "ch");
    dt_introspection_field_t *fn = m->so->get_f("ratio_n"), *fd = m->so->get_f("ratio_d");
    cf->rn = fn ? (int *)m->so->get_p(m->params, "ratio_n") : NULL;
    cf->rd = fd ? (int *)m->so->get_p(m->params, "ratio_d") : NULL;
    if (!cf->cx || !cf->cy || !cf->cw || !cf->ch || !cf->rn || !cf->rd) { set_error("crop fields missing", NULL); return -1; }
    return 0;
}

int oma_engine_crop_get(int imgid, oma_crop_info *info) {
    memset(info, 0, sizeof *info);
    oma_crop_fields cf;
    if (crop_fields(imgid, &cf)) return -1;
    info->found = 1;
    info->enabled = cf.m->enabled;
    info->cx = *cf.cx; info->cy = *cf.cy; info->cw = *cf.cw; info->ch = *cf.ch;
    // A module never touched reports zero extents; the frame is the whole picture.
    if (!cf.m->enabled && info->cw <= info->cx) { info->cx = 0; info->cy = 0; info->cw = 1; info->ch = 1; }
    info->ratio_n = *cf.rn; info->ratio_d = *cf.rd;
    {
        const dt_image_t *img = &g_dev.image_storage;
        const int pw = img->p_width > 0 ? img->p_width : img->width, ph = img->p_height > 0 ? img->p_height : img->height;
        info->orientation = dt_image_orientation(img);
        dt_iop_module_t *flip = find_module("flip");
        if(flip) {
            const int *value = flip->so->get_p ? flip->so->get_p(flip->params, "orientation") : NULL;
            info->orientation = !flip->enabled ? ORIENTATION_NONE
                : value && *value != ORIENTATION_NULL ? *value : dt_image_orientation(img);
        }
        const int swap = (info->orientation & ORIENTATION_SWAP_XY) != 0;
        info->orig_w = swap ? ph : pw; info->orig_h = swap ? pw : ph;
    }
    return 0;
}

int oma_engine_crop_set(int imgid, float cx, float cy, float cw, float ch, int ratio_n, int ratio_d) {
    oma_crop_fields cf;
    if (crop_fields(imgid, &cf)) return -1;
    cx = fminf(1.f, fmaxf(0.f, cx)); cy = fminf(1.f, fmaxf(0.f, cy));
    cw = fminf(1.f, fmaxf(0.f, cw)); ch = fminf(1.f, fmaxf(0.f, ch));
    if (cw - cx < 0.01f || ch - cy < 0.01f) { set_error("crop too small", NULL); return -1; }
    *cf.cx = cx; *cf.cy = cy; *cf.cw = cw; *cf.ch = ch; *cf.rn = ratio_n; *cf.rd = ratio_d;
    const int identity = cx <= 0.f && cy <= 0.f && cw >= 1.f && ch >= 1.f;
    cf.m->enabled = identity ? FALSE : TRUE;
    oma_add_history_item(&g_dev, cf.m, identity ? FALSE : TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    return 0;
}

int oma_engine_render_uncropped(int imgid, int max_w, int max_h, float **out, int *w, int *h) {
    return render_preview(imgid, 0, 1, max_w, max_h, out, w, h);
}

typedef int (*oma_geometry_fn)(void *, int, int, float *, int, int, int, int, const float *, int);
static oma_geometry_fn geometry_function(dt_iop_module_t *m) {
    oma_geometry_fn fn = NULL;
    if (m && m->so && m->so->module) g_module_symbol(m->so->module, "omaraw_geometry_v1", (gpointer *)&fn);
    return fn;
}
int oma_engine_geometry_available(void) {
    return g_inited && geometry_function(find_module("ashift")) != NULL;
}
int oma_engine_geometry_crop_mode(int imgid) {
    if (load(imgid)) return 0;
    dt_iop_module_t *m = find_module("ashift");
    const int *mode = m && m->so->get_p ? m->so->get_p(m->params, "cropmode") : NULL;
    return mode ? CLAMP(*mode, 0, 2) : 0;
}
static dt_dev_pixelpipe_iop_t *geometry_piece(oma_preview_cache *cache) {
    if (cache) for (GList *l = cache->pipe.nodes; l; l = l->next) {
        dt_dev_pixelpipe_iop_t *piece = l->data;
        if (!strcmp(piece->module->op, "ashift")) return piece;
    }
    return NULL;
}
static int geometry_error(int rc) {
    if (rc == 2) set_error("Not enough distinct lines. Draw two vertical or two horizontal guides, or try a different correction.", NULL);
    else if (rc == 3) set_error("No reliable correction found. Try drawing guides along clear edges.", NULL);
    else if (rc == 4) set_error("Could not find a usable crop. Reduce the perspective correction.", NULL);
    else set_error("Could not analyse the image geometry.", NULL);
    return -1;
}
int oma_engine_geometry(int imgid, int operation, int crop_mode, const float *guides, int count) {
    if (operation < 0 || operation > 6 || crop_mode < 0 || crop_mode > 2 || count < 0 || count > 4
        || (operation == 5 && (!guides || count < 2))) return geometry_error(2);
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module("ashift");
    oma_geometry_fn fn = geometry_function(m);
    if (!fn) { set_error("Geometry tools need the updated OmaRAW engine.", NULL); return -1; }
    // Use a private, uncropped context for coordinates. Never append temporary
    // history or write a database merely to analyse an image.
    oma_preview_cache *cache = prepare_preview(imgid, 0, 1, 0);
    dt_dev_pixelpipe_iop_t *piece = geometry_piece(cache);
    if (!piece || piece->buf_in.width < 8 || piece->buf_in.height < 8) return geometry_error(1);
    // prepare_preview may call source_available() and reload g_dev, invalidating m.
    if (load(imgid)) return -1;
    m = find_module("ashift");
    fn = geometry_function(m);
    if (!m || !fn || !m->so->get_p) return geometry_error(1);
    const int width = piece->buf_in.width, height = piece->buf_in.height;
    float lines[20] = {0};
    if (operation == 5) {
        for (int i = 0; i < count; ++i) {
            float points[4];
            for (int j = 0; j < 4; ++j) {
                if (!isfinite(guides[i*4+j]) || guides[i*4+j] < 0 || guides[i*4+j] > 1) return geometry_error(1);
                points[j] = guides[i*4+j] * (j % 2 ? cache->pipe.processed_height : cache->pipe.processed_width);
            }
            // Includes orientation AFTER ashift, current perspective and its
            // internal crop. Guides remain correct on portrait and rotated RAWs.
            if (!dt_dev_distort_backtransform_plus(&cache->dev, &cache->pipe, piece->module->iop_order,
                DT_DEV_TRANSFORM_DIR_FORW_INCL, points, 2)) return geometry_error(1);
            for (int j = 0; j < 4; ++j) lines[i*5+j] = points[j] / (j % 2 ? height : width);
            lines[i*5+4] = fabsf(points[3]-points[1]) > fabsf(points[2]-points[0]) ? 1.f : 0.f;
        }
    }
    if (operation == 2 || operation == 3) {
        float axis[4] = { cache->pipe.processed_width * .5f, cache->pipe.processed_height * .4f,
                          cache->pipe.processed_width * .5f, cache->pipe.processed_height * .6f };
        if (!dt_dev_distort_backtransform_plus(&cache->dev, &cache->pipe, piece->module->iop_order,
            DT_DEV_TRANSFORM_DIR_FORW_EXCL, axis, 2)) return geometry_error(1);
        if (fabsf(axis[2]-axis[0]) > fabsf(axis[3]-axis[1])) operation = operation == 2 ? 3 : 2;
    }
    void *params = g_memdup2(m->params, m->params_size);
    // Disabled modules can retain old parameters in history. The picture's
    // effective transform is neutral in that case.
    if (!m->enabled) {
        const char *fields[] = {"rotation", "lensshift_v", "lensshift_h", "shear", "cl", "ct"};
        for (int i = 0; i < 6; ++i) { float *fp = m->so->get_p(params, fields[i]); if (fp) *fp = 0; }
        float *cr = m->so->get_p(params, "cr"), *cb = m->so->get_p(params, "cb");
        if (cr) *cr = 1;
        if (cb) *cb = 1;
    }
    float *buffer = NULL; int rw = 0, rh = 0;
    if (operation >= 1 && operation <= 4) {
        // Geometry-neutral, unrotated analysis image, bounded at 1600 pixels.
        const int rc = render_preview(imgid, 0, 2, 1600, 1600, &buffer, &rw, &rh);
        if (rc) { g_free(params); free(buffer); return rc; }
        if (load(imgid)) { g_free(params); free(buffer); return -1; }
        m = find_module("ashift");
        if (!m) { g_free(params); free(buffer); return geometry_error(1); }
    }
    if (preview_cancelled()) { free(buffer); g_free(params); return OMA_ENGINE_CANCELLED; }
    const int rc = fn(params, width, height, buffer, rw, rh, operation, crop_mode, lines, count);
    free(buffer);
    if (preview_cancelled()) { g_free(params); return OMA_ENGINE_CANCELLED; }
    if (!rc) {
        memcpy(m->params, params, m->params_size);
        // Force a new undo boundary, including repeated geometry actions.
        ++g_dev.focus_hash;
        m->enabled = TRUE;
        oma_add_history_item(&g_dev, m, TRUE, TRUE);
        dt_dev_write_history(&g_dev);
    }
    g_free(params);
    if (operation == 1 && (rc == 2 || rc == 3)) {
        set_error("Auto level could not find reliable lines. The photo is unchanged; use Draw level line to straighten it.", NULL);
        return -1;
    }
    return rc ? geometry_error(rc) : 0;
}
static int geometry_param_set(int imgid, const char *field, float value) {
    oma_param_info info;
    if (oma_engine_param_get(imgid, "ashift", field, &info)) return -1;
    if (!isfinite(value) || !info.found || value < info.min || value > info.max) {
        set_error("Invalid geometry value for %s", field); return -1;
    }
    dt_iop_module_t *m = find_module("ashift");
    oma_geometry_fn fn = geometry_function(m);
    if (!fn) return geometry_error(1);
    oma_preview_cache *cache = prepare_preview(imgid, 0, 0, 0);
    dt_dev_pixelpipe_iop_t *piece = geometry_piece(cache);
    if (!piece || load(imgid)) return geometry_error(1);
    m = find_module("ashift");
    fn = geometry_function(m);
    if (!m || !fn || !m->so->get_p) return geometry_error(1);
    void *params = g_memdup2(m->params, m->params_size);
    void *pf = m->so->get_p(params, field);
    int *pmode = m->so->get_p(params, "cropmode");
    if (!pf || !pmode) { g_free(params); return geometry_error(1); }
    if (!strcmp(field, "cropmode")) *(int *)pf = (int)lroundf(value);
    else *(float *)pf = value;
    const int mode = *pmode;
    const int rc = fn(params, piece->buf_in.width, piece->buf_in.height, NULL, 0, 0, 0, CLAMP(mode, 0, 2), NULL, 0);
    if (!rc) {
        memcpy(m->params, params, m->params_size);
        oma_add_history_item(&g_dev, m, TRUE, TRUE);
        dt_dev_write_history(&g_dev);
    }
    g_free(params);
    return rc ? geometry_error(rc) : 0;
}

// ── colour zones over colorzones ────────────────────────────────────────
typedef struct {
    dt_iop_module_t *m;
    oma_curve_node *nodes;   // [3][20]
    int *num, *type, *channel, *mode, *splines;
    float *strength;
} oma_zones_fields;

static int zones_fields(int imgid, oma_zones_fields *zf) {
    memset(zf, 0, sizeof *zf);
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module("colorzones");
    if (!m || !m->so->get_f || !m->so->get_p) { set_error("no colour zones module", NULL); return -1; }
    dt_introspection_field_t *fn = m->so->get_f("curve"), *fc = m->so->get_f("curve_num_nodes"), *ft = m->so->get_f("curve_type"),
                             *fch = m->so->get_f("channel"), *fm = m->so->get_f("mode"), *fs = m->so->get_f("splines_version"),
                             *fst = m->so->get_f("strength");
    if (!fn || !fc || !ft || !fch || !fm || !fs || !fst) { set_error("colour zones fields missing", NULL); return -1; }
    char *base = (char *)m->params;
    zf->m = m;
    zf->nodes = (oma_curve_node *)(base + fn->header.offset);
    zf->num = (int *)(base + fc->header.offset);
    zf->type = (int *)(base + ft->header.offset);
    zf->channel = (int *)(base + fch->header.offset);
    zf->mode = (int *)(base + fm->header.offset);
    zf->splines = (int *)(base + fs->header.offset);
    zf->strength = (float *)(base + fst->header.offset);
    return 0;
}

int oma_engine_zones_get(int imgid, oma_zones_info *info) {
    memset(info, 0, sizeof *info);
    oma_zones_fields zf;
    if (zones_fields(imgid, &zf)) return -1;
    info->found = 1;
    info->enabled = zf.m->enabled;
    for (int ch = 0; ch < 3; ++ch) {
        int n = zf.num[ch];
        if (n < 0) n = 0;
        if (n > OMA_CURVE_MAX) n = OMA_CURVE_MAX;
        info->count[ch] = n; info->type[ch] = zf.type[ch];
        for (int i = 0; i < n; ++i) { info->x[ch][i] = zf.nodes[ch * OMA_CURVE_MAX + i].x; info->y[ch][i] = zf.nodes[ch * OMA_CURVE_MAX + i].y; }
    }
    return 0;
}

int oma_engine_zones_set(int imgid, int channel, const float *x, const float *y, int count) {
    oma_zones_fields zf;
    if (zones_fields(imgid, &zf)) return -1;
    if (channel < 0 || channel >= 3) { set_error("no such zones channel", NULL); return -1; }
    if (count < 2 || count > OMA_CURVE_MAX) { set_error("a zones curve needs 2 to 20 nodes", NULL); return -1; }
    // The panel's contract: select by hue, smooth, v2 splines, Catmull-Rom, full mix.
    *zf.channel = 2; *zf.mode = 0; *zf.splines = 1; *zf.strength = 0.f;
    float xs[OMA_CURVE_MAX], ys[OMA_CURVE_MAX];
    for (int i = 0; i < count; ++i) { xs[i] = fminf(1.f, fmaxf(0.f, x[i])); ys[i] = fminf(1.f, fmaxf(0.f, y[i])); }
    for (int i = 1; i < count; ++i) {
        const float kx = xs[i], ky = ys[i]; int j = i - 1;
        while (j >= 0 && xs[j] > kx) { xs[j + 1] = xs[j]; ys[j + 1] = ys[j]; --j; }
        xs[j + 1] = kx; ys[j + 1] = ky;
    }
    for (int i = 0; i < count; ++i) { zf.nodes[channel * OMA_CURVE_MAX + i].x = xs[i]; zf.nodes[channel * OMA_CURVE_MAX + i].y = ys[i]; }
    zf.num[channel] = count;
    zf.type[channel] = CATMULL_ROM;
    oma_add_history_item(&g_dev, zf.m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    return 0;
}

// ── white balance: temperature + tint over channelmixerrgb ─────────────
#include "common/illuminants.h"
#define OMA_TINT_SCALE 2000.f  // UI units per xy distance: ±100 ⇒ ±0.05

static void locus_xy(float t, float *x, float *y) {
    // What colour calibration itself does for illuminant D.
    if (t >= 4000.f) CCT_to_xy_daylight(t, x, y);
    else CCT_to_xy_blackbody(t, x, y);
}

// The native tint-direction helper excludes exactly 25000 K from its final
// branch and returns zero there. Use its limiting direction at our inclusive
// slider endpoint; keep the requested temperature and locus point unchanged.
static float tint_direction_temperature(float t) {
    return fminf(t, nextafterf(25000.f, 0.f));
}

static float *float_field(dt_iop_module_t *m, const char *field) {
    dt_introspection_field_t *f = m->so->get_f(field);
    return f ? (float *)m->so->get_p(m->params, field) : NULL;
}

static float cct_of(float x, float y) {
    float t = xy_to_CCT(x, y);
    if (t < 3000.f) t = CCT_reverse_lookup(x, y);
    return fmaxf(1667.f, fminf(25000.f, t));
}

// The illuminant the module is using right now, as xy and a temperature:
// custom carries its own xy; "as shot in camera" is derived from the raw
// coefficients the way the module's commit does; daylight and blackbody
// sit on the locus at their temperature.
static int illuminant_now(dt_iop_module_t *m, float *x, float *y, float *T, int *on_locus) {
    float *t = float_field(m, "temperature"), *px = float_field(m, "x"), *py = float_field(m, "y");
    dt_introspection_field_t *fi = m->so->get_f("illuminant");
    int *illum = fi ? (int *)m->so->get_p(m->params, "illuminant") : NULL;
    if (!t || !px || !py || !illum) { set_error("colour calibration fields missing", NULL); return -1; }
    *on_locus = 0;
    // Custom keeps the temperature the sliders (or the picker) wrote: the
    // CCT formula is not the exact inverse of the locus, and a tint must not
    // nudge the temperature.
    if (*illum == DT_ILLUMINANT_CUSTOM) { *x = *px; *y = *py; *T = *t; return 0; }
    if (*illum == DT_ILLUMINANT_CAMERA) {
        // As shot: the fields carry what the module derived when the image
        // loaded (copied back by as-shot); derive them only when unset.
        if (*t >= 1667.f && *px > 0.f && *py > 0.f) { *x = *px; *y = *py; *T = *t; return 0; }
        dt_aligned_pixel_t custom_wb = {1.f, 1.f, 1.f, 1.f};
        const dt_dev_chroma_t *chr = &g_dev.chroma;
        const int valid = chr->D65coeffs[0] > 0.0 && chr->D65coeffs[1] > 0.0 && chr->D65coeffs[2] > 0.0;
        const int changed = chr->wb_coeffs[0] > 1.f || chr->wb_coeffs[1] > 1.f || chr->wb_coeffs[2] > 1.f;
        if (valid && changed) for (int k = 0; k < 4; ++k) if (chr->wb_coeffs[k] > 0.f && isfinite(chr->wb_coeffs[k])) custom_wb[k] = (float)(chr->D65coeffs[k] / chr->wb_coeffs[k]);
        if (find_temperature_from_raw_coeffs(&g_dev.image_storage, custom_wb, x, y)) { *T = cct_of(*x, *y); return 0; }
    }
    *T = *t; locus_xy(*t, x, y); *on_locus = 1;
    return 0;
}

int oma_engine_wb_get(int imgid, float *temperature, float *tint) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module("channelmixerrgb");
    if (!m || !m->so->get_f || !m->so->get_p) { set_error("no colour calibration module", NULL); return -1; }
    float x = 0, y = 0, T = 5003.f; int on_locus = 1;
    if (illuminant_now(m, &x, &y, &T, &on_locus)) return -1;
    *temperature = T;
    if (on_locus) { *tint = 0.f; return 0; }
    // Signed distance from the locus point at this temperature, along the normal.
    float xl, yl;
    locus_xy(T, &xl, &yl);
    const float n = planckian_normal(xl, tint_direction_temperature(T));
    const float norm = sqrtf(1.f + n * n);
    // The xy describes the LIGHT; the module removes it. A magenta light
    // makes a greener picture, so the user's tint is the negative offset.
    *tint = (y - yl) * norm * OMA_TINT_SCALE;
    return 0;
}

int oma_engine_wb_set(int imgid, float temperature, float tint) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module("channelmixerrgb");
    if (!m || !m->so->get_f || !m->so->get_p) { set_error("no colour calibration module", NULL); return -1; }
    float *t = float_field(m, "temperature"), *x = float_field(m, "x"), *y = float_field(m, "y");
    dt_introspection_field_t *fi = m->so->get_f("illuminant");
    int *illum = fi ? (int *)m->so->get_p(m->params, "illuminant") : NULL;
    if (!t || !x || !y || !illum) { set_error("colour calibration fields missing", NULL); return -1; }
    if (!isfinite(temperature) || !isfinite(tint)) { set_error("non-finite white balance", NULL); return -1; }
    temperature = fmaxf(1667.f, fminf(25000.f, temperature));
    tint = fmaxf(-150.f, fminf(150.f, tint));
    *t = temperature;
    float xl, yl;
    locus_xy(temperature, &xl, &yl);
    blackbody_xy_to_tinted_xy(xl, yl, tint_direction_temperature(temperature), -tint / OMA_TINT_SCALE, x, y);
    // Tint 0 stays a plain daylight illuminant, which darktable handles
    // exactly; anything else is a custom xy.
    *illum = fabsf(tint) < 1e-4f ? DT_ILLUMINANT_D : DT_ILLUMINANT_CUSTOM;
    oma_add_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    return 0;
}

// ── texture over diffuse ────────────────────────────────────────────────
#define OMA_TEXTURE_SPEED 0.15f
static int set_float_field(dt_iop_module_t *m, const char *field, float v) {
    float *p = float_field(m, field);
    if (!p) { set_error("diffuse field %s missing", field); return -1; }
    *p = v;
    return 0;
}
static int set_int_field(dt_iop_module_t *m, const char *field, int v) {
    dt_introspection_field_t *f = m->so->get_f(field);
    int *p = f ? (int *)m->so->get_p(m->params, field) : NULL;
    if (!p) { set_error("diffuse field %s missing", field); return -1; }
    *p = v;
    return 0;
}

int oma_engine_texture_get(int imgid, float *amount, int *enabled) {
    if (amount) *amount = 0;
    if (enabled) *enabled = 0;
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module("diffuse");
    if (!m || !m->so->get_f || !m->so->get_p) { set_error("no diffuse module", NULL); return -1; }
    const float *first = float_field(m, "first");
    if (!first) { set_error("diffuse field first missing", NULL); return -1; }
    if (amount) *amount = fmaxf(-100.f, fminf(100.f, -*first / OMA_TEXTURE_SPEED * 100.f));
    if (enabled) *enabled = m->enabled ? 1 : 0;
    return 0;
}

int oma_engine_texture_set(int imgid, float amount) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module("diffuse");
    if (!m || !m->so->get_f || !m->so->get_p) { set_error("no diffuse module", NULL); return -1; }
    amount = fmaxf(-100.f, fminf(100.f, amount));
    const float k = amount / 100.f;
    // The "local contrast | fine" preset, its four speeds scaled by the amount.
    const struct { const char *f; float v; } floats[] = {
        {"first", -OMA_TEXTURE_SPEED * k}, {"second", 0.05f * k}, {"third", 0.05f * k}, {"fourth", -OMA_TEXTURE_SPEED * k},
        {"anisotropy_first", 10.f}, {"anisotropy_second", 0.f}, {"anisotropy_third", 0.f}, {"anisotropy_fourth", 10.f},
        {"sharpness", 0.f}, {"regularization", 2.f}, {"variance_threshold", 0.f}, {"threshold", 0.f}};
    const struct { const char *f; int v; } ints[] = {{"iterations", 5}, {"radius", 170}, {"radius_center", 0}};
    for (size_t i = 0; i < sizeof floats / sizeof floats[0]; ++i) if (set_float_field(m, floats[i].f, floats[i].v)) return -1;
    for (size_t i = 0; i < sizeof ints / sizeof ints[0]; ++i) if (set_int_field(m, ints[i].f, ints[i].v)) return -1;
    const gboolean on = fabsf(amount) >= 0.5f;
    m->enabled = on;
    oma_add_history_item(&g_dev, m, on, TRUE);
    dt_dev_write_history(&g_dev);
    return 0;
}

int oma_engine_wb_as_shot(int imgid) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module("channelmixerrgb");
    if (!m || !m->so->get_f || !m->default_params) { set_error("no colour calibration module", NULL); return -1; }
    dt_introspection_field_t *fi = m->so->get_f("illuminant"), *fa = m->so->get_f("adaptation");
    int *illum = fi ? (int *)m->so->get_p(m->params, "illuminant") : NULL;
    int *adapt = fa ? (int *)m->so->get_p(m->params, "adaptation") : NULL;
    if (!illum) { set_error("colour calibration fields missing", NULL); return -1; }
    if (dt_image_is_matrix_correction_supported(&g_dev.image_storage)) {
        // A raw: the module's own "as shot in camera" mode reads the
        // camera's white balance at commit time, as it did when the image loaded.
        *illum = DT_ILLUMINANT_CAMERA;
        if (adapt && *adapt == DT_ADAPTATION_RGB) *adapt = DT_ADAPTATION_CAT16;
        // The temperature and xy the module derived at load, so the sliders
        // read the camera's light rather than the last thing they wrote.
        static const char *fields[] = {"x", "y", "temperature"};
        for (size_t i = 0; i < sizeof fields / sizeof fields[0]; ++i) {
            dt_introspection_field_t *f = m->so->get_f(fields[i]);
            if (f) memcpy((char *)m->params + f->header.offset, (const char *)m->default_params + f->header.offset, f->header.size);
        }
        m->enabled = TRUE;
    } else {
        // Nothing was shot: back to the module's defaults for this image,
        // the illuminant half only, and its default switch.
        static const char *fields[] = {"illuminant", "illum_fluo", "illum_led", "x", "y", "temperature", "adaptation"};
        for (size_t i = 0; i < sizeof fields / sizeof fields[0]; ++i) {
            dt_introspection_field_t *f = m->so->get_f(fields[i]);
            if (!f) continue;
            memcpy((char *)m->params + f->header.offset, (const char *)m->default_params + f->header.offset, f->header.size);
        }
        m->enabled = m->default_enabled;
    }
    oma_add_history_item(&g_dev, m, m->enabled, TRUE);
    dt_dev_write_history(&g_dev);
    return 0;
}

int oma_engine_wb_set_xy(int imgid, float x, float y) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module("channelmixerrgb");
    if (!m || !m->so->get_f || !m->so->get_p) { set_error("no colour calibration module", NULL); return -1; }
    float *t = float_field(m, "temperature"), *px = float_field(m, "x"), *py = float_field(m, "y");
    dt_introspection_field_t *fi = m->so->get_f("illuminant"), *fa = m->so->get_f("adaptation");
    int *illum = fi ? (int *)m->so->get_p(m->params, "illuminant") : NULL;
    int *adapt = fa ? (int *)m->so->get_p(m->params, "adaptation") : NULL;
    if (!t || !px || !py || !illum) { set_error("colour calibration fields missing", NULL); return -1; }
    if (!(x > 0.f && y > 0.f && x < 1.f && y < 1.f)) { set_error("no neutral there", NULL); return -1; }
    *px = x; *py = y;
    *t = cct_of(x, y);
    *illum = DT_ILLUMINANT_CUSTOM;
    if (adapt && *adapt == DT_ADAPTATION_RGB) *adapt = DT_ADAPTATION_CAT16;   // a JPEG's default is a plain mixer
    m->enabled = TRUE;
    oma_add_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    return 0;
}

// A render with some modules switched off, for the curve histogram and
// the render without one module. The render reads history from the
// database, so the modules go off through history items; darktable may
// merge such an item into the user's last one, and every add drops the
// redo steps. So the history is kept by value, list and end, and put back
// exactly as it was: nothing the user did is lost or changed.
static GList *history_keep(int *end) {
    *end = g_dev.history_end;
    return dt_history_duplicate(g_dev.history);
}
static void history_put_back(GList *kept, int end) {
    g_list_free_full(g_dev.history, dt_dev_free_history_item);
    g_dev.history = kept;
    g_dev.history_end = end;
    dt_dev_write_history(&g_dev);
    reload();
}

int oma_engine_render_without(int imgid, const char *op, int max_w, int max_h, float **out, int *w, int *h) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module(op);
    if (!m || !m->enabled) return oma_engine_render(imgid, max_w, max_h, out, w, h);
    int end = 0;
    GList *kept = history_keep(&end);
    const gboolean new_step = g_new_step;
    m->enabled = FALSE;
    oma_add_history_item(&g_dev, m, FALSE, TRUE);
    dt_dev_write_history(&g_dev);
    const int rc = oma_engine_render(imgid, max_w, max_h, out, w, h);
    m->enabled = TRUE;
    history_put_back(kept, end);
    g_new_step = new_step;
    return rc;
}

int oma_engine_render_exposure_meter(int imgid, float **out, int *w, int *h,
                                     double *black, double *bias, double *base) {
    if (load(imgid)) return -1;
    dt_iop_module_t *exposure = find_module("exposure"), *input = find_module("colorin");
    if (!exposure || !input || !exposure->so->get_p) return -1;
    float *ev = exposure->so->get_p(exposure->params, "exposure");
    float *bl = exposure->so->get_p(exposure->params, "black");
    float *def = exposure->so->get_p(exposure->default_params, "exposure");
    int *mode = exposure->so->get_p(exposure->params, "mode");
    gboolean *camera = exposure->so->get_p(exposure->params, "compensate_exposure_bias");
    gboolean *hilite = exposure->so->get_p(exposure->params, "compensate_hilite_pres");
    if (!ev || !bl || !def || !mode || !camera || !hilite) return -1;
    *black = *bl; *base = *def; *bias = 0.;
    // Match exposure.c's commit_params exactly, including Exif sentinel/ranges.
    const float eb = g_dev.image_storage.exif_exposure_bias;
    const float hb = g_dev.image_storage.exif_highlight_preservation;
    if (*camera && isfinite(eb) && eb != DT_EXIF_TAG_UNINITIALIZED) *bias -= CLAMP(eb, -5.f, 5.f);
    if (*hilite && isfinite(hb) && hb > 0.f && hb != DT_EXIF_TAG_UNINITIALIZED) *bias += CLAMP(hb, -1.f, 4.f);
    int end = 0;
    GList *kept = history_keep(&end);
    const gboolean new_step = g_new_step;
    *ev = 0.f; *mode = 0; *camera = FALSE; *hilite = FALSE;
    exposure->enabled = TRUE;
    oma_add_history_item(&g_dev, exposure, FALSE, TRUE);
    for (GList *l = g_dev.iop; l; l = g_list_next(l)) {
        dt_iop_module_t *m = l->data;
        if (!m->enabled || m == exposure) continue;
        // Sensor processing and geometry stay; local exposure instances and
        // all creative/tone/output looks are excluded, wherever they are placed.
        const gboolean local_exposure = !strcmp(m->op, "exposure");
        const gboolean technical = m->iop_order <= input->iop_order
            || (m->operation_tags() & IOP_TAG_DISTORT)
            || !strcmp(m->op, "channelmixerrgb") || !strcmp(m->op, "omarawdnggain")
            || !strcmp(m->op, "colorout") || !strcmp(m->op, "gamma") || !strcmp(m->op, "finalscale");
        if (technical && !local_exposure) continue;
        m->enabled = FALSE;
        oma_add_history_item(&g_dev, m, FALSE, TRUE);
    }
    dt_dev_write_history(&g_dev);
    const int rc = oma_engine_render(imgid, 512, 512, out, w, h);
    history_put_back(kept, end);
    g_new_step = new_step;
    return rc;
}

int oma_engine_render_input(int imgid, const char *op, int max_w, int max_h, float **out, int *w, int *h) {
    if (load(imgid)) return -1;
    dt_iop_module_t *target = find_module(op);
    if (!target) return oma_engine_render(imgid, max_w, max_h, out, w, h);
    int end = 0;
    GList *kept = history_keep(&end);
    const gboolean new_step = g_new_step;
    GList *off = NULL;
    for (GList *l = g_dev.iop; l; l = g_list_next(l)) {
        dt_iop_module_t *m = (dt_iop_module_t *)l->data;
        if (!m->enabled || m->iop_order < target->iop_order) continue;
        if (!strcmp(m->op, "colorout") || !strcmp(m->op, "gamma") || !strcmp(m->op, "finalscale")) continue;
        m->enabled = FALSE;
        oma_add_history_item(&g_dev, m, FALSE, TRUE);
        off = g_list_prepend(off, m);
    }
    dt_dev_write_history(&g_dev);
    const int rc = oma_engine_render(imgid, max_w, max_h, out, w, h);
    for (GList *l = off; l; l = g_list_next(l)) ((dt_iop_module_t *)l->data)->enabled = TRUE;
    g_list_free(off);
    history_put_back(kept, end);
    g_new_step = new_step;
    return rc;
}

// Capture sharpening's automatic radius, measured once over the whole frame
// at full size and returned, so it can be stored: left automatic, every
// region (fitted preview, each 100% tile, the export) measured its own.
int oma_engine_measure_capture_radius(int imgid, float *radius) {
    if (!radius) return -1;
    *radius = 0.f;
    if (load(imgid)) return -1;
    dt_iop_module_t *demosaic = find_module("demosaic");
    if (!demosaic || !demosaic->enabled) { set_error("no active demosaic module", NULL); return -1; }
    // Lens correction, crop and other later effects can request only part
    // of the sensor even for a full-sized export. Measure before them so
    // capture sharpening has one whole-frame radius for preview and export.
    // Keep the exact history (including redo), as render_input does.
    int end = 0;
    GList *kept = history_keep(&end);
    const gboolean new_step = g_new_step;
    for (GList *l = g_dev.iop; l; l = g_list_next(l)) {
        dt_iop_module_t *m = l->data;
        if (!m->enabled || m->iop_order <= demosaic->iop_order) continue;
        if (!strcmp(m->op, "colorout") || !strcmp(m->op, "gamma") || !strcmp(m->op, "finalscale")) continue;
        m->enabled = FALSE;
        oma_add_history_item(&g_dev, m, FALSE, TRUE);
    }
    dt_dev_write_history(&g_dev);
    dt_omaraw_capture_whole_radius = 0.f;
    float *pixels = NULL; int w = 0, h = 0;
    const int rc = oma_engine_render(imgid, 1 << 16, 1 << 16, &pixels, &w, &h);
    free(pixels);
    const float measured = dt_omaraw_capture_whole_radius;
    history_put_back(kept, end);
    g_new_step = new_step;
    if (rc) return rc;
    if (!(measured > 0.f)) { set_error("no capture radius was measured", NULL); return -1; }
    *radius = measured;
    return 0;
}

static char *char_array_field(dt_iop_module_t *m, const char *field, int *len) {
    if (!m || !m->so->get_f || !m->so->get_p) return NULL;
    dt_introspection_field_t *f = m->so->get_f(field);
    if (!f || f->header.type != DT_INTROSPECTION_TYPE_ARRAY || f->Array.type != DT_INTROSPECTION_TYPE_CHAR) return NULL;
    if (len) *len = (int)f->Array.count;
    return (char *)m->so->get_p(m->params, field);
}

int oma_engine_param_get_string(int imgid, const char *op, const char *field, char *out, int len) {
    if (out && len > 0) out[0] = 0;
    if (load(imgid)) return -1;
    int n = 0;
    char *p = char_array_field(find_module(op), field, &n);
    if (!p) { set_error("no text field %s", field); return -1; }
    if (out && len > 0) snprintf(out, (size_t)len, "%.*s", n, p);
    return 0;
}

int oma_engine_param_set_string(int imgid, const char *op, const char *field, const char *value) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module(op);
    int n = 0;
    char *p = char_array_field(m, field, &n);
    if (!p) { set_error("no text field %s", field); return -1; }
    memset(p, 0, (size_t)n);
    if (value) snprintf(p, (size_t)n, "%s", value);
    oma_add_history_item(&g_dev, m, TRUE, TRUE);
    dt_dev_write_history(&g_dev);
    return 0;
}

int oma_engine_module_set_enabled(int imgid, const char *op, int enabled) {
    if (load(imgid)) return -1;
    dt_iop_module_t *m = find_module(op);
    if (!m) { set_error("no module %s", op); return -1; }
    // A module the pipeline always runs has no off: the engine keeps it
    // running whatever the step says, so an "off" step would only make the
    // controls disagree with the picture.
    if (!enabled && m->hide_enable_button && m->default_enabled) return 0;
    // darktable's `enable` argument only ever switches a module ON; the
    // darkroom flips the flag itself before recording the item. So do we.
    if (enabled) capture_print_baseline(m);
    m->enabled = enabled ? TRUE : FALSE;
    oma_add_history_item(&g_dev, m, enabled ? TRUE : FALSE, TRUE);
    dt_dev_write_history(&g_dev);
    return 0;
}

const char *oma_engine_module_name(int imgid, const char *op) {
    if (load(imgid)) return op;
    dt_iop_module_t *m = find_module(op);
    return m && m->name ? m->name() : op;
}

// ── history ─────────────────────────────────────────────────────────────
int oma_engine_history_count(int imgid) {
    if (load(imgid)) return 0;
    return (int)g_list_length(g_dev.history);
}
int oma_engine_history_end(int imgid) {
    if (load(imgid)) return 0;
    return g_dev.history_end;
}
static dt_dev_history_item_t *hist(int imgid, int i) {
    if (load(imgid)) return NULL;
    return (dt_dev_history_item_t *)g_list_nth_data(g_dev.history, (guint)i);
}
const char *oma_engine_history_op(int imgid, int i) {
    dt_dev_history_item_t *h = hist(imgid, i);
    return h ? h->op_name : "";
}
int oma_engine_history_enabled(int imgid, int i) {
    dt_dev_history_item_t *h = hist(imgid, i);
    return h ? h->enabled : 0;
}
const char *oma_engine_history_label(int imgid, int i) {
    dt_dev_history_item_t *h = hist(imgid, i);
    if (!h) return "";
    static char label[192];
    const char *name = h->module && h->module->name ? h->module->name() : h->op_name;
    // Auto-applied presets carry "_builtin_…" instance names; users see the
    // module, and only a hand-given instance name is worth showing.
    if (h->multi_name[0] && strncmp(h->multi_name, "_builtin_", 9) != 0
        && !(h->multi_name[0] == '0' && !h->multi_name[1]))
        snprintf(label, sizeof label, "%s · %s", name, h->multi_name);
    else
        snprintf(label, sizeof label, "%s", name);
    return label;
}
