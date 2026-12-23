// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "ui/gfx/linux/fontconfig_util.h"

#include <fontconfig/fontconfig.h>

#include "base/check_op.h"
#include "base/environment.h"
#include "base/feature_list.h"
#include "base/memory/raw_ptr.h"
#include "base/no_destructor.h"
#include "base/task/thread_pool.h"
#include "base/task/thread_pool/thread_pool_instance.h"
#include "build/build_config.h"
#include "ui/gfx/font_render_params.h"
#include "ui/gfx/switches.h"

#if BUILDFLAG(IS_LINUX)
#include <cstdlib>
#include <set>

#include "base/base_paths.h"
#include "base/command_line.h"
#include "base/compiler_specific.h"
#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/logging.h"
#include "base/path_service.h"
#include "ui/gfx/linux/fontconfig_font_files.h"
#endif  // BUILDFLAG(IS_LINUX)

#if BUILDFLAG(IS_CHROMEOS)
#include "base/check_deref.h"
#include "base/containers/flat_set.h"
#include "base/files/file_path.h"
#include "base/files/file_util.h"
#endif  // BUILDFLAG(IS_CHROMEOS)

namespace gfx {

namespace {

#if BUILDFLAG(IS_LINUX)
FontconfigFontFilesProvider& FontFilesProvider() {
  static base::NoDestructor<FontconfigFontFilesProvider> provider;
  return *provider;
}

constexpr char kWindowsScanRules[] = R"(<?xml version="1.0"?>
<!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">
<fontconfig>
  <match target="scan"><test name="family"><string>Microsoft Sans Serif</string></test><edit name="family" mode="append"><string>MS Sans Serif</string></edit></match>
  <match target="scan"><test name="family"><string>Times New Roman</string></test><edit name="family" mode="append"><string>MS Serif</string></edit></match>
  <match target="scan"><test name="family"><string>Franklin Gothic Medium</string></test><edit name="family" mode="append"><string>Franklin Gothic</string></edit></match>
  <match target="scan"><test name="family"><string>Segoe UI Variable</string></test><test name="variable"><bool>true</bool></test><edit name="family" mode="assign"><string>Segoe UI Variable Text</string></edit></match>
  <match target="scan"><test name="family"><string>Segoe UI Variable</string></test><test name="style" compare="contains"><string>Display</string></test><edit name="family" mode="assign"><string>Segoe UI Variable Display</string></edit></match>
  <match target="scan"><test name="family"><string>Segoe UI Variable</string></test><test name="style" compare="contains"><string>Small</string></test><edit name="family" mode="assign"><string>Segoe UI Variable Small</string></edit></match>
  <match target="scan"><test name="family"><string>Segoe UI Variable</string></test><test name="style" compare="contains"><string>Text</string></test><edit name="family" mode="assign"><string>Segoe UI Variable Text</string></edit></match>
  <match target="scan"><test name="family"><string>Segoe UI Variable</string></test><test name="style"><string>Regular</string></test><edit name="family" mode="assign"><string>Segoe UI Variable Text</string></edit></match>
  <match target="scan"><test name="family"><string>Sitka</string></test><test name="variable"><bool>true</bool></test><edit name="family" mode="assign"><string>Sitka Text</string></edit></match>
  <match target="scan"><test name="family"><string>Sitka</string></test><test name="style" compare="contains"><string>Banner</string></test><edit name="family" mode="assign"><string>Sitka Banner</string></edit></match>
  <match target="scan"><test name="family"><string>Sitka</string></test><test name="style" compare="contains"><string>Display</string></test><edit name="family" mode="assign"><string>Sitka Display</string></edit></match>
  <match target="scan"><test name="family"><string>Sitka</string></test><test name="style" compare="contains"><string>Subheading</string></test><edit name="family" mode="assign"><string>Sitka Subheading</string></edit></match>
  <match target="scan"><test name="family"><string>Sitka</string></test><test name="style" compare="contains"><string>Heading</string></test><edit name="family" mode="assign"><string>Sitka Heading</string></edit></match>
  <match target="scan"><test name="family"><string>Sitka</string></test><test name="style" compare="contains"><string>Small</string></test><edit name="family" mode="assign"><string>Sitka Small</string></edit></match>
  <match target="scan"><test name="family"><string>Sitka</string></test><test name="style" compare="contains"><string>Text</string></test><edit name="family" mode="assign"><string>Sitka Text</string></edit></match>
  <match target="scan"><test name="family"><string>Malgun Gothic Semilight</string></test><edit name="family" mode="delete"/></match>
  <match target="scan"><test name="family"><string>Segoe UI Semilight</string></test><edit name="family" mode="delete"/></match>
  <match target="scan"><test name="family"><string>Leelawadee UI Semilight</string></test><edit name="family" mode="delete"/></match>
  <match target="scan"><test name="family"><string>Nirmala UI Semilight</string></test><edit name="family" mode="delete"/></match>
  <match target="scan"><test name="family"><string>Nirmala Text Semilight</string></test><edit name="family" mode="delete"/></match>
  <match target="scan"><test name="family"><string>Yu Gothic UI Semilight</string></test><edit name="family" mode="delete"/></match>
</fontconfig>
)";

std::vector<std::string>& WindowsDirPrefixes() {
  static base::NoDestructor<std::vector<std::string>> prefixes;
  return *prefixes;
}

std::vector<std::string>& MacosDirPrefixes() {
  static base::NoDestructor<std::vector<std::string>> prefixes;
  return *prefixes;
}

void AppendFontDirFiles(FcConfig* config,
                        const base::FilePath& dir,
                        bool recursive) {
  base::FileEnumerator fonts(dir, recursive, base::FileEnumerator::FILES);
  for (base::FilePath file = fonts.Next(); !file.empty(); file = fonts.Next()) {
    FcConfigAppFontAddFile(
        config, reinterpret_cast<const FcChar8*>(file.value().c_str()));
  }
}

void AppendMacosFontPackToConfig(FcConfig* config) {
  if (!config || base::CommandLine::ForCurrentProcess()->HasSwitch("type")) {
    return;
  }
  std::vector<base::FilePath> dirs;
  if (const char* env_dir = std::getenv("SHUTTLE_MACOS_FONTS_DIR");
      env_dir && *env_dir) {
    base::FilePath p(env_dir);
    if (base::DirectoryExists(p)) {
      dirs.push_back(p);
    }
  }
  if (dirs.empty()) {
    if (const char* home = std::getenv("HOME"); home && *home) {
      base::FilePath p =
          base::FilePath(home).Append(".local/share/shuttle/fonts/macos");
      if (base::DirectoryExists(p)) {
        dirs.push_back(p);
      }
    }
  }
  if (dirs.empty()) {
    base::FilePath exe_dir;
    if (base::PathService::Get(base::DIR_EXE, &exe_dir)) {
      base::FilePath p = exe_dir.Append("browser_fonts").Append("macos");
      if (base::DirectoryExists(p)) {
        dirs.push_back(p);
      }
    }
  }
  for (const base::FilePath& dir : dirs) {
    MacosDirPrefixes().push_back(dir.value());
    AppendFontDirFiles(config, dir, /*recursive=*/true);
  }
}

void AppendWindowsFontPackToConfig(FcConfig* config) {
  if (!config || base::CommandLine::ForCurrentProcess()->HasSwitch("type")) {
    return;
  }
  std::vector<base::FilePath> files;
  if (FontFilesProvider()) {
    files = FontFilesProvider().Run();
  }
  std::vector<base::FilePath> dirs;
  if (files.empty()) {
    if (const char* env_dir = std::getenv("SHUTTLE_WINDOWS_FONTS_DIR");
        env_dir && *env_dir) {
      base::FilePath p(env_dir);
      if (base::DirectoryExists(p)) {
        dirs.push_back(p);
      }
    }
    if (dirs.empty()) {
      if (const char* home = std::getenv("HOME"); home && *home) {
        base::FilePath p =
            base::FilePath(home).Append(".local/share/shuttle/fonts/windows");
        if (base::DirectoryExists(p)) {
          dirs.push_back(p);
        }
      }
    }
    if (dirs.empty()) {
      base::FilePath exe_dir;
      if (base::PathService::Get(base::DIR_EXE, &exe_dir)) {
        base::FilePath root = exe_dir.Append("browser_fonts");
        if (base::DirectoryExists(root.Append("windows"))) {
          dirs.push_back(root.Append("windows"));
        } else if (base::DirectoryExists(root.Append("base_win11"))) {
          dirs.push_back(root.Append("base_win11"));
          if (base::DirectoryExists(root.Append("emoji_v151"))) {
            dirs.push_back(root.Append("emoji_v151"));
          }
        }
      }
    }
    if (dirs.empty()) {
      base::FilePath wsl_win_fonts("/mnt/c/Windows/Fonts");
      if (base::DirectoryExists(wsl_win_fonts)) {
        dirs.push_back(wsl_win_fonts);
      }
    }
  }
  if (files.empty() && dirs.empty()) {
    return;
  }
  FcConfigParseAndLoadFromMemory(
      config, reinterpret_cast<const FcChar8*>(kWindowsScanRules), FcTrue);
  for (const base::FilePath& dir : dirs) {
    WindowsDirPrefixes().push_back(dir.value());
    base::FileEnumerator fonts(dir, /*recursive=*/false,
                               base::FileEnumerator::FILES);
    for (base::FilePath file = fonts.Next(); !file.empty();
         file = fonts.Next()) {
      files.push_back(file);
    }
  }
  for (const base::FilePath& file : files) {
    if (WindowsDirPrefixes().empty()) {
      WindowsDirPrefixes().push_back(file.DirName().value());
    }
    FcConfigAppFontAddFile(
        config, reinterpret_cast<const FcChar8*>(file.value().c_str()));
  }
}

std::vector<std::string> ExtractFamiliesFromSet(
    FcFontSet* set,
    const std::vector<std::string>& path_prefixes) {
  std::vector<std::string> out;
  if (!set) {
    return out;
  }
  std::set<std::string> seen;
  for (int i = 0; i < set->nfont; ++i) {
    FcPattern* pat = UNSAFE_TODO(set->fonts[i]);
    if (!path_prefixes.empty()) {
      FcChar8* file_ptr = nullptr;
      if (FcPatternGetString(pat, FC_FILE, 0, &file_ptr) != FcResultMatch ||
          !file_ptr) {
        continue;
      }
      std::string_view file_sv(reinterpret_cast<const char*>(file_ptr));
      bool matched = false;
      for (const std::string& prefix : path_prefixes) {
        if (file_sv.starts_with(prefix)) {
          matched = true;
          break;
        }
      }
      if (!matched) {
        continue;
      }
    }
    for (int j = 0;; ++j) {
      FcChar8* family = nullptr;
      if (FcPatternGetString(pat, FC_FAMILY, j, &family) != FcResultMatch ||
          !family) {
        break;
      }
      std::string s(reinterpret_cast<const char*>(family));
      if (!s.empty() && seen.insert(s).second) {
        out.push_back(std::move(s));
      }
    }
  }
  return out;
}
#endif  // BUILDFLAG(IS_LINUX)

#if BUILDFLAG(IS_CHROMEOS)
constexpr base::FilePath::CharType kGoogleSansVariablePath[] =
    FILE_PATH_LITERAL("/usr/share/fonts/google-sans/variable");
constexpr base::FilePath::CharType kGoogleSansStaticPath[] =
    FILE_PATH_LITERAL("/usr/share/fonts/google-sans/static");

// This should match `imageloader::kImageloaderMountBase` from
// //third_party/cros_system_api/constants/imageloader.h.
constexpr base::FilePath::CharType kImageloaderMountBase[] =
    FILE_PATH_LITERAL("/run/imageloader/");
#endif  // BUILDFLAG(IS_CHROMEOS)

// A singleton class to wrap a global font-config configuration. The
// configuration reference counter is incremented to avoid the deletion of the
// structure while being used. This class is single-threaded and should only be
// used on the UI-Thread.
class COMPONENT_EXPORT(GFX) GlobalFontConfig {
 public:
  GlobalFontConfig() {
    // Environment variable FC_FONTATIONS=1 is required here to use Fontations,
    // instead of FreeType, indexing in FontConfig. Calling setenv here can race
    // with getenv in a multithreaded context. Therefore, the setenv is done in
    // ContentMainRunnerImpl::Initialize() to ensure it is configured before any
    // threads are created, avoiding the race between setenv and getenv.

    // Without this call, the FontConfig library gets implicitly initialized
    // on the first call to FontConfig. Since it's not safe to initialize it
    // concurrently from multiple threads, we explicitly initialize it here
    // to prevent races when there are multiple renderer's querying the library:
    // http://crbug.com/404311
    // Note that future calls to FcInit() are safe no-ops per the FontConfig
    // interface.
    FcInit();

    fc_config_ = FcConfigGetCurrent();
    FcConfigReference(fc_config_);
#if BUILDFLAG(IS_LINUX)
    AppendWindowsFontPackToConfig(fc_config_);
    AppendMacosFontPackToConfig(fc_config_);
#endif
#if BUILDFLAG(IS_CHROMEOS)
    // TODO(b/268691415): Leave until M119 when all builds have the variable
    // font.
    if (base::PathExists(base::FilePath(kGoogleSansVariablePath))) {
      const FcChar8* kVariableFontPath =
          reinterpret_cast<const FcChar8*>(kGoogleSansVariablePath);
      // Adds the folder to the available fonts in the application. Returns
      // false only when fonts cannot be added due to "allocation failure".
      // https://www.freedesktop.org/software/fontconfig/fontconfig-devel/fcconfigappfontadddir.html
      CHECK(FcConfigAppFontAddDir(fc_config_, kVariableFontPath));
    } else {
      const FcChar8* kStaticFontPath =
          reinterpret_cast<const FcChar8*>(kGoogleSansStaticPath);
      CHECK(FcConfigAppFontAddDir(fc_config_, kStaticFontPath));
    }
#endif  // BUILDFLAG(IS_CHROMEOS)

    // Set rescan interval to 0 to disable re-scan. Re-scanning in the
    // background is a source of thread safety issues.
    // See in http://crbug.com/1004254.
    FcBool result = FcConfigSetRescanInterval(fc_config_, 0);
    DCHECK_EQ(result, FcTrue);
  }

