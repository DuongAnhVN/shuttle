// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/shuttle/captcha_rules.h"

#include <cmath>
#include <string>
#include <string_view>

#include "base/json/json_reader.h"
#include "base/strings/strcat.h"
#include "base/values.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace shuttle {
namespace {

base::DictValue ParseDict(const std::string& json) {
  std::optional<base::Value> value =
      base::JSONReader::Read(json, base::JSON_PARSE_RFC);
  CHECK(value && value->is_dict());
  return std::move(value->GetDict());
}

const char kGoodRuleJson[] = R"({
  "id": "example-slide",
  "name": "Example puzzle",
  "enabled": true,
  "match": {
    "page": {"hosts": ["verify.example.com", "*.captcha.example.org"],
             "pathPrefixes": ["/check"]},
    "frame": {"scope": "iframe", "hosts": ["*.example.com"]}
  },
  "detect": {
    "root": "div.pz",
    "requiredSelectors": [".bg", ".piece"],
    "excludedSelectors": [".ok"],
    "requireVisible": true
  },
  "type": "puzzle-slide",
  "binding": {"background": ".bg", "piece": ".piece", "handle": ".hd",
              "track": ".tr", "instruction": ".tip"},
  "success": {"text": "ok", "url": "/done"},
  "failure": {"selector": ".no"},
  "travelMode": "ratio"
})";

base::DictValue PageOnlyArgs(const char* hosts_json) {
  return ParseDict(base::StrCat(
      {R"({"revision":1,"rules":[{"id":"x","enabled":true,"match":{"page":{)",
       R"("hosts":)", hosts_json,
       R"(}},"detect":{"root":"x"},"type":"puzzle-slide","binding":{)",
       R"("background":"b","piece":"p","handle":"h","track":"t"}}}]})"}));
}

// --- ParseCaptchaRules ----------------------------------------------------------

TEST(CaptchaRulesParseTest, ValidSnapshot) {
  base::DictValue args =
      base::DictValue().Set("revision", 7).Set("rules", base::ListValue());
  args.FindList("rules")->Append(base::Value(ParseDict(kGoodRuleJson)));
  int revision = 0;
  std::vector<CaptchaRule> rules;
  std::vector<CaptchaRulesError> errors;
  ASSERT_TRUE(ParseCaptchaRules(args, &revision, &rules, &errors))
      << (errors.empty() ? "" : errors.front().error);
  EXPECT_EQ(revision, 7);
  ASSERT_EQ(rules.size(), 1u);
  EXPECT_EQ(rules[0].id, "example-slide");
  EXPECT_TRUE(rules[0].enabled);
  EXPECT_TRUE(rules[0].has_page);
  ASSERT_EQ(rules[0].page.hosts.size(), 2u);
  EXPECT_TRUE(rules[0].has_frame);
  EXPECT_FALSE(rules[0].frame_scope_main);
  ASSERT_EQ(rules[0].detect.required_selectors.size(), 2u);
  EXPECT_EQ(rules[0].binding.handle, ".hd");
  EXPECT_EQ(rules[0].success.url, "/done");
  EXPECT_FALSE(rules[0].travel_direct);
  // Canonical serialization round-trips through the parser.
  const std::string canonical = SerializeCaptchaRules(rules);
  base::DictValue again = base::DictValue()
                              .Set("revision", 8)
                              .Set("rules", base::ListValue());
  std::optional<base::Value> list =
      base::JSONReader::Read(canonical, base::JSON_PARSE_RFC);
  ASSERT_TRUE(list && list->is_list());
  again.FindList("rules")->Append(std::move(list->GetList()[0]));
  int revision2 = 0;
  std::vector<CaptchaRule> rules2;
  std::vector<CaptchaRulesError> errors2;
  EXPECT_TRUE(ParseCaptchaRules(again, &revision2, &rules2, &errors2));
}

