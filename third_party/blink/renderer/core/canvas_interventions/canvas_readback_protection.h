// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef THIRD_PARTY_BLINK_RENDERER_CORE_CANVAS_INTERVENTIONS_CANVAS_READBACK_PROTECTION_H_
#define THIRD_PARTY_BLINK_RENDERER_CORE_CANVAS_INTERVENTIONS_CANVAS_READBACK_PROTECTION_H_

#include <cstdint>
#include <optional>

#include "base/containers/span.h"
#include "base/memory/scoped_refptr.h"
#include "third_party/blink/renderer/core/core_export.h"

namespace blink {

class ExecutionContext;
class StaticBitmapImage;
struct RendererPreferences;

// Returns the RendererPreferences for |context| (Page or Worker/Worklet), or
// nullptr if unavailable.
CORE_EXPORT const RendererPreferences* PersonaPreferencesForContext(
    const ExecutionContext* context);

// Derives a deterministic non-zero per-profile, per-top-level-site 64-bit
// token from |base_token| and |context|'s top-level site. Returns std::nullopt
// if |base_token| is 0.
CORE_EXPORT std::optional<uint64_t> DerivePerSiteNoiseToken(
    const ExecutionContext* context,
    uint64_t base_token);

// Returns the effective canvas noise token for |context|, or std::nullopt if
// canvas readback protection is disabled.
CORE_EXPORT std::optional<uint64_t> EffectiveCanvasNoiseToken(
    const ExecutionContext* context);

// Applies deterministic per-site pixel noise to an RGBA8888 pixel buffer in
// place. No-op if canvas protection is disabled for |context|.
CORE_EXPORT void ApplyCanvasNoiseToPixels(const ExecutionContext* context,
                                          base::span<uint8_t> pixels,
                                          int width,
                                          int height);

// Replaces |*image| with an UnacceleratedStaticBitmapImage carrying
// deterministic per-site pixel noise applied to the full snapshot. Returns true
// if noise was applied, false if disabled or if |image| could not be read.
CORE_EXPORT bool ApplyCanvasNoiseToSnapshot(
    const ExecutionContext* context,
    scoped_refptr<StaticBitmapImage>* image);

// Deterministic drawing-time perturbations for Canvas 2D derived from the
// per-profile, per-site canvas noise token. Returns neutral values (0.0 / 1.0)
// when canvas protection is disabled for |context|.
CORE_EXPORT float CanvasCurveOffsetForContext(const ExecutionContext* context,
                                              uint64_t salt);
CORE_EXPORT float CanvasShadowBlurScaleForContext(
    const ExecutionContext* context);
CORE_EXPORT double CanvasGradientStopDeltaForContext(
    const ExecutionContext* context);

}  // namespace blink

#endif  // THIRD_PARTY_BLINK_RENDERER_CORE_CANVAS_INTERVENTIONS_CANVAS_READBACK_PROTECTION_H_
