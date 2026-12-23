// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef THIRD_PARTY_BLINK_PUBLIC_COMMON_USER_AGENT_PRESENTS_MACOS_PLATFORM_H_
#define THIRD_PARTY_BLINK_PUBLIC_COMMON_USER_AGENT_PRESENTS_MACOS_PLATFORM_H_

#include "third_party/blink/public/common/common_export.h"

namespace blink {

// Returns true when the active persona in this renderer process presents a
// macOS platform (e.g. persona.os == "macos"). Defaults to false.
BLINK_COMMON_EXPORT bool PresentsMacosPlatform();

// Sets whether this renderer process presents a macOS platform.
BLINK_COMMON_EXPORT void SetPresentsMacosPlatform(bool is_macos);

}  // namespace blink

#endif  // THIRD_PARTY_BLINK_PUBLIC_COMMON_USER_AGENT_PRESENTS_MACOS_PLATFORM_H_