TEST(CaptchaRulesParseTest, UnknownKeysRejected) {
  base::DictValue rule = ParseDict(kGoodRuleJson);
  rule.Set("policy", base::DictValue().Set("mode", "auto-solve"));
  base::DictValue args = base::DictValue().Set("revision", 1);
  base::ListValue rules;
  rules.Append(std::move(rule));
  args.Set("rules", std::move(rules));
  int revision = 0;
  std::vector<CaptchaRule> parsed;
  std::vector<CaptchaRulesError> errors;
  EXPECT_FALSE(ParseCaptchaRules(args, &revision, &parsed, &errors));
  ASSERT_FALSE(errors.empty());
  EXPECT_EQ(errors.front().rule_id, "example-slide");
}

TEST(CaptchaRulesParseTest, BadIdsAndSelectorsRejected) {
  struct {
    const char* json;
  } cases[] = {
      // id: uppercase.
      {R"({"id":"Bad","enabled":true,"match":{"page":{"hosts":["a.com"]}},
          "detect":{"root":"x"},"type":"puzzle-slide",
          "binding":{"background":"b","piece":"p","handle":"h","track":"t"}})"},
      // id: leading hyphen.
      {R"({"id":"-x","enabled":true,"match":{"page":{"hosts":["a.com"]}},
          "detect":{"root":"x"},"type":"puzzle-slide",
          "binding":{"background":"b","piece":"p","handle":"h","track":"t"}})"},
      // selector with a control character (escaped NUL).
      {R"({"id":"x","enabled":true,"match":{"page":{"hosts":["a.com"]}},
          "detect":{"root":"a\u0000b"},"type":"puzzle-slide",
          "binding":{"background":"b","piece":"p","handle":"h","track":"t"}})"},
      // host with a port.
      {R"({"id":"x","enabled":true,
          "match":{"page":{"hosts":["a.com:8443"]}},
          "detect":{"root":"x"},"type":"puzzle-slide",
           "binding":{"background":"b","piece":"p","handle":"h","track":"t"}})"},
      // Host label has an invalid character in the final label.
      {R"({"id":"x","enabled":true,
          "match":{"page":{"hosts":["a.co_m"]}},
          "detect":{"root":"x"},"type":"puzzle-slide",
          "binding":{"background":"b","piece":"p","handle":"h","track":"t"}})"},
      // Final label ends with a hyphen.
      {R"({"id":"x","enabled":true,
          "match":{"page":{"hosts":["a.com-"]}},
          "detect":{"root":"x"},"type":"puzzle-slide",
          "binding":{"background":"b","piece":"p","handle":"h","track":"t"}})"},
      // path prefix without a leading slash.
      {R"({"id":"x","enabled":true,
          "match":{"page":{"hosts":["a.com"],"pathPrefixes":["check"]}},
          "detect":{"root":"x"},"type":"puzzle-slide",
          "binding":{"background":"b","piece":"p","handle":"h","track":"t"}})"},
      // wrong type.
      {R"({"id":"x","enabled":true,"match":{"page":{"hosts":["a.com"]}},
          "detect":{"root":"x"},"type":"image-click",
          "binding":{"background":"b","piece":"p","handle":"h","track":"t"}})"},
      // a "javascript" field is not a rule key at all.
      {R"({"id":"x","enabled":true,"match":{"page":{"hosts":["a.com"]}},
          "detect":{"root":"x","javascript":"alert(1)"},"type":"puzzle-slide",
          "binding":{"background":"b","piece":"p","handle":"h","track":"t"}})"},
  };
  for (const auto& test : cases) {
    base::DictValue args = base::DictValue().Set("revision", 1);
    base::ListValue rules;
    rules.Append(base::Value(ParseDict(test.json)));
    args.Set("rules", std::move(rules));
    int revision = 0;
    std::vector<CaptchaRule> parsed;
    std::vector<CaptchaRulesError> errors;
    EXPECT_FALSE(ParseCaptchaRules(args, &revision, &parsed, &errors))
        << test.json;
  }
}