  GlobalFontConfig(const GlobalFontConfig&) = delete;
  GlobalFontConfig& operator=(const GlobalFontConfig&) = delete;

  ~GlobalFontConfig() { FcConfigDestroy(fc_config_.ExtractAsDangling()); }

  // Retrieve the native font-config FcConfig pointer.
  FcConfig* Get() const {
    DCHECK_EQ(fc_config_, FcConfigGetCurrent());
    return fc_config_;
  }

#if BUILDFLAG(IS_CHROMEOS)
  bool AddAppFontDir(const base::FilePath& dir) {
    if (dir.ReferencesParent()) {
      // Possible path traversal.
      return false;
    }
    if (!base::FilePath(kImageloaderMountBase).IsParent(dir)) {
      // Not a DLC path.
      return false;
    }
    if (app_font_dirs_added_.contains(dir)) {
      // Added before.
      return false;
    }
    app_font_dirs_added_.insert(dir);

    // Points to memory owned by `dir`.
    const FcChar8* dir_fcstring =
        reinterpret_cast<const FcChar8*>(dir.value().c_str());

    // Adds the folder to the available fonts in the application. Returns
    // false only when fonts cannot be added due to "allocation failure".
    // https://www.freedesktop.org/software/fontconfig/fontconfig-devel/fcconfigappfontadddir.html
    return FcConfigAppFontAddDir(fc_config_, dir_fcstring);
  }
#endif  // BUILDFLAG(IS_CHROMEOS)

