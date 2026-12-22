// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "third_party/blink/renderer/modules/webaudio/audio_readback_protection.h"

#include <cmath>
#include <optional>

#include "third_party/blink/public/common/renderer_preferences/renderer_preferences.h"
#include "third_party/blink/renderer/core/canvas_interventions/canvas_readback_protection.h"
#include "third_party/blink/renderer/modules/webaudio/audio_buffer.h"
#include "third_party/blink/renderer/platform/audio/audio_array.h"

namespace blink {

namespace {

uint64_t NextAudioHash(uint64_t state) {
  state += 0x9e3779b97f4a7c15ULL;
  state = (state ^ (state >> 30)) * 0xbf58476d1ce4e5b9ULL;
  state = (state ^ (state >> 27)) * 0x94d049bb133111ebULL;
  return state ^ (state >> 31);
}

std::optional<uint64_t> EffectiveAudioNoiseToken(
    const ExecutionContext* context) {
  const RendererPreferences* prefs = PersonaPreferencesForContext(context);
  if (!prefs) {
    return std::nullopt;
  }
  return DerivePerSiteNoiseToken(context, prefs->audio_noise_token);
}

}  // namespace

void ApplyAudioNoiseToBuffer(const ExecutionContext* context,
                             AudioBuffer* buffer) {
  if (!buffer) {
    return;
  }
  std::optional<uint64_t> token = EffectiveAudioNoiseToken(context);
  if (!token) {
    return;
  }
  const unsigned channels = buffer->numberOfChannels();
  const size_t length = buffer->length();
  for (unsigned ch = 0; ch < channels; ++ch) {
    DOMFloat32Array* array = buffer->getChannelData(ch).Get();
    if (!array) {
      continue;
    }
    base::span<float> data = array->AsSpan();
    uint64_t state = *token ^ (static_cast<uint64_t>(ch) << 32) ^ length;
    for (size_t i = 0; i < data.size(); ++i) {
      float sample = data[i];
      if (!std::isfinite(sample) || sample == 0.0f) {
        continue;
      }
      state = NextAudioHash(state ^ i);
      const int64_t signed_val = static_cast<int64_t>(state % 201ULL) - 100;
      const float delta = static_cast<float>(signed_val) * 1e-7f;
      data[i] = sample + delta;
    }
  }
}

void ApplyAudioNoiseToFloatSpan(const ExecutionContext* context,
                                base::span<float> samples,
                                uint64_t salt) {
  std::optional<uint64_t> token = EffectiveAudioNoiseToken(context);
  if (!token) {
    return;
  }
  uint64_t state = *token ^ salt ^ samples.size();
  for (size_t i = 0; i < samples.size(); ++i) {
    float sample = samples[i];
    if (!std::isfinite(sample) || sample == 0.0f) {
      continue;
    }
    state = NextAudioHash(state ^ i);
    const int64_t signed_val = static_cast<int64_t>(state % 201ULL) - 100;
    samples[i] = sample + static_cast<float>(signed_val) * 1e-6f;
  }
}

void ApplyAudioNoiseToByteSpan(const ExecutionContext* context,
                               base::span<uint8_t> samples,
                               uint64_t salt) {
  std::optional<uint64_t> token = EffectiveAudioNoiseToken(context);
  if (!token) {
    return;
  }
  uint64_t state = *token ^ salt ^ samples.size();
  for (size_t i = 0; i < samples.size(); ++i) {
    uint8_t val = samples[i];
    if (val == 0 || val == 255) {
      continue;
    }
    state = NextAudioHash(state ^ i);
    const int delta = static_cast<int>(state % 3ULL) - 1;  // -1, 0, +1
    const int next = static_cast<int>(val) + delta;
    samples[i] = static_cast<uint8_t>(next < 1 ? 1 : (next > 254 ? 254 : next));
  }
}

}  // namespace blink