TEST(CaptchaRulesParseTest, DuplicateIdsAndBadRevision) {
  base::DictValue args = base::DictValue().Set("revision", 0);
  base::ListValue rules;
  args.Set("rules", std::move(rules));
  int revision = 0;
  std::vector<CaptchaRule> parsed;
  std::vector<CaptchaRulesError> errors;
  EXPECT_FALSE(ParseCaptchaRules(args, &revision, &parsed, &errors));

  base::DictValue rule = ParseDict(kGoodRuleJson);
  base::DictValue twice = base::DictValue().Set("revision", 1);
  base::ListValue list;
  list.Append(base::Value(rule.Clone()));
  list.Append(std::move(rule));
  twice.Set("rules", std::move(list));
  errors.clear();
  EXPECT_FALSE(ParseCaptchaRules(twice, &revision, &parsed, &errors));
  ASSERT_FALSE(errors.empty());
  EXPECT_EQ(errors.front().error, "duplicate rule id");
}

// --- Host and URL matching --------------------------------------------------------

TEST(CaptchaRulesMatchTest, Hosts) {
  EXPECT_TRUE(CaptchaHostMatches("verify.example.com", "verify.example.com"));
  EXPECT_FALSE(
      CaptchaHostMatches("verify.example.com", "xverify.example.com"));
  EXPECT_TRUE(CaptchaHostMatches("*.example.com", "a.example.com"));
  EXPECT_TRUE(CaptchaHostMatches("*.example.com", "a.b.example.com"));
  EXPECT_FALSE(CaptchaHostMatches("*.example.com", "example.com"));  // no apex
  EXPECT_FALSE(CaptchaHostMatches("*.example.com", "notexample.com"));
  EXPECT_FALSE(CaptchaHostMatches("*.example.com", "axexample.com"));
  EXPECT_FALSE(CaptchaHostMatches("*.example.com", "example.org"));
}

TEST(CaptchaRulesMatchTest, InvalidHostLabelsRejected) {
  for (const char* host : {"a.co_m", "a.com-", "a.-com", "a..com", "a."}) {
    base::DictValue args = PageOnlyArgs(base::StrCat({"[\"", host, "\"]"}).c_str());
    int revision = 0;
    std::vector<CaptchaRule> rules;
    std::vector<CaptchaRulesError> errors;
    EXPECT_FALSE(ParseCaptchaRules(args, &revision, &rules, &errors)) << host;
  }
}

TEST(CaptchaRulesMatchTest, Paths) {
  CaptchaUrlMatch match;
  match.hosts = {"a.com"};
  EXPECT_TRUE(CaptchaUrlMatchHits(match, "a.com", ""));  // "" reads as "/"
  match.path_prefixes = {"/check"};
  EXPECT_TRUE(CaptchaUrlMatchHits(match, "a.com", "/check"));
  EXPECT_TRUE(CaptchaUrlMatchHits(match, "a.com", "/check?id=1"));
  EXPECT_FALSE(CaptchaUrlMatchHits(match, "a.com", "/other"));
  EXPECT_FALSE(CaptchaUrlMatchHits(match, "a.com", "/notcheck"));
}

TEST(CaptchaRulesMatchTest, RuleAppliesToFrame) {
  int revision = 0;
  std::vector<CaptchaRule> rules;
  std::vector<CaptchaRulesError> errors;
  ASSERT_TRUE(ParseCaptchaRules(PageOnlyArgs(R"(["a.com"])"), &revision,
                                &rules, &errors));
  ASSERT_EQ(rules.size(), 1u);
  // page-only rules address the main frame only.
  EXPECT_TRUE(CaptchaRuleAppliesToFrame(rules[0], true, "a.com", "/", "a.com",
                                        "/"));
  EXPECT_FALSE(CaptchaRuleAppliesToFrame(rules[0], false, "a.com", "/", "a.com",
                                         "/"));
  EXPECT_FALSE(CaptchaRuleAppliesToFrame(rules[0], true, "b.com", "/", "a.com",
                                         "/"));
}

// --- QuoteAsJsonLiteral -------------------------------------------------------------