  // Override the font-config configuration.
  void OverrideForTesting(FcConfig* config) {
    FcConfigSetCurrent(config);
    fc_config_ = config;
  }

  // Retrieve the global font-config configuration.
  static GlobalFontConfig* GetInstance() {
    static base::NoDestructor<GlobalFontConfig> fontconfig;
    return fontconfig.get();
  }

 private:
  raw_ptr<FcConfig> fc_config_ = nullptr;
#if BUILDFLAG(IS_CHROMEOS)
  base::flat_set<base::FilePath> app_font_dirs_added_;
#endif  // BUILDFLAG(IS_CHROMEOS)
};

// Converts Fontconfig FC_HINT_STYLE to FontRenderParams::Hinting.
FontRenderParams::Hinting ConvertFontconfigHintStyle(int hint_style) {
  switch (hint_style) {
    case FC_HINT_SLIGHT:
      return FontRenderParams::HINTING_SLIGHT;
    case FC_HINT_MEDIUM:
      return FontRenderParams::HINTING_MEDIUM;
    case FC_HINT_FULL:
      return FontRenderParams::HINTING_FULL;
    default:
      return FontRenderParams::HINTING_NONE;
  }
}

// Converts Fontconfig FC_RGBA to FontRenderParams::SubpixelRendering.
FontRenderParams::SubpixelRendering ConvertFontconfigRgba(int rgba) {
  switch (rgba) {
    case FC_RGBA_RGB:
      return FontRenderParams::SUBPIXEL_RENDERING_RGB;
    case FC_RGBA_BGR:
      return FontRenderParams::SUBPIXEL_RENDERING_BGR;
    case FC_RGBA_VRGB:
      return FontRenderParams::SUBPIXEL_RENDERING_VRGB;
    case FC_RGBA_VBGR:
      return FontRenderParams::SUBPIXEL_RENDERING_VBGR;
    default:
      return FontRenderParams::SUBPIXEL_RENDERING_NONE;
  }
}

// Extracts a string property from a font-config pattern (e.g. FcPattern).
std::string GetFontConfigPropertyAsString(FcPattern* pattern,
                                          const char* property) {
  FcChar8* text = nullptr;
  if (FcPatternGetString(pattern, property, 0, &text) != FcResultMatch ||
      text == nullptr) {
    return std::string();
  }
  return std::string(reinterpret_cast<const char*>(text));
}

// Extracts an integer property from a font-config pattern (e.g. FcPattern).
int GetFontConfigPropertyAsInt(FcPattern* pattern,
                               const char* property,
                               int default_value) {
  int value = -1;
  if (FcPatternGetInteger(pattern, property, 0, &value) != FcResultMatch) {
    return default_value;
  }
  return value;
}

// Extracts an boolean property from a font-config pattern (e.g. FcPattern).
bool GetFontConfigPropertyAsBool(FcPattern* pattern, const char* property) {
  FcBool value = FcFalse;
  if (FcPatternGetBool(pattern, property, 0, &value) != FcResultMatch) {
    return false;
  }
  return value != FcFalse;
}

}  // namespace

