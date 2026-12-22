// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef THIRD_PARTY_BLINK_RENDERER_CORE_DOM_GEOMETRY_PROTECTION_H_
#define THIRD_PARTY_BLINK_RENDERER_CORE_DOM_GEOMETRY_PROTECTION_H_

#include "third_party/blink/renderer/core/core_export.h"
#include "third_party/blink/renderer/platform/wtf/vector.h"
#include "ui/gfx/geometry/quad_f.h"
#include "ui/gfx/geometry/rect_f.h"

namespace blink {

class ExecutionContext;

// Returns a tiny deterministic per-profile, per-site multiplicative scale
// factor (around 1.0 +/- 5e-5) for geometry readback APIs (ClientRects and
// CanvasRenderingContext2D.measureText), or 1.0 when disabled.
CORE_EXPORT double GeometryScaleFactorForContext(
    const ExecutionContext* context);

// Applies the per-site geometry scale to a DOM-facing RectF without touching
// layout state. Preserves zero-size rects and ensures x + width == right and
// y + height == bottom.
CORE_EXPORT void ApplyGeometryNoiseToRect(const ExecutionContext* context,
                                          gfx::RectF* rect);

CORE_EXPORT void ApplyGeometryNoiseToRects(const ExecutionContext* context,
                                           Vector<gfx::RectF>* rects);

CORE_EXPORT void ApplyGeometryNoiseToQuads(const ExecutionContext* context,
                                           Vector<gfx::QuadF>* quads);

}  // namespace blink

#endif  // THIRD_PARTY_BLINK_RENDERER_CORE_DOM_GEOMETRY_PROTECTION_H_
