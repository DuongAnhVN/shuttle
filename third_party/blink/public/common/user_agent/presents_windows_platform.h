// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef THIRD_PARTY_BLINK_PUBLIC_COMMON_USER_AGENT_PRESENTS_WINDOWS_PLATFORM_H_
#define THIRD_PARTY_BLINK_PUBLIC_COMMON_USER_AGENT_PRESENTS_WINDOWS_PLATFORM_H_

#include "third_party/blink/public/common/common_export.h"

namespace blink {

// Returns true when the active persona in this renderer process presents a
// Windows platform (e.g. persona.os == "windows"). Defaults to false so stock
// or Linux/macOS personas keep host rendering behavior.
BLINK_COMMON_EXPORT bool PresentsWindowsPlatform();

// Sets whether this renderer process presents a Windows platform.
BLINK_COMMON_EXPORT void SetPresentsWindowsPlatform(bool is_windows);

}  // namespace blink

#endif  // THIRD_PARTY_BLINK_PUBLIC_COMMON_USER_AGENT_PRESENTS_WINDOWS_PLATFORM_H_
