#include "chrome/browser/shuttle/fingerprint_persona.h"

#include "base/version_info/version_info.h"
#include "chrome/browser/shuttle/persona_runtime.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/blink/public/common/renderer_preferences/renderer_preferences.h"

namespace shuttle {
namespace {

TEST(FingerprintPersonaTest, GeneratedVersionMatchesEngine) {
  auto persona = GenerateFingerprintPersona("windows-chrome", 123);
  EXPECT_EQ(persona.browser_version, version_info::GetVersionNumber());
  EXPECT_TRUE(CheckFingerprintPersona(persona).empty());
  EXPECT_TRUE(persona.protection.IsDefault());
}

TEST(FingerprintPersonaTest, MigratesStoredVersionAndPreservesIdentity) {
  auto original = GenerateFingerprintPersona("windows-chrome", 123);
  auto dict = FingerprintPersonaToPrefValue(original);
  dict.FindDict("browser")->Set("version", "99.0.1234.0");
  dict.Set("user_agent",
           "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
           "(KHTML, like Gecko) Chrome/99.0.0.0 Safari/537.36");
  base::Value pref(std::move(dict));
  auto result = FingerprintPersonaFromPrefValue(&pref);
  ASSERT_TRUE(result.persona);
  EXPECT_TRUE(result.version_migrated);
  EXPECT_EQ(original, *result.persona);
}

TEST(FingerprintPersonaTest, InconsistentStoredVersionRemainsCorrupt) {
  auto dict = FingerprintPersonaToPrefValue(
      GenerateFingerprintPersona("windows-chrome", 123));
  dict.FindDict("browser")->Set("version", "99.0.1234.0");
  dict.Set("user_agent", "invalid");
  base::Value pref(std::move(dict));
  auto result = FingerprintPersonaFromPrefValue(&pref);
  EXPECT_EQ(StoredFingerprintPersona::State::kCorrupt, result.state);
  EXPECT_FALSE(result.version_migrated);
  EXPECT_FALSE(result.persona);
}

TEST(FingerprintPersonaTest, RejectsMalformedAndForeignInputVersions) {
  for (const char* version : {"abc", "99.0.1234.0"}) {
    base::Value input(base::DictValue().Set("preset", "windows-chrome")
                                       .Set("browserVersion", version));
    FingerprintPersona out;
    EXPECT_FALSE(ParseFingerprintPersonaInput(input, nullptr, 123, &out).empty());
  }
}

TEST(FingerprintPersonaTest, ProtectionRoundTripAndPresetPreservation) {
  base::DictValue fonts;
  fonts.Set("mode", "allowlist");
  fonts.Set("families", base::ListValue().Append("Arial").Append("Noto Sans"));
  base::DictValue prot;
  prot.Set("level", "standard");
  prot.Set("fonts", std::move(fonts));
  prot.Set("webrtc", "disable_non_proxied_udp");

  base::Value input(base::DictValue()
                        .Set("preset", "linux-chrome")
                        .Set("protection", std::move(prot)));
  FingerprintPersona persona;
  ASSERT_EQ("", ParseFingerprintPersonaInput(input, nullptr, 456, &persona));
  EXPECT_EQ("standard", persona.protection.level);
  EXPECT_EQ("allowlist", persona.protection.fonts.mode);
  ASSERT_EQ(2u, persona.protection.fonts.families.size());
  EXPECT_EQ("disable_non_proxied_udp", persona.protection.webrtc);

  base::Value pref(FingerprintPersonaToPrefValue(persona));
  auto stored = FingerprintPersonaFromPrefValue(&pref);
  ASSERT_TRUE(stored.persona);
  EXPECT_EQ(persona, *stored.persona);

  // Changing preset preserves protection.
  base::Value switch_preset(
      base::DictValue().Set("preset", "windows-chrome"));
  FingerprintPersona switched;
  ASSERT_EQ("", ParseFingerprintPersonaInput(switch_preset, &persona, 456,
                                             &switched));
  EXPECT_EQ("windows-chrome", switched.preset);
  EXPECT_EQ(persona.protection, switched.protection);

  // Renderer prefs receive distinct non-zero tokens and allowlist.
  blink::RendererPreferences prefs;
  ApplyPersonaToRendererPrefs(switched, &prefs);
  EXPECT_NE(0u, prefs.canvas_noise_token);
  EXPECT_NE(0u, prefs.audio_noise_token);
  EXPECT_NE(0u, prefs.rects_noise_token);
  EXPECT_NE(prefs.canvas_noise_token, prefs.audio_noise_token);
  EXPECT_NE(prefs.canvas_noise_token, prefs.rects_noise_token);
  EXPECT_TRUE(prefs.webgl_limits_normalized);
  EXPECT_TRUE(prefs.speech_voices_hidden);
  EXPECT_TRUE(prefs.battery_status_fixed);
  EXPECT_TRUE(prefs.font_allowlist_enabled);
  EXPECT_EQ(2u, prefs.font_allowlist.size());

  ClearPersonaFromRendererPrefs(&prefs);
  EXPECT_EQ(0u, prefs.canvas_noise_token);
  EXPECT_EQ(0u, prefs.audio_noise_token);
  EXPECT_EQ(0u, prefs.rects_noise_token);
  EXPECT_FALSE(prefs.webgl_limits_normalized);
  EXPECT_FALSE(prefs.speech_voices_hidden);
  EXPECT_FALSE(prefs.battery_status_fixed);
  EXPECT_FALSE(prefs.font_allowlist_enabled);
  EXPECT_TRUE(prefs.font_allowlist.empty());
}

TEST(FingerprintPersonaTest, ProtectionValidationRejectsInvalidInputs) {
  {
    base::Value input(
        base::DictValue()
            .Set("preset", "linux-chrome")
            .Set("protection",
                 base::DictValue().Set(
                     "fonts", base::DictValue()
                                  .Set("mode", "allowlist")
                                  .Set("families", base::ListValue()))));
    FingerprintPersona out;
    EXPECT_FALSE(ParseFingerprintPersonaInput(input, nullptr, 1, &out).empty());
  }
  {
    base::Value input(
        base::DictValue()
            .Set("preset", "linux-chrome")
            .Set("protection",
                 base::DictValue().Set(
                     "fonts",
                     base::DictValue()
                         .Set("mode", "allowlist")
                         .Set("families",
                              base::ListValue().Append("Arial").Append(
                                  "Arial")))));
    FingerprintPersona out;
    EXPECT_FALSE(ParseFingerprintPersonaInput(input, nullptr, 1, &out).empty());
  }
}

TEST(FingerprintPersonaTest, MacGpuAlignsArchitectureOnInputOnly) {
  base::Value input(
      base::DictValue()
          .Set("preset", "macos-chrome")
          .Set("webgl",
               base::DictValue()
                   .Set("vendor", "Google Inc. (Apple)")
                   .Set("renderer", "ANGLE (Apple, Apple M2, OpenGL 4.1 Metal)")));
  FingerprintPersona out;
  ASSERT_EQ("", ParseFingerprintPersonaInput(input, nullptr, 77, &out));
  EXPECT_EQ("arm", out.client_hints.architecture);
  EXPECT_GE(out.hardware_concurrency, 8);
  EXPECT_GE(out.device_memory, 8);

  // Stored Mac x86 + Apple GPU from older versions still reads without corrupt.
  out.client_hints.architecture = "x86";
  base::Value legacy_pref(FingerprintPersonaToPrefValue(out));
  auto stored = FingerprintPersonaFromPrefValue(&legacy_pref);
  EXPECT_EQ(StoredFingerprintPersona::State::kPersona, stored.state);
}

TEST(FingerprintPersonaTest, WebRtcProtectionOnlyTightensPolicy) {
  base::Value input(
      base::DictValue()
          .Set("preset", "linux-chrome")
          .Set("protection",
               base::DictValue().Set("webrtc", "public_interface_only")));
  FingerprintPersona persona;
  ASSERT_EQ("", ParseFingerprintPersonaInput(input, nullptr, 99, &persona));

  blink::RendererPreferences prefs;
  prefs.webrtc_ip_handling_policy =
      blink::mojom::WebRtcIpHandlingPolicy::kDisableNonProxiedUdp;
  ApplyPersonaToRendererPrefs(persona, &prefs);
  // public_interface_only must not loosen disable_non_proxied_udp.
  EXPECT_EQ(blink::mojom::WebRtcIpHandlingPolicy::kDisableNonProxiedUdp,
            prefs.webrtc_ip_handling_policy);

  prefs.webrtc_ip_handling_policy =
      blink::mojom::WebRtcIpHandlingPolicy::kDefault;
  prefs.webrtc_ip_handling_urls.push_back("https://example.com");
  ApplyPersonaToRendererPrefs(persona, &prefs);
  EXPECT_EQ(blink::mojom::WebRtcIpHandlingPolicy::kDefaultPublicInterfaceOnly,
            prefs.webrtc_ip_handling_policy);
  EXPECT_TRUE(prefs.webrtc_ip_handling_urls.empty());
}

}  // namespace
}  // namespace shuttle
