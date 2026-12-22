// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "third_party/blink/renderer/core/dom/geometry_protection.h"

#include <cstdint>
#include <optional>

#include "third_party/blink/public/common/renderer_preferences/renderer_preferences.h"
#include "third_party/blink/renderer/core/canvas_interventions/canvas_readback_protection.h"
#include "third_party/blink/renderer/core/execution_context/execution_context.h"

namespace blink {

double GeometryScaleFactorForContext(const ExecutionContext* context) {
  const RendererPreferences* prefs = PersonaPreferencesForContext(context);
  if (!prefs) {
    return 1.0;
  }
  std::optional<uint64_t> token =
      DerivePerSiteNoiseToken(context, prefs->rects_noise_token);
  if (!token) {
    return 1.0;
  }
  // Map 64-bit token into [-5e-5, +5e-5] excluding 0.
  const int64_t signed_bucket =
      static_cast<int64_t>(*token % 10001ULL) - 5000;
  const double delta =
      (signed_bucket == 0 ? 1 : signed_bucket) * 1e-8;
  return 1.0 + delta;
}

void ApplyGeometryNoiseToRect(const ExecutionContext* context,
                              gfx::RectF* rect) {
  if (!rect || rect->IsEmpty()) {
    return;
  }
  const double scale = GeometryScaleFactorForContext(context);
  if (scale == 1.0) {
    return;
  }
  const float fscale = static_cast<float>(scale);
  rect->set_x(rect->x() * fscale);
  rect->set_y(rect->y() * fscale);
  rect->set_width(rect->width() * fscale);
  rect->set_height(rect->height() * fscale);
}

void ApplyGeometryNoiseToRects(const ExecutionContext* context,
                               Vector<gfx::RectF>* rects) {
  if (!rects || rects->empty()) {
    return;
  }
  const double scale = GeometryScaleFactorForContext(context);
  if (scale == 1.0) {
    return;
  }
  const float fscale = static_cast<float>(scale);
  for (gfx::RectF& rect : *rects) {
    if (rect.IsEmpty()) {
      continue;
    }
    rect.set_x(rect.x() * fscale);
    rect.set_y(rect.y() * fscale);
    rect.set_width(rect.width() * fscale);
    rect.set_height(rect.height() * fscale);
  }
}

void ApplyGeometryNoiseToQuads(const ExecutionContext* context,
                               Vector<gfx::QuadF>* quads) {
  if (!quads || quads->empty()) {
    return;
  }
  const double scale = GeometryScaleFactorForContext(context);
  if (scale == 1.0) {
    return;
  }
  const float fscale = static_cast<float>(scale);
  for (gfx::QuadF& quad : *quads) {
    quad.Scale(fscale, fscale);
  }
}

}  // namespace blink