TEST(CaptchaRulesEscapeTest, QuoteAsJsonLiteral) {
  // The quote and the backslash are escaped, so the value can never close the
  // literal it is placed into.
  EXPECT_EQ(QuoteAsJsonLiteral("\"alert(1)//\""),
            "\"\\\"alert(1)//\\\"\"");
  EXPECT_EQ(QuoteAsJsonLiteral("a\nb"), "\"a\\nb\"");
  // The check spec keeps every selector inside one literal (JSON.parse input):
  std::vector<const CaptchaRule*> refs;
  CaptchaRule rule;
  rule.id = "x";
  rule.detect.root = "div['\"]";
  refs.push_back(&rule);
  const std::string spec = CaptchaCheckSpecJson(refs);
  const std::string literal = QuoteAsJsonLiteral(spec);
  EXPECT_EQ(literal.front(), '"');
  EXPECT_EQ(literal.back(), '"');
  EXPECT_EQ(literal.find('\n'), std::string::npos);  // no raw newlines
}

// --- BuildSlidePlan ------------------------------------------------------------------

TEST(CaptchaRulesPlanTest, ContractMaths) {
  // bg 300 wide, piece 50, handle 40, track 300: ratio travel for p=0.5 is
  // 150 * (300 - 40) / (300 - 50) = 156; from the handle centre (140, 20).
  const std::optional<CaptchaSlideMath> ratio =
      BuildSlidePlan(0.5, 300.0, 50.0, 40.0, 140.0, 20.0, 300.0, false);
  ASSERT_TRUE(ratio.has_value());
  EXPECT_DOUBLE_EQ(ratio->from_x, 140.0);
  EXPECT_DOUBLE_EQ(ratio->from_y, 20.0);
  EXPECT_DOUBLE_EQ(ratio->to_x, 140.0 + 156.0);
  EXPECT_EQ(ratio->moves, 14);
  EXPECT_EQ(ratio->hold_ms, 120);

  // direct: travel = 150, clamped into [0, track - handle] = [0, 260].
  const std::optional<CaptchaSlideMath> direct =
      BuildSlidePlan(0.5, 300.0, 50.0, 40.0, 140.0, 20.0, 300.0, true);
  ASSERT_TRUE(direct.has_value());
  EXPECT_DOUBLE_EQ(direct->to_x, 290.0);

  // p = 1 ratio: 300 * 260 / 250 = 312 -> clamp to 260.
  const std::optional<CaptchaSlideMath> maxed =
      BuildSlidePlan(1.0, 300.0, 50.0, 40.0, 140.0, 20.0, 300.0, false);
  ASSERT_TRUE(maxed.has_value());
  EXPECT_DOUBLE_EQ(maxed->to_x, 140.0 + 260.0);

  // Degenerate background == piece: ratio falls back to direct.
  const std::optional<CaptchaSlideMath> fallback =
      BuildSlidePlan(0.5, 300.0, 300.0, 40.0, 140.0, 20.0, 300.0, false);
  ASSERT_TRUE(fallback.has_value());
  EXPECT_DOUBLE_EQ(fallback->to_x, 290.0);

  // Out of range or non-finite input: no plan.
  EXPECT_FALSE(BuildSlidePlan(1.5, 300.0, 50.0, 40.0, 140.0, 20.0, 300.0,
                              false)
                   .has_value());
  EXPECT_FALSE(
      BuildSlidePlan(0.5, 0.0, 50.0, 40.0, 140.0, 20.0, 300.0, false)
          .has_value());
}

// --- BuildCrawlPlan (sample-captcha-trajectory) ---------------------------------

TEST(CaptchaRulesCrawlTest, PressPointAndDefaultLimit) {
  // Shopee-like geometry: track 380 wide, handle 60, background 340 wide.
  // Max travel = min(380 - 60, 0.85 * 340) = min(320, 289) = 289.
  const std::optional<CaptchaCrawlMath> plan =
      BuildCrawlPlan(340.0, 60.0, 165.0, 23.5, 380.0, 0.0, 0.0);
  ASSERT_TRUE(plan.has_value());
  EXPECT_DOUBLE_EQ(plan->from_x, 165.0);
  EXPECT_DOUBLE_EQ(plan->from_y, 23.5);
  EXPECT_DOUBLE_EQ(plan->limit_px, 289.0);
  EXPECT_DOUBLE_EQ(plan->step_px, 3.0);

  // The track travel wins when it is the smaller of the two.
  const std::optional<CaptchaCrawlMath> track_bound =
      BuildCrawlPlan(1000.0, 60.0, 10.0, 10.0, 300.0, 0.0, 0.0);
  ASSERT_TRUE(track_bound.has_value());
  EXPECT_DOUBLE_EQ(track_bound->limit_px, 240.0);
}

