// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef THIRD_PARTY_BLINK_RENDERER_MODULES_WEBAUDIO_AUDIO_READBACK_PROTECTION_H_
#define THIRD_PARTY_BLINK_RENDERER_MODULES_WEBAUDIO_AUDIO_READBACK_PROTECTION_H_

#include <cstdint>

#include "base/containers/span.h"

namespace blink {

class AudioBuffer;
class ExecutionContext;

// Applies deterministic per-profile, per-site micro-noise to an AudioBuffer
// produced by OfflineAudioContext. Preserves exact silence (0.0), NaN, and
// infinities.
void ApplyAudioNoiseToBuffer(const ExecutionContext* context,
                             AudioBuffer* buffer);

// Applies deterministic per-profile, per-site micro-noise to AnalyserNode
// float readback (getFloatFrequencyData / getFloatTimeDomainData). Preserves
// exact 0.0, NaN, and infinities.
void ApplyAudioNoiseToFloatSpan(const ExecutionContext* context,
                                base::span<float> samples,
                                uint64_t salt);

// Applies deterministic per-profile, per-site micro-noise (+/- 1 LSB) to
// AnalyserNode byte readback (getByteFrequencyData / getByteTimeDomainData).
// Preserves exact 0 and 255.
void ApplyAudioNoiseToByteSpan(const ExecutionContext* context,
                               base::span<uint8_t> samples,
                               uint64_t salt);

}  // namespace blink

#endif  // THIRD_PARTY_BLINK_RENDERER_MODULES_WEBAUDIO_AUDIO_READBACK_PROTECTION_H_
