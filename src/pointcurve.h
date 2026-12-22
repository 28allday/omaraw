// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <math.h>
#include <string.h>

// The Luma curve over the finished picture. Its axes are display values
// (sRGB-encoded, 0..1) of linear ProPhoto.
#define OMA_PC_NODES 20
#define OMA_PC_TABLE 4096

// Native-history payload: the layout must match dt_iop_omarawcurve_params_t.
typedef struct oma_luma_curve {
  float x[OMA_PC_NODES];
  float y[OMA_PC_NODES];
  int count;
} oma_luma_curve;

typedef struct oma_pc_table {
  float t[OMA_PC_TABLE + 1];
  int on;
} oma_pc_table;

static inline float oma_pc_clamp(float v) { return fminf(1.f, fmaxf(0.f, v)); }
static inline float oma_pc_encode(float v) { return v <= .0031308f ? 12.92f * v : 1.055f * powf(v, 1.f / 2.4f) - .055f; }
static inline float oma_pc_decode(float v) { return v <= .04045f ? v / 12.92f : powf((v + .055f) / 1.055f, 2.4f); }

static inline void oma_pc_defaults(oma_luma_curve *p) {
  memset(p, 0, sizeof *p);
  p->count = 2;
  p->x[1] = p->y[1] = 1.f;
}

// `res` evenly spaced samples of a natural cubic spline through the nodes,
// held level beyond the first and last one and clipped to 0..1.
static inline void oma_pc_sample(const float *x, const float *y, int n, float *out, int res) {
  double m[OMA_PC_NODES] = { 0 }, u[OMA_PC_NODES] = { 0 };
  if(n > OMA_PC_NODES) n = OMA_PC_NODES;
  if(n < 2) { for(int k = 0; k < res; ++k) out[k] = (float)k / (float)(res - 1); return; }
  for(int i = 1; i < n - 1; ++i) {
    const double sig = ((double)x[i] - x[i-1]) / ((double)x[i+1] - x[i-1]), p = sig * m[i-1] + 2.;
    m[i] = (sig - 1.) / p;
    u[i] = (6. * (((double)y[i+1] - y[i]) / ((double)x[i+1] - x[i]) - ((double)y[i] - y[i-1]) / ((double)x[i] - x[i-1]))
            / ((double)x[i+1] - x[i-1]) - sig * u[i-1]) / p;
  }
  m[n-1] = 0.;
  for(int i = n - 2; i >= 0; --i) m[i] = m[i] * m[i+1] + u[i];
  for(int k = 0, i = 0; k < res; ++k) {
    const double v = (double)k / (double)(res - 1);
    if(v <= x[0]) { out[k] = oma_pc_clamp(y[0]); continue; }
    if(v >= x[n-1]) { out[k] = oma_pc_clamp(y[n-1]); continue; }
    while(i < n - 2 && v > x[i+1]) ++i;
    const double h = (double)x[i+1] - x[i], a = (x[i+1] - v) / h, b = (v - x[i]) / h;
    out[k] = oma_pc_clamp((float)(a * y[i] + b * y[i+1] + ((a*a*a - a) * m[i] + (b*b*b - b) * m[i+1]) * h * h / 6.));
  }
}

static inline void oma_pc_prepare(const oma_luma_curve *p, oma_pc_table *d) {
  const int n = p->count;
  d->on = 0;
  if(n < 2 || n > OMA_PC_NODES) return;
  // Points on the diagonal draw a straight line only when they reach both ends.
  if(p->x[0] > 0.f || p->x[n-1] < 1.f) d->on = 1;
  for(int i = 0; i < n; ++i) if(fabsf(p->x[i] - p->y[i]) > 1e-6f) d->on = 1;
  if(d->on) oma_pc_sample(p->x, p->y, n, d->t, OMA_PC_TABLE + 1);
}

// One curve over a linear value. Light outside 0..1 continues from the end
// it left, so nothing jumps there.
static inline float oma_pc_apply(const float *t, float v) {
  if(v < 0.f) return oma_pc_decode(t[0]) + v;
  if(v >= 1.f) return oma_pc_decode(t[OMA_PC_TABLE]) * v;
  const float at = oma_pc_encode(v) * OMA_PC_TABLE;
  int k = (int)at;
  if(k > OMA_PC_TABLE - 1) k = OMA_PC_TABLE - 1;
  const float f = at - (float)k;
  return oma_pc_decode(t[k] * (1.f - f) + t[k+1] * f);
}

// The luminance through the curve, the colour scaled with it: hue and
// saturation hold. The small floor keeps noise in lifted blacks from turning
// into strong colour. A colour the new brightness pushes out of range eases
// towards grey at that brightness instead of clipping a channel.
static inline void oma_pc_luma(const float *t, float v[3]) {
  const float floor = 1e-4f;
  const float y = .2880402f * v[0] + .7118741f * v[1] + .0000857f * v[2];
  if(!(y > 0.f)) { const float lift = oma_pc_decode(t[0]); for(int c = 0; c < 3; ++c) v[c] += lift; return; }
  const float to = oma_pc_apply(t, y), gain = (to + floor) / (y + floor);
  const float limit = fmaxf(1.f, fmaxf(v[0], fmaxf(v[1], v[2])));
  for(int c = 0; c < 3; ++c) v[c] = to + (v[c] - y) * gain;
  const float peak = fmaxf(v[0], fmaxf(v[1], v[2]));
  if(peak > limit && to < limit) {
    const float keep = (limit - to) / (peak - to);
    for(int c = 0; c < 3; ++c) v[c] = to + (v[c] - to) * keep;
  }
}