TEST(CaptchaRulesCrawlTest, RequestedLimitAndStepAreClamped) {
  // 289 max: an explicit limit above it is clamped, a limit below it is kept.
  const std::optional<CaptchaCrawlMath> clamped =
      BuildCrawlPlan(340.0, 60.0, 165.0, 23.5, 380.0, 900.0, 0.0);
  ASSERT_TRUE(clamped.has_value());
  EXPECT_DOUBLE_EQ(clamped->limit_px, 289.0);
  const std::optional<CaptchaCrawlMath> kept =
      BuildCrawlPlan(340.0, 60.0, 165.0, 23.5, 380.0, 80.0, 5.0);
  ASSERT_TRUE(kept.has_value());
  EXPECT_DOUBLE_EQ(kept->limit_px, 80.0);
  EXPECT_DOUBLE_EQ(kept->step_px, 5.0);
  // Steps stay in 1..50 (a 0 step would never advance, a huge one would skip
  // the trajectory the tool exists to measure).
  EXPECT_DOUBLE_EQ(
      BuildCrawlPlan(340.0, 60.0, 165.0, 23.5, 380.0, 0.0, 500.0)->step_px,
      50.0);
  EXPECT_DOUBLE_EQ(
      BuildCrawlPlan(340.0, 60.0, 165.0, 23.5, 380.0, 0.0, 0.4)->step_px, 1.0);
}

TEST(CaptchaRulesCrawlTest, UnusableGeometryHasNoPlan) {
  // Degenerate sizes, non-finite values and a sub-pixel track: nothing to
  // sample (the tool answers geometry-missing, no input sent).
  EXPECT_FALSE(BuildCrawlPlan(0.0, 60.0, 165.0, 23.5, 380.0, 0.0, 0.0));
  EXPECT_FALSE(BuildCrawlPlan(340.0, 60.0, 165.0, 23.5, 0.0, 0.0, 0.0));
  EXPECT_FALSE(BuildCrawlPlan(340.0, 400.0, 165.0, 23.5, 380.0, 0.0, 0.0));
  EXPECT_FALSE(BuildCrawlPlan(340.0, 60.0, 165.0, 23.5, 60.5, 0.0, 0.0));
  EXPECT_FALSE(
      BuildCrawlPlan(std::nan(""), 60.0, 165.0, 23.5, 380.0, 0.0, 0.0));
  EXPECT_FALSE(
      BuildCrawlPlan(340.0, 60.0, INFINITY, 23.5, 380.0, 0.0, 0.0));
}

TEST(CaptchaRulesCrawlTest, ProportionsAreRoundedToWirePrecision) {
  // Piece centre at x = 100 inside background [20, 20 + 300]: 0.26666.. ->
  // 0.2667 (1e-4). y = 70 in [40, 40 + 60] -> 0.5.
  EXPECT_DOUBLE_EQ(CrawlProportion(100.0, 20.0, 300.0), 0.2667);
  EXPECT_DOUBLE_EQ(CrawlProportion(70.0, 40.0, 60.0), 0.5);
  // Outside the box is still a finite proportion (the page may overshoot).
  EXPECT_DOUBLE_EQ(CrawlProportion(0.0, 20.0, 100.0), -0.2);
  // A degenerate box reports 0, never NaN/inf.
  EXPECT_DOUBLE_EQ(CrawlProportion(10.0, 20.0, 0.0), 0.0);
  EXPECT_DOUBLE_EQ(CrawlProportion(std::nan(""), 20.0, 100.0), 0.0);
}

// --- CrawlStopAfterSample (stopProportion) -------------------------------------------

TEST(CaptchaRulesCrawlStopTest, StopsFifteenPxPastTheFirstCrossing) {
  // The vendor flow: the predicted proportion 0.5 is reached at px 135
  // (proportion = px / 270 here), sampling continues to px 150 and parks:
  // 51 samples at step 3, the count measured live (79 without the stop).
  double crossing = -1;
  double stopped_at = -1;
  int count = 0;
  for (double px = 0; px <= 230; px += 3) {
    ++count;
    if (CrawlStopAfterSample(0.5, px / 270.0, px, &crossing)) {
      stopped_at = px;
      break;
    }
  }
  EXPECT_DOUBLE_EQ(crossing, 135.0);
  EXPECT_DOUBLE_EQ(stopped_at, 150.0);
  EXPECT_EQ(count, 51);
}

