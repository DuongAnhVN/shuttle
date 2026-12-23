// Copyright 2026 The browser Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef UI_GFX_LINUX_FONTCONFIG_FONT_FILES_H_
#define UI_GFX_LINUX_FONTCONFIG_FONT_FILES_H_

#include <string>
#include <vector>

#include "base/component_export.h"
#include "base/files/file_path.h"
#include "base/functional/callback.h"

namespace gfx {

// browser: the font files a Linux build presenting Windows makes visible
// through fontconfig, in place of the host's. Without a provider, or with one
// that answers nothing, the shipped default set is used
// (<exe dir>/browser_fonts/base_win11 and emoji_v151).
using FontconfigFontFilesProvider =
    base::RepeatingCallback<std::vector<base::FilePath>()>;

// browser: sets the provider. Call before InitializeFonts(), which builds the
// fontconfig configuration, in the browser process only.
COMPONENT_EXPORT(GFX)
void SetFontconfigFontFilesProvider(FontconfigFontFilesProvider provider);

// Shuttle: returns the unique font family names loaded from the Windows font
// pack (FcSetApplication) and from the Linux host (FcSetSystem), respectively,
// so per-profile font filtering can isolate Windows vs Linux personas on the
// same Linux host.
COMPONENT_EXPORT(GFX)
const std::vector<std::string>& GetShuttleWindowsFontFamilies();

COMPONENT_EXPORT(GFX)
const std::vector<std::string>& GetShuttleMacosFontFamilies();

COMPONENT_EXPORT(GFX)
const std::vector<std::string>& GetShuttleLinuxFontFamilies();

}  // namespace gfx

#endif  // UI_GFX_LINUX_FONTCONFIG_FONT_FILES_H_
