/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    darktable is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    darktable is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with darktable.  If not, see <http://www.gnu.org/licenses/>.
*/

/* crystalgrain: physically inspired film grain simulation.
 *
 * Instead of adding statistically generated noise (like the "grain" module),
 * this module simulates the development of silver halide crystals on film:
 *
 *  - a procedural crystal lattice (Worley/cellular noise on a hash grid)
 *    provides the spatial structure of the grains, in absolute world
 *    coordinates, so the result is tile-safe and zoomable ("grain
 *    microscope"),
 *  - for each color channel the development probability p follows a
 *    characteristic (D-logE) curve, and the grain amplitude is derived from
 *    the Poisson statistics of the developed crystals:
 *        sigma ~ sqrt(p * (1 - p) / n)
 *    which automatically concentrates the grain in the mid-tones,
 *  - a dye cloud (box-filtered grain field) gives the grain its band-limited
 *    character instead of white noise.
 *
 * The module works in linear, scene-referred RGB and outputs a relative
 * density delta (multiplicative), so a tone mapping module downstream
 * (filmic, sigmoid, agx) still applies the inversion and the tone curve.
 *
 * This is the initial CPU-only implementation (M1-M4 of the plan in
 * PLAN-crystalgrain.md). The OpenCL path (M5) is intentionally
 * not implemented yet.
 */

#include <gtk/gtk.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "bauhaus/bauhaus.h"
#include "common/box_filters.h"
#include "common/math.h"
#include "common/opencl.h"
#include "control/control.h"
#include "develop/develop.h"
#include "develop/imageop.h"
#include "develop/imageop_gui.h"
#include "develop/tiling.h"
#include "gui/accelerators.h"
#include "gui/gtk.h"
#include "gui/presets.h"
#include "iop/iop_api.h"

DT_MODULE_INTROSPECTION(1, dt_iop_crystalgrain_params_t)

typedef struct dt_iop_crystalgrain_params_t
{
  float crystals_per_px; // $MIN: 1.0 $MAX: 10000.0 $DEFAULT: 300.0 $DESCRIPTION: "crystals per pixel"
  float grain_size;      // $MIN: 0.25 $MAX: 8.0 $DEFAULT: 1.0 $DESCRIPTION: "grain size (world pixels)"
  float structure;       // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.6 $DESCRIPTION: "share of crystal structure vs. random noise"
  float sublayers;       // $MIN: 1.0 $MAX: 3.0 $DEFAULT: 2.0 $DESCRIPTION: "number of crystal layers"
  float film_exposure_ev; // $MIN: -4.0 $MAX: 4.0 $DEFAULT: 0.0 $DESCRIPTION: "film exposure"
  float contrast;        // $MIN: 0.5 $MAX: 2.5 $DEFAULT: 1.5 $DESCRIPTION: "steepness of the characteristic curve"
  float mid_grey;        // $MIN: 0.01 $MAX: 1.0 $DEFAULT: 0.18 $DESCRIPTION: "mid grey exposure"
  float strength;        // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "grain strength"
  float color_grain;     // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 30.0 $DESCRIPTION: "color grain"
  float uniformity;      // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 100.0 $DESCRIPTION: "concentration towards the mid-tones"
  float density_floor;   // $MIN: 0.0 $MAX: 0.5 $DEFAULT: 0.02 $DESCRIPTION: "density floor (fog)"
  float seed;            // $MIN: 0.0 $MAX: 1000000.0 $DEFAULT: 0.0 $DESCRIPTION: "random seed (0 = from file name)"
} dt_iop_crystalgrain_params_t;

typedef struct dt_iop_crystalgrain_data_t
{
  float crystals_per_px;
  float grain_size;
  float structure;
  int sublayers;
  float film_exposure_ev;
  float contrast;
  float mid_grey;
  float strength;
  float color_grain;
  float uniformity;
  float density_floor;
  uint32_t seed;
} dt_iop_crystalgrain_data_t;

typedef struct dt_iop_crystalgrain_gui_data_t
{
  GtkWidget *crystals_per_px;
  GtkWidget *grain_size;
  GtkWidget *structure;
  GtkWidget *sublayers;
  GtkWidget *film_exposure_ev;
  GtkWidget *contrast;
  GtkWidget *mid_grey;
  GtkWidget *strength;
  GtkWidget *color_grain;
  GtkWidget *uniformity;
  GtkWidget *density_floor;
  GtkWidget *seed;
} dt_iop_crystalgrain_gui_data_t;

