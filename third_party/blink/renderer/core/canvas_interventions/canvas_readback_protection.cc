// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "third_party/blink/renderer/core/canvas_interventions/canvas_readback_protection.h"

#include "third_party/blink/public/common/renderer_preferences/renderer_preferences.h"
#include "third_party/blink/renderer/core/canvas_interventions/noise_hash.h"
#include "third_party/blink/renderer/core/canvas_interventions/noise_helper.h"
#include "third_party/blink/renderer/core/execution_context/execution_context.h"
#include "third_party/blink/renderer/core/frame/local_dom_window.h"
#include "third_party/blink/renderer/core/frame/local_frame.h"
#include "third_party/blink/renderer/core/page/page.h"
#include "third_party/blink/renderer/core/workers/worker_or_worklet_global_scope.h"
#include "third_party/blink/public/common/fingerprinting_protection/noise_token.h"
#include "third_party/blink/renderer/platform/graphics/paint/paint_image.h"
#include "third_party/blink/renderer/platform/graphics/static_bitmap_image.h"
#include "third_party/blink/renderer/platform/graphics/unaccelerated_static_bitmap_image.h"
#include "third_party/blink/renderer/platform/wtf/text/string_utf8_adaptor.h"
#include "third_party/blink/renderer/platform/wtf/vector.h"
#include "third_party/skia/include/core/SkData.h"
#include "third_party/skia/include/core/SkImage.h"
#include "third_party/skia/include/core/SkImageInfo.h"

namespace blink {

namespace {

uint64_t SplitMix64(uint64_t x) {
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}

}  // namespace

const RendererPreferences* PersonaPreferencesForContext(
    const ExecutionContext* context) {
  if (!context) {
    return nullptr;
  }
  if (const auto* window = DynamicTo<LocalDOMWindow>(context)) {
    LocalFrame* frame = window->GetFrame();
    Page* page = frame ? frame->GetPage() : nullptr;
    return page ? &page->GetRendererPreferences() : nullptr;
  }
  if (const auto* worker = DynamicTo<WorkerOrWorkletGlobalScope>(context)) {
    return &worker->GetRendererPreferences();
  }
  return nullptr;
}

std::optional<uint64_t> DerivePerSiteNoiseToken(
    const ExecutionContext* context,
    uint64_t base_token) {
  if (base_token == 0) {
    return std::nullopt;
  }
  uint64_t mixed = base_token;
  if (context) {
    StringUtf8Adaptor site(context->TopLevelSiteForPersona());
    for (uint8_t byte : base::as_byte_span(site.AsStringView())) {
      mixed ^= byte;
      mixed *= 0x100000001b3ULL;
    }
  }
  mixed = SplitMix64(mixed);
  return mixed == 0 ? 1 : mixed;
}

std::optional<uint64_t> EffectiveCanvasNoiseToken(
    const ExecutionContext* context) {
  const RendererPreferences* prefs = PersonaPreferencesForContext(context);
  if (!prefs) {
    return std::nullopt;
  }
  return DerivePerSiteNoiseToken(context, prefs->canvas_noise_token);
}

void ApplyCanvasNoiseToPixels(const ExecutionContext* context,
                              base::span<uint8_t> pixels,
                              int width,
                              int height) {
  // Readback pixel perturbation is intentionally disabled in favor of
  // deterministic drawing-time Canvas 2D perturbations so solid-color fills
  // remain exact and repeated reads stay consistent.
  (void)context;
  (void)pixels;
  (void)width;
  (void)height;
}

bool ApplyCanvasNoiseToSnapshot(const ExecutionContext* context,
                                scoped_refptr<StaticBitmapImage>* image) {
  (void)context;
  (void)image;
  return false;
}

float CanvasCurveOffsetForContext(const ExecutionContext* context,
                                  uint64_t salt) {
  std::optional<uint64_t> token = EffectiveCanvasNoiseToken(context);
  if (!token) {
    return 0.0f;
  }
  const uint64_t h = SplitMix64(*token ^ salt);
  // Magnitude in [0.003, 0.015] with deterministic sign.
  const double unit = static_cast<double>(h & 0xFFFFFFULL) /
                      static_cast<double>(0xFFFFFFULL);
  const double mag = 0.003 + unit * (0.015 - 0.003);
  return static_cast<float>((h >> 24) & 1ULL ? mag : -mag);
}

float CanvasShadowBlurScaleForContext(const ExecutionContext* context) {
  std::optional<uint64_t> token = EffectiveCanvasNoiseToken(context);
  if (!token) {
    return 1.0f;
  }
  const uint64_t h = SplitMix64(*token ^ 0x736861646f7731ULL);
  // Scale factor 1.0 +/- [0.005, 0.03].
  const double unit = static_cast<double>(h & 0xFFFFFFULL) /
                      static_cast<double>(0xFFFFFFULL);
  const double delta = 0.005 + unit * (0.03 - 0.005);
  return static_cast<float>((h >> 24) & 1ULL ? (1.0 + delta) : (1.0 - delta));
}

double CanvasGradientStopDeltaForContext(const ExecutionContext* context) {
  std::optional<uint64_t> token = EffectiveCanvasNoiseToken(context);
  if (!token) {
    return 0.0;
  }
  const uint64_t h = SplitMix64(*token ^ 0x6772616431ULL);
  // Offset delta in +/- [0.003, 0.02].
  const double unit = static_cast<double>(h & 0xFFFFFFULL) /
                      static_cast<double>(0xFFFFFFULL);
  const double delta = 0.003 + unit * (0.02 - 0.003);
  return (h >> 24) & 1ULL ? delta : -delta;
}

}  // namespace blink