void InitializeGlobalFontConfigAsync() {
  CHECK(base::FeatureList::IsEnabled(features::kAsyncFontconfigInitialization));
#if BUILDFLAG(IS_LINUX)
  // browser: CreateWindowsFontConfig() swaps Fontconfig's current config
  // inside GlobalFontConfig's constructor; initialize synchronously in the
  // browser process when presenting Windows so earlier lookups cannot race and
  // observe the host's fonts.
  const base::CommandLine* cmd = base::CommandLine::ForCurrentProcess();
  if (!cmd->HasSwitch("type")) {
    GlobalFontConfig::GetInstance();
    return;
  }
#endif
  if (base::ThreadPoolInstance::Get()) {
    base::ThreadPool::PostTask(
        FROM_HERE,
        {base::MayBlock(), base::TaskPriority::USER_BLOCKING,
         base::TaskShutdownBehavior::SKIP_ON_SHUTDOWN},
        base::BindOnce([]() { GlobalFontConfig::GetInstance(); }));
  } else {
    GlobalFontConfig::GetInstance();
  }
}

#if BUILDFLAG(IS_LINUX)
void SetFontconfigFontFilesProvider(FontconfigFontFilesProvider provider) {
  FontFilesProvider() = std::move(provider);
}
#endif

FcConfig* GetGlobalFontConfig() {
  return GlobalFontConfig::GetInstance()->Get();
}