const char *name()
{
  return _("crystal grain");
}

const char **description(dt_iop_module_t *self)
{
  return dt_iop_set_description(self, _("simulate film grain from silver halide crystals"),
                                      _("creative"),
                                      _("linear, RGB, scene-referred"),
                                      _("non-linear, RGB"),
                                      _("linear, RGB, scene-referred"));
}

int flags()
{
  return IOP_FLAGS_INCLUDE_IN_STYLES | IOP_FLAGS_SUPPORTS_BLENDING | IOP_FLAGS_ALLOW_TILING;
}

int default_group()
{
  return IOP_GROUP_EFFECT | IOP_GROUP_EFFECTS;
}

dt_iop_colorspace_type_t default_colorspace(dt_iop_module_t *self,
                                            dt_dev_pixelpipe_t *pipe,
                                            dt_dev_pixelpipe_iop_t *piece)
{
  return IOP_CS_RGB;
}

void init_presets(dt_iop_module_so_t *self)
{
  dt_iop_crystalgrain_params_t p = { 0 };

  // Liminal 640T-like: tungsten balanced, fine grain, strong mid-tone grain
  p.crystals_per_px = 300.0f;
  p.grain_size = 1.0f;
  p.structure = 0.6f;
  p.sublayers = 2.0f;
  p.film_exposure_ev = 0.0f;
  p.contrast = 1.5f;
  p.mid_grey = 0.18f;
  p.strength = 50.0f;
  p.color_grain = 30.0f;
  p.uniformity = 100.0f;
  p.density_floor = 0.02f;
  p.seed = 0.0f;
  dt_gui_presets_add_generic(_("liminal 640t"), self->op, self->version(),
                             &p, sizeof(p), TRUE, DEVELOP_BLEND_CS_RGB_SCENE);

  // Tri-X-like: coarse, monochrome structure
  p.crystals_per_px = 40.0f;
  p.grain_size = 1.5f;
  p.structure = 0.8f;
  p.sublayers = 1.0f;
  p.strength = 60.0f;
  p.color_grain = 0.0f;
  dt_gui_presets_add_generic(_("tri-x 400 like"), self->op, self->version(),
                             &p, sizeof(p), TRUE, DEVELOP_BLEND_CS_RGB_SCENE);

  // Portra-like: very fine, colorful grain
  p.crystals_per_px = 500.0f;
  p.grain_size = 0.8f;
  p.structure = 0.5f;
  p.sublayers = 2.0f;
  p.strength = 45.0f;
  p.color_grain = 50.0f;
  p.uniformity = 90.0f;
  dt_gui_presets_add_generic(_("portra 400 like"), self->op, self->version(),
                             &p, sizeof(p), TRUE, DEVELOP_BLEND_CS_RGB_SCENE);
}

/* --------------------------------------------------------------------------
 * procedural crystal lattice
 */

/* hash a cell coordinate to a value in [0, 1). The hash grid is addressed in
 * absolute world coordinates, so processing tiles or zoom levels does not
 * produce seams: two pixels of the same world position always hash to the
 * same crystal, independent of the ROI origin. */
static inline float _crystal_hash01(const int32_t cx, const int32_t cy,
                                    const int32_t layer, const int32_t channel,
                                    const uint32_t seed)
{
  uint32_t h = (uint32_t)cx * 0x27d4eb2du;
  h ^= (uint32_t)cy * 0x165667b1u;
  h ^= (uint32_t)layer * 0x9e3779b9u;
  h ^= (uint32_t)channel * 0x85ebca6bu;
  h ^= seed;
  h ^= h >> 15;
  h *= 0x2c1b3c6du;
  h ^= h >> 12;
  h *= 0x297a2d39u;
  h ^= h >> 15;
  return h * (1.0f / 4294967296.0f);
}

/* Worley F1 distance, normalized to [0, 1]: 0 right at a crystal center,
 * 1 at the farthest point between two crystals. Cells are `size` world
 * pixels wide, each cell holds one crystal center at a hashed offset. */
