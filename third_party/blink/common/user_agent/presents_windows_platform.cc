// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "third_party/blink/public/common/user_agent/presents_windows_platform.h"

#include <atomic>

namespace blink {

namespace {

std::atomic<bool> g_presents_windows_platform{false};

}  // namespace

bool PresentsWindowsPlatform() {
  return g_presents_windows_platform.load(std::memory_order_relaxed);
}

void SetPresentsWindowsPlatform(bool is_windows) {
  g_presents_windows_platform.store(is_windows, std::memory_order_relaxed);
}

}  // namespace blink