void OverrideGlobalFontConfigForTesting(FcConfig* config) {
  return GlobalFontConfig::GetInstance()->OverrideForTesting(config);
}

std::string GetFontName(FcPattern* pattern) {
  return GetFontConfigPropertyAsString(pattern, FC_FAMILY);
}

std::string GetFilename(FcPattern* pattern) {
  return GetFontConfigPropertyAsString(pattern, FC_FILE);
}

base::FilePath GetFontPath(FcPattern* pattern) {
  std::string filename = GetFilename(pattern);

  // Obtains the system root directory in 'config' if available. All files
  // (including file properties in patterns) obtained from this 'config' are
  // relative to this system root directory.
  const char* sysroot =
      reinterpret_cast<const char*>(FcConfigGetSysRoot(nullptr));
  if (!sysroot) {
    return base::FilePath(filename);
  }

  // Paths may be specified with a heading slash (e.g.
  // /test_fonts/DejaVuSans.ttf).
  if (!filename.empty() && base::FilePath::IsSeparator(filename[0])) {
    filename = filename.substr(1);
  }

  if (filename.empty()) {
    return base::FilePath();
  }

  return base::FilePath(sysroot).Append(filename);
}

int GetFontTtcIndex(FcPattern* pattern) {
  return GetFontConfigPropertyAsInt(pattern, FC_INDEX, 0);
}