static inline float _worley_f1(const float wx, const float wy,
                               const float size, const int32_t layer,
                               const uint32_t seed)
{
  const float inv = 1.0f / size;
  const float fx = wx * inv;
  const float fy = wy * inv;
  const int32_t ix = (int32_t)floorf(fx);
  const int32_t iy = (int32_t)floorf(fy);
  const float px = fx - floorf(fx);
  const float py = fy - floorf(fy);

  float best = 2.0f; // max reachable: diagonal neighbor, >= sqrt(2)
  for(int32_t dy = -1; dy <= 1; dy++)
    for(int32_t dx = -1; dx <= 1; dx++)
    {
      const int32_t cx = ix + dx;
      const int32_t cy = iy + dy;
      // crystal center offset within its cell, hashed per cell
      const float ox = _crystal_hash01(cx, cy, layer, 0, seed) - 0.5f;
      const float oy = _crystal_hash01(cx, cy + 1000003, layer, 0, seed) - 0.5f;
      const float vx = px - (dx + ox);
      const float vy = py - (dy + oy);
      const float d2 = vx * vx + vy * vy;
      if(d2 < best) best = d2;
    }
  return CLAMPS(best * 0.5f, 0.0f, 1.0f); // ~ d^2 / sqrt(2)^2, monotone proxy
}

/* full grain field at (wx, wy) for one channel: mix of white pixel noise and
 * the crystal structure, summed over the crystal layers, in [-1, 1]. */
static inline float _grain_field(const float wx, const float wy,
                                 const int sublayers, const float grain_size,
                                 const float structure, const int channel,
                                 const uint32_t seed)
{
  // white pixel noise, per channel when color grain is active
  const float white = 2.0f * _crystal_hash01((int32_t)floorf(wx), (int32_t)floorf(wy),
                                             0, channel, seed) - 1.0f;

  float acc = 0.0f;
  float wsum = 0.0f;
  float weight = 1.0f;
  float size = grain_size;
  for(int s = 0; s < sublayers; s++)
  {
    const float worley = 2.0f * _worley_f1(wx, wy, size, s, seed) - 1.0f;
    acc += (white * (1.0f - structure) + worley * structure) * weight;
    wsum += weight;
    weight *= 0.5f;
    size *= 0.25f; // each finer layer has smaller crystals
  }
  return wsum > 0.0f ? acc / wsum : white;
}

/* probability that a crystal develops, from a characteristic (D-logE) curve */
static inline float _dev_probability(const float exposure, const float contrast,
                                     const float mid_grey)
{
  const float e = fmaxf(exposure, 1e-6f);
  const float x = contrast * (log2f(e) - log2f(mid_grey));
  if(x > 40.0f) return 1.0f;
  if(x < -40.0f) return 0.0f;
  return 1.0f / (1.0f + expf(-x));
}

/* mid-tone envelope of the grain amplitude: pure Poisson statistics give
 * sigma ~ sqrt(p*(1-p)); uniformity sharpens or widens that peak. */
static inline float _envelope(const float p, const float uniformity)
{
  const float q = fmaxf(4.0f * p * (1.0f - p), 0.0f);
  return powf(q, 0.5f + 0.5f * uniformity);
}

/* mix between luminance grain (same field for all channels) and per-channel
 * fields, controlled by color_grain in [0, 1] */
static inline float _channel_field(const float wx, const float wy,
                                   const int sublayers, const float grain_size,
                                   const float structure, const float color,
                                   const int channel, const uint32_t seed)
{
  const float lum = _grain_field(wx, wy, sublayers, grain_size, structure, 0, seed);
  if(color <= 0.0f || channel == 0) return lum;
  const float col = _grain_field(wx, wy, sublayers, grain_size, structure, channel, seed);
  return lum * (1.0f - color) + col * color;
}

/* hash the file name so that different images of a burst get different grain
 * while a single image stays reproducible. Unlike the old grain module we do
 * NOT reduce the hash modulo the roi width: that would break tiling. */
static uint32_t _hash_filename(const char *str)
{
  uint32_t hash = 5381;
  const size_t len = strlen(str);
  for(size_t i = len; i > 0; i--)
    hash = ((hash << 5) + hash) ^ (uint8_t)str[i - 1];
  return hash;
}

