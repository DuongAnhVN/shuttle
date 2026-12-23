// Copyright 2026 The browser Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef THIRD_PARTY_BLINK_RENDERER_PLATFORM_FONTS_LINUX_WINDOWS_VERTICAL_METRICS_H_
#define THIRD_PARTY_BLINK_RENDERER_PLATFORM_FONTS_LINUX_WINDOWS_VERTICAL_METRICS_H_

#include <optional>

class SkTypeface;

namespace blink {

// browser: a font's ascent, descent and line gap, in pixels at `size`, as
// DirectWrite gives them: OS/2's typographic values when the font sets
// USE_TYPO_METRICS, otherwise usWinAscent and usWinDescent with GDI's
// external leading (hhea's line spacing beyond them) as the line gap. For a
// Linux build presenting Windows. Nullopt when the font lacks the tables.
struct WindowsVerticalMetrics {
  float ascent;
  float descent;
  float line_gap;
};

std::optional<WindowsVerticalMetrics> GetWindowsVerticalMetrics(
    const SkTypeface& face,
    float size);

}  // namespace blink

#endif  // THIRD_PARTY_BLINK_RENDERER_PLATFORM_FONTS_LINUX_WINDOWS_VERTICAL_METRICS_H_
