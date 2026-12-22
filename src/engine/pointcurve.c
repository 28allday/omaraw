// SPDX-License-Identifier: GPL-3.0-or-later
// The Luma curve over the finished picture, after the tone mapper or print
// stock. The maths is in pointcurve.h.
#include "common/iop_profile.h"
#include "common/pointcurve.h"
#include "develop/imageop.h"
#include "iop/iop_api.h"

// Version 1 was never released.
DT_MODULE_INTROSPECTION(2, dt_iop_omarawcurve_params_t)
typedef struct dt_iop_omarawcurve_params_t {
  float x[20]; // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.0
  float y[20]; // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.0
  int count; // $MIN: 2 $MAX: 20 $DEFAULT: 2
} dt_iop_omarawcurve_params_t;
_Static_assert(sizeof(dt_iop_omarawcurve_params_t) == sizeof(oma_luma_curve), "Luma curve history layout");

const char *name() { return _("Luma curve"); }
int default_group() { return IOP_GROUP_TONE | IOP_GROUP_GRADING; }
int flags() { return IOP_FLAGS_INCLUDE_IN_STYLES | IOP_FLAGS_ONE_INSTANCE | IOP_FLAGS_ALLOW_TILING | IOP_FLAGS_HIDDEN; }
dt_iop_colorspace_type_t default_colorspace(dt_iop_module_t *self, dt_dev_pixelpipe_t *pipe, dt_dev_pixelpipe_iop_t *piece) { return IOP_CS_RGB; }
void commit_params(dt_iop_module_t *self, dt_iop_params_t *params, dt_dev_pixelpipe_t *pipe, dt_dev_pixelpipe_iop_t *piece) {
  oma_pc_prepare((const oma_luma_curve *)params, piece->data);
}
void process(dt_iop_module_t *self, dt_dev_pixelpipe_iop_t *piece, const void *const input,
             void *const output, const dt_iop_roi_t *const roi_in, const dt_iop_roi_t *const roi_out) {
  const oma_pc_table *d = piece->data;
  const float *in = input; float *out = output;
  const size_t pixels = (size_t)roi_out->width * roi_out->height;
  const dt_iop_order_iccprofile_info_t *work = dt_ioppr_get_pipe_current_profile_info(self, piece->pipe);
  const dt_iop_order_iccprofile_info_t *target = dt_ioppr_add_profile_info_to_list(self->dev, DT_COLORSPACE_PROPHOTO_RGB, "", INTENT_PERCEPTUAL);
  if(!d->on || !work || !target || !dt_is_valid_colormatrix(work->matrix_in[0][0]) || !dt_is_valid_colormatrix(target->matrix_in[0][0])) {
    memcpy(out, in, pixels * 4 * sizeof(float)); return;
  }
  DT_OMP_FOR()
  for(size_t k = 0; k < pixels; ++k) {
    dt_aligned_pixel_t pixel = { in[4*k], in[4*k+1], in[4*k+2], in[4*k+3] }, xyz = { 0 }, rgb = { 0 }, result = { 0 };
    if(!isfinite(pixel[0]) || !isfinite(pixel[1]) || !isfinite(pixel[2])) { memcpy(out + 4*k, in + 4*k, 4 * sizeof(float)); continue; }
    dt_ioppr_rgb_matrix_to_xyz(pixel, xyz, work->matrix_in_transposed, work->lut_in, work->unbounded_coeffs_in, work->lutsize, work->nonlinearlut);
    dt_apply_transposed_color_matrix(xyz, target->matrix_out_transposed, rgb);
    oma_pc_luma(d->t, rgb);
    dt_apply_transposed_color_matrix(rgb, target->matrix_in_transposed, xyz);
    dt_ioppr_xyz_to_rgb_matrix(xyz, result, work->matrix_out_transposed, work->lut_out, work->unbounded_coeffs_out, work->lutsize, work->nonlinearlut);
    for(int c = 0; c < 3; ++c) out[4*k+c] = result[c];
    out[4*k+3] = in[4*k+3];
  }
}
void init_pipe(dt_iop_module_t *self, dt_dev_pixelpipe_t *pipe, dt_dev_pixelpipe_iop_t *piece) { piece->data = calloc(1, sizeof(oma_pc_table)); }
void cleanup_pipe(dt_iop_module_t *self, dt_dev_pixelpipe_t *pipe, dt_dev_pixelpipe_iop_t *piece) { free(piece->data); piece->data = NULL; }
void init(dt_iop_module_t *self) {
  self->params_size = sizeof(dt_iop_omarawcurve_params_t);
  self->params = calloc(1, self->params_size); self->default_params = calloc(1, self->params_size);
  oma_pc_defaults((oma_luma_curve *)self->default_params); memcpy(self->params, self->default_params, self->params_size);
  self->default_enabled = FALSE; self->hide_enable_button = FALSE;
}
void gui_init(dt_iop_module_t *self) { }
void gui_update(dt_iop_module_t *self) { }
void gui_cleanup(dt_iop_module_t *self) { }