void process(dt_iop_module_t *self,
             dt_dev_pixelpipe_iop_t *piece,
             const void *const ivoid,
             void *const ovoid,
             const dt_iop_roi_t *const roi_in,
             const dt_iop_roi_t *const roi_out)
{
  if(!dt_iop_have_required_input_format(4 /*we need full-color pixels*/,
                                        self, piece->colors,
                                        ivoid, ovoid, roi_in, roi_out))
    return;

  dt_iop_crystalgrain_data_t *d = piece->data;

  float *field = NULL;
  if(!dt_iop_alloc_image_buffers(self, roi_in, roi_out, 1, &field, 0))
  {
    // out of memory, so just copy image through to output
    dt_iop_copy_image_roi(ovoid, ivoid, piece->colors, roi_in, roi_out);
    return;
  }

  const int width = roi_out->width;
  const int height = roi_out->height;
  const size_t npixels = (size_t)width * height;

  const gboolean fastmode = dt_pipe_is_fast(piece->pipe);
  const int sublayers = fastmode ? 1 : d->sublayers;
  const float structure = fastmode ? 0.0f : d->structure;

  const float scale = roi_out->scale;
  const float ev_scale = exp2f(d->film_exposure_ev);
  const float strength = d->strength / 100.0f;
  const float color = d->color_grain / 100.0f;
  const float uniformity = d->uniformity / 100.0f;
  const float inv_sqrt_n = 1.0f / sqrtf(d->crystals_per_px);
  const float density_floor = d->density_floor;

  /* first pass: grain density delta per pixel and channel, in world
   * coordinates so that tiles and zoom levels are consistent */
  DT_OMP_FOR()
  for(size_t k = 0; k < 4 * npixels; k += 4)
  {
    const float *const in = ((const float *)ivoid) + k;
    const size_t idx = k / 4;
    const size_t j = idx / width;
    const size_t i = idx % width;
    const float wx = (roi_out->x + i) / scale;
    const float wy = (roi_out->y + j) / scale;

    for(int c = 0; c < 3; c++)
    {
      const float exposure = in[c] * ev_scale;
      const float p = _dev_probability(exposure, d->contrast, d->mid_grey);
      const float sigma = strength * _envelope(p, uniformity) * inv_sqrt_n + density_floor;
      const float f = _channel_field(wx, wy, sublayers, d->grain_size,
                                     structure, color, c, d->seed);
      field[k + c] = f * sigma;
    }
    field[k + 3] = in[3];
  }

  /* second pass: dye clouds. Each developed crystal leaves a dye cloud the
   * size of the crystal, which band-limits the grain. A box blur with a
   * radius derived from the crystal size approximates this cheaply. */
  const size_t radius = MAX((size_t)ceilf(d->grain_size * 0.5f / scale), 1);
  if(radius > 0) dt_box_mean(field, height, width, 4, radius, 2);

  /* third pass: density delta to transmission. out = in * 10^(+-delta) */
  const float ln10 = 2.302585093f;
  DT_OMP_FOR()
  for(size_t k = 0; k < 4 * npixels; k += 4)
  {
    const float *const in = ((const float *)ivoid) + k;
    float *const out = ((float *)ovoid) + k;
    for(int c = 0; c < 3; c++)
      out[c] = in[c] * dt_fast_expf(-ln10 * field[k + c]);
    out[3] = in[3];
  }

  dt_free_align(field);
}

void tiling_callback(dt_iop_module_t *self,
                     dt_dev_pixelpipe_iop_t *piece,
                     const dt_iop_roi_t *roi_in,
                     const dt_iop_roi_t *roi_out,
                     dt_develop_tiling_t *tiling)
{
  // in + out + the grain density buffer; the box blur needs overlap
  tiling->factor = 3.0f;
  tiling->factor_cl = 3.0f;
  tiling->maxbuf = 1.0f;
  tiling->maxbuf_cl = 1.0f;
  tiling->overhead = 0;
  tiling->overlap = 2 * (unsigned)ceilf(((dt_iop_crystalgrain_data_t *)piece->data)->grain_size
                                        / roi_out->scale);
  tiling->align = 1;
}

void commit_params(dt_iop_module_t *self,
                   dt_iop_params_t *p1,
                   dt_dev_pixelpipe_t *pipe,
                   dt_dev_pixelpipe_iop_t *piece)
{
  dt_iop_crystalgrain_params_t *p = (dt_iop_crystalgrain_params_t *)p1;
  dt_iop_crystalgrain_data_t *d = piece->data;

  d->crystals_per_px = p->crystals_per_px;
  d->grain_size = p->grain_size;
  d->structure = p->structure;
  d->sublayers = (int)MAX(1.0f, p->sublayers);
  d->film_exposure_ev = p->film_exposure_ev;
  d->contrast = p->contrast;
  d->mid_grey = p->mid_grey;
  d->strength = p->strength;
  d->color_grain = p->color_grain;
  d->uniformity = p->uniformity;
  d->density_floor = p->density_floor;

  // seed 0 means: derive from the file name (reproducible per image,
  // different across a burst), like the old grain module
  d->seed = p->seed > 0.0f
              ? (uint32_t)p->seed
              : _hash_filename(piece->pipe->image.filename);
}

