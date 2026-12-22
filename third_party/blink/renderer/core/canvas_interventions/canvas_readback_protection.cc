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
  if (width <= 0 || height <= 0) {
    return;
  }
  std::optional<uint64_t> token = EffectiveCanvasNoiseToken(context);
  if (!token) {
    return;
  }
  const size_t expected_bytes =
      static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
  if (pixels.size() < expected_bytes) {
    return;
  }
  NoiseHash token_hash{NoiseToken(*token)};
  NoisePixels(token_hash, pixels.first(expected_bytes), width, height);
}

bool ApplyCanvasNoiseToSnapshot(const ExecutionContext* context,
                                scoped_refptr<StaticBitmapImage>* image) {
  if (!image || !*image) {
    return false;
  }
  std::optional<uint64_t> token = EffectiveCanvasNoiseToken(context);
  if (!token) {
    return false;
  }
  PaintImage paint_image = (*image)->PaintImageForCurrentFrame();
  const int width = paint_image.width();
  const int height = paint_image.height();
  if (width <= 0 || height <= 0) {
    return false;
  }
  SkImageInfo info = SkImageInfo::Make(
      width, height, kRGBA_8888_SkColorType, kUnpremul_SkAlphaType,
      paint_image.GetSkImageInfo().refColorSpace());
  const size_t byte_size = info.computeMinByteSize();
  if (byte_size == 0 || SkImageInfo::ByteSizeOverflowed(byte_size)) {
    return false;
  }
  Vector<uint8_t> pixels(static_cast<wtf_size_t>(byte_size));
  if (!paint_image.readPixels(info, pixels.data(), info.minRowBytes(), 0, 0)) {
    return false;
  }
  NoiseHash token_hash{NoiseToken(*token)};
  NoisePixels(token_hash, base::span(pixels), width, height);
  sk_sp<SkData> data = SkData::MakeWithCopy(pixels.data(), pixels.size());
  sk_sp<SkImage> sk_image =
      SkImages::RasterFromData(info, std::move(data), info.minRowBytes());
  if (!sk_image) {
    return false;
  }
  *image = UnacceleratedStaticBitmapImage::Create(std::move(sk_image),
                                                  (*image)->Orientation());
  return true;
}

}  // namespace blink