TEST(CaptchaRulesCrawlStopTest, FirstCrossingWinsAndDisabledStopNeverFires) {
  // A dip back below the prediction after the crossing must not move it.
  double crossing = -1;
  EXPECT_FALSE(CrawlStopAfterSample(0.5, 0.9, 9.0, &crossing));
  EXPECT_DOUBLE_EQ(crossing, 9.0);
  EXPECT_FALSE(CrawlStopAfterSample(0.5, 0.1, 18.0, &crossing));
  EXPECT_DOUBLE_EQ(crossing, 9.0);
  EXPECT_FALSE(CrawlStopAfterSample(0.5, 0.8, 21.0, &crossing));
  EXPECT_TRUE(CrawlStopAfterSample(0.5, 0.8, 24.0, &crossing));
  // Absent/disabled stop (negative), non-finite input and a null state: false.
  double never = -1;
  EXPECT_FALSE(CrawlStopAfterSample(-1.0, 1.0, 300.0, &never));
  EXPECT_DOUBLE_EQ(never, -1.0);
  EXPECT_FALSE(CrawlStopAfterSample(std::nan(""), 1.0, 300.0, &never));
  EXPECT_FALSE(CrawlStopAfterSample(0.5, std::nan(""), 300.0, &never));
  EXPECT_FALSE(CrawlStopAfterSample(0.5, 1.0, 300.0, nullptr));
  // The crossing sample itself never stops (the overshoot starts from it).
  double fresh = -1;
  EXPECT_FALSE(CrawlStopAfterSample(0.5, 0.5, 135.0, &fresh));
  EXPECT_DOUBLE_EQ(fresh, 135.0);
}

// --- IsValidCaptchaActionSelector (reset-captcha-challenge) --------------------------

TEST(CaptchaRulesResetSelectorTest, VendorSelectorAndBounds) {
  // The vendor's own reset path.
  EXPECT_TRUE(IsValidCaptchaActionSelector(
      "#NEW_CAPTCHA svg[viewBox='0 0 16 16']"));
  EXPECT_TRUE(IsValidCaptchaActionSelector("button.reset"));
  // Empty, over the 512-char bound, control characters and NUL are refused.
  EXPECT_FALSE(IsValidCaptchaActionSelector(""));
  EXPECT_TRUE(IsValidCaptchaActionSelector(std::string(512, 'a')));
  EXPECT_FALSE(IsValidCaptchaActionSelector(std::string(513, 'a')));
  EXPECT_FALSE(IsValidCaptchaActionSelector("svg\n.reset"));
  EXPECT_FALSE(IsValidCaptchaActionSelector(std::string("a\0b", 3)));
  EXPECT_FALSE(IsValidCaptchaActionSelector("svg\t.reset"));
}

// --- IsCaptchaControlRole ------------------------------------------------------------

TEST(CaptchaRulesRoleTest, ControlRolesAreHandleAndTrack) {
  // The knob and the rail animate on their own (a pulsing repaint about every
  // 1.3 s on Shopee), so recheck treats them as geometry-only. Everything
  // else is puzzle content and keeps exact byte equality.
  EXPECT_TRUE(IsCaptchaControlRole("handle"));
  EXPECT_TRUE(IsCaptchaControlRole("track"));
  EXPECT_FALSE(IsCaptchaControlRole("background"));
  EXPECT_FALSE(IsCaptchaControlRole("piece"));
  EXPECT_FALSE(IsCaptchaControlRole("instruction"));
  EXPECT_FALSE(IsCaptchaControlRole("root"));
  EXPECT_FALSE(IsCaptchaControlRole(""));
  EXPECT_FALSE(IsCaptchaControlRole("Handle"));
  EXPECT_FALSE(IsCaptchaControlRole("handle "));
}

}  // namespace
}  // namespace shuttle