void init_pipe(dt_iop_module_t *self,
               dt_dev_pixelpipe_t *pipe,
               dt_dev_pixelpipe_iop_t *piece)
{
  piece->data = calloc(1, sizeof(dt_iop_crystalgrain_data_t));
}

void cleanup_pipe(dt_iop_module_t *self,
                  dt_dev_pixelpipe_t *pipe,
                  dt_dev_pixelpipe_iop_t *piece)
{
  free(piece->data);
  piece->data = NULL;
}

void gui_init(dt_iop_module_t *self)
{
  dt_iop_crystalgrain_gui_data_t *g = IOP_GUI_ALLOC(crystalgrain);

  g->crystals_per_px = dt_bauhaus_slider_from_params(self, N_("crystals_per_px"));
  dt_bauhaus_slider_set_digits(g->crystals_per_px, 0);
  dt_bauhaus_slider_set_format(g->crystals_per_px, " /px");
  gtk_widget_set_tooltip_text(g->crystals_per_px, _("number of silver halide crystals per output pixel. "
                                                    "more crystals mean finer, less visible grain"));

  g->grain_size = dt_bauhaus_slider_from_params(self, N_("grain_size"));
  dt_bauhaus_slider_set_format(g->grain_size, " px");
  gtk_widget_set_tooltip_text(g->grain_size, _("size of the coarsest crystal layer in world pixels"));

  g->structure = dt_bauhaus_slider_from_params(self, N_("structure"));
  dt_bauhaus_slider_set_format(g->structure, " %");
  gtk_widget_set_tooltip_text(g->structure, _("share of the coherent crystal structure. "
                                              "0 gives pure random noise, 1 gives the visible crystal lattice"));

  g->sublayers = dt_bauhaus_slider_from_params(self, N_("sublayers"));
  gtk_widget_set_tooltip_text(g->sublayers, _("number of crystal layers. real emulsions "
                                              "stack coarse crystals over finer ones"));

  g->film_exposure_ev = dt_bauhaus_slider_from_params(self, N_("film_exposure_ev"));
  dt_bauhaus_slider_set_format(g->film_exposure_ev, " EV");
  gtk_widget_set_tooltip_text(g->film_exposure_ev, _("exposure added at the film stage. "
                                                     "moves the scene to a different part of the characteristic curve "
                                                     "and therefore changes where the grain sits"));

  g->contrast = dt_bauhaus_slider_from_params(self, N_("contrast"));
  gtk_widget_set_tooltip_text(g->contrast, _("steepness of the characteristic (D-logE) curve"));

  g->mid_grey = dt_bauhaus_slider_from_params(self, N_("mid_grey"));
  gtk_widget_set_tooltip_text(g->mid_grey, _("exposure that develops half of the crystals"));

  g->strength = dt_bauhaus_slider_from_params(self, N_("strength"));
  dt_bauhaus_slider_set_format(g->strength, " %");
  gtk_widget_set_tooltip_text(g->strength, _("overall amplitude of the grain"));

  g->color_grain = dt_bauhaus_slider_from_params(self, N_("color_grain"));
  dt_bauhaus_slider_set_format(g->color_grain, " %");
  gtk_widget_set_tooltip_text(g->color_grain, _("share of per-channel grain. 0 keeps the grain achromatic "
                                                "(same field on all channels)"));

  g->uniformity = dt_bauhaus_slider_from_params(self, N_("uniformity"));
  dt_bauhaus_slider_set_format(g->uniformity, " %");
  gtk_widget_set_tooltip_text(g->uniformity, _("concentration of the grain towards the mid-tones, "
                                               "derived from the Poisson statistics of the developed crystals"));

  g->density_floor = dt_bauhaus_slider_from_params(self, N_("density_floor"));
  gtk_widget_set_tooltip_text(g->density_floor, _("minimum grain density (fog). keeps grain "
                                                  "visible in the deepest shadows"));

  g->seed = dt_bauhaus_slider_from_params(self, N_("seed"));
  dt_bauhaus_slider_set_digits(g->seed, 0);
  gtk_widget_set_tooltip_text(g->seed, _("random seed. 0 derives the seed from the file name"));
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