bool IsFontBold(FcPattern* pattern) {
  int weight = GetFontConfigPropertyAsInt(pattern, FC_WEIGHT, FC_WEIGHT_NORMAL);
  return weight >= FC_WEIGHT_BOLD;
}

bool IsFontItalic(FcPattern* pattern) {
  int slant = GetFontConfigPropertyAsInt(pattern, FC_SLANT, FC_SLANT_ROMAN);
  return slant != FC_SLANT_ROMAN;
}

bool IsFontScalable(FcPattern* pattern) {
  return GetFontConfigPropertyAsBool(pattern, FC_SCALABLE);
}

std::string GetFontFormat(FcPattern* pattern) {
  return GetFontConfigPropertyAsString(pattern, FC_FONTFORMAT);
}

void GetFontRenderParamsFromFcPattern(FcPattern* pattern,
                                      FontRenderParams* param_out) {
  FcBool fc_antialias = 0;
  if (FcPatternGetBool(pattern, FC_ANTIALIAS, 0, &fc_antialias) ==
      FcResultMatch) {
    param_out->antialiasing = fc_antialias;
  }

  FcBool fc_autohint = 0;
  if (FcPatternGetBool(pattern, FC_AUTOHINT, 0, &fc_autohint) ==
      FcResultMatch) {
    param_out->autohinter = fc_autohint;
  }

  FcBool fc_bitmap = 0;
  if (FcPatternGetBool(pattern, FC_EMBEDDED_BITMAP, 0, &fc_bitmap) ==
      FcResultMatch) {
    param_out->use_bitmaps = fc_bitmap;
  }

  FcBool fc_hinting = 0;
  if (FcPatternGetBool(pattern, FC_HINTING, 0, &fc_hinting) == FcResultMatch) {
    int fc_hint_style = FC_HINT_NONE;
    if (fc_hinting) {
      FcPatternGetInteger(pattern, FC_HINT_STYLE, 0, &fc_hint_style);
    }
    param_out->hinting = ConvertFontconfigHintStyle(fc_hint_style);
  }

  int fc_rgba = FC_RGBA_NONE;
  if (FcPatternGetInteger(pattern, FC_RGBA, 0, &fc_rgba) == FcResultMatch) {
    param_out->subpixel_rendering = ConvertFontconfigRgba(fc_rgba);
  }
}

#if BUILDFLAG(IS_CHROMEOS)
bool AddAppFontDir(const base::FilePath& dir) {
  return CHECK_DEREF(GlobalFontConfig::GetInstance()).AddAppFontDir(dir);
}
#endif  // BUILDFLAG(IS_CHROMEOS)

#if BUILDFLAG(IS_LINUX)
const std::vector<std::string>& GetShuttleWindowsFontFamilies() {
  static const base::NoDestructor<std::vector<std::string>> families([] {
    FcConfig* cfg = GetGlobalFontConfig();
    if (!cfg || WindowsDirPrefixes().empty()) {
      return std::vector<std::string>{};
    }
    return ExtractFamiliesFromSet(FcConfigGetFonts(cfg, FcSetApplication),
                                  WindowsDirPrefixes());
  }());
  return *families;
}

const std::vector<std::string>& GetShuttleMacosFontFamilies() {
  static const base::NoDestructor<std::vector<std::string>> families([] {
    FcConfig* cfg = GetGlobalFontConfig();
    if (!cfg || MacosDirPrefixes().empty()) {
      return std::vector<std::string>{};
    }
    return ExtractFamiliesFromSet(FcConfigGetFonts(cfg, FcSetApplication),
                                  MacosDirPrefixes());
  }());
  return *families;
}

const std::vector<std::string>& GetShuttleLinuxFontFamilies() {
  static const base::NoDestructor<std::vector<std::string>> families([] {
    FcConfig* cfg = GetGlobalFontConfig();
    return cfg ? ExtractFamiliesFromSet(FcConfigGetFonts(cfg, FcSetSystem),
                                        {})
               : std::vector<std::string>{};
  }());
  return *families;
}
#endif  // BUILDFLAG(IS_LINUX)

}  // namespace gfx
