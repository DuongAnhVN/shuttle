// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "third_party/blink/public/common/user_agent/presents_macos_platform.h"

#include <atomic>

namespace blink {

namespace {

std::atomic<bool> g_presents_macos_platform{false};

}  // namespace

bool PresentsMacosPlatform() {
  return g_presents_macos_platform.load(std::memory_order_relaxed);
}

void SetPresentsMacosPlatform(bool is_macos) {
  g_presents_macos_platform.store(is_macos, std::memory_order_relaxed);
}

}  // namespace blink
