// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/shuttle/captcha_rules.h"

#include <cmath>
#include <string>
#include <string_view>

#include "base/json/json_reader.h"
#include "base/strings/strcat.h"
#include "base/strings/string_number_conversions.h"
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
  // else is puzzle content and keeps exact byte equality. This name mapping is
  // only the puzzle-slide alias expansion now; a generic rule declares its
  // kind explicitly.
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

// --- Role map (ITEM 3) ---------------------------------------------------------------

namespace {

// Parses one rule object inside a valid snapshot.
bool ParseOneRuleJson(const std::string& rule_json, CaptchaRule* rule,
                      std::string* error) {
  base::DictValue args =
      base::DictValue().Set("revision", 1).Set("rules", base::ListValue());
  args.FindList("rules")->Append(base::Value(ParseDict(rule_json)));
  int revision = 0;
  std::vector<CaptchaRule> rules;
  std::vector<CaptchaRulesError> errors;
  if (!ParseCaptchaRules(args, &revision, &rules, &errors) || rules.size() != 1) {
    *error = errors.empty() ? "parse failed" : errors.front().error;
    return false;
  }
  *rule = std::move(rules[0]);
  return true;
}

const char kGenericRuleJson[] = R"({
  "id": "generic-grid",
  "enabled": true,
  "match": {"page": {"hosts": ["a.com"]}},
  "detect": {"root": "div.grid"},
  "type": "generic",
  "roles": {
    "tile": {"selector": ".tile", "all": true},
    "status": {"selector": ".status", "required": true, "kind": "control"},
    "answer": {"selector": ".answer", "required": true}
  }
})";

}  // namespace

TEST(CaptchaRulesRolesTest, ParsesTheRoleMapWithDefaults) {
  CaptchaRule rule;
  std::string error;
  ASSERT_TRUE(ParseOneRuleJson(kGenericRuleJson, &rule, &error)) << error;
  EXPECT_TRUE(rule.generic);
  ASSERT_EQ(rule.roles.size(), 3u);
  const CaptchaRoleSpec* tile = FindCaptchaRole(rule, "tile");
  ASSERT_TRUE(tile);
  EXPECT_EQ(tile->selector, ".tile");
  EXPECT_FALSE(tile->required);
  EXPECT_FALSE(tile->control);
  EXPECT_TRUE(tile->all);
  const CaptchaRoleSpec* status = FindCaptchaRole(rule, "status");
  ASSERT_TRUE(status);
  EXPECT_TRUE(status->required);
  EXPECT_TRUE(status->control);
  EXPECT_FALSE(status->all);
  const CaptchaRoleSpec* answer = FindCaptchaRole(rule, "answer");
  ASSERT_TRUE(answer);
  EXPECT_TRUE(answer->required);
  EXPECT_FALSE(answer->control);
  EXPECT_TRUE(CaptchaRuleHasContentRole(rule));
  EXPECT_FALSE(FindCaptchaRole(rule, "missing"));
  // A generic rule serializes its role map (kind and defaults explicit) and
  // its snapshot identity round-trips through the parser.
  const std::string canonical = CanonicalRuleJson(rule);
  EXPECT_NE(canonical.find(R"("type":"generic")"), std::string::npos);
  EXPECT_NE(canonical.find(R"("kind":"control")"), std::string::npos);
  EXPECT_EQ(canonical.find("\"binding\""), std::string::npos);
  CaptchaRule again;
  ASSERT_TRUE(ParseOneRuleJson(canonical, &again, &error)) << error;
  EXPECT_EQ(CanonicalRuleJson(again), canonical);
  EXPECT_EQ(CaptchaRuleHash(again), CaptchaRuleHash(rule));
}

TEST(CaptchaRulesRolesTest, LimitsAndKindsAreEnforced) {
  CaptchaRule rule;
  std::string error;
  auto rejected = [&](const std::string& rule_json) {
    return !ParseOneRuleJson(rule_json, &rule, &error);
  };
  // At least one content role.
  EXPECT_TRUE(rejected(R"({"id":"x","enabled":true,"match":{"page":{"hosts":["a.com"]}},
    "detect":{"root":"r"},"type":"generic","roles":{
      "a":{"selector":"a","kind":"control"}}})"));
  // At most 12 roles.
  std::string many;
  for (int i = 0; i < 13; ++i) {
    if (i) {
      many += ",";
    }
    many += "\"r" + base::NumberToString(i) + "\":{\"selector\":\".c" +
            base::NumberToString(i) + "\"}";
  }
  EXPECT_TRUE(rejected(base::StrCat(
      {std::string(R"({"id":"x","enabled":true,"match":{"page":{"hosts":["a.com"]}},)"),
       R"("detect":{"root":"r"},"type":"generic","roles":{)", many, "}}"})));
  // Role name syntax, selector bounds, kind vocabulary and unknown keys.
  EXPECT_TRUE(rejected(R"({"id":"x","enabled":true,"match":{"page":{"hosts":["a.com"]}},
    "detect":{"root":"r"},"type":"generic","roles":{
      "Bad": {"selector":".c"}}})"));
  EXPECT_TRUE(rejected(R"({"id":"x","enabled":true,"match":{"page":{"hosts":["a.com"]}},
    "detect":{"root":"r"},"type":"generic","roles":{
      "ok": {"selector":""}}})"));
  EXPECT_TRUE(rejected(base::StrCat(
      {std::string(R"({"id":"x","enabled":true,"match":{"page":{"hosts":["a.com"]}},)"
                   R"("detect":{"root":"r"},"type":"generic","roles":{)"
                   R"("ok": {"selector":")"),
       std::string(513, 'a'), "\"}}}"})));
  EXPECT_TRUE(rejected(R"({"id":"x","enabled":true,"match":{"page":{"hosts":["a.com"]}},
    "detect":{"root":"r"},"type":"generic","roles":{
      "ok": {"selector":".c","kind":"puzzle"}}})"));
  EXPECT_TRUE(rejected(R"({"id":"x","enabled":true,"match":{"page":{"hosts":["a.com"]}},
    "detect":{"root":"r"},"type":"generic","roles":{
      "ok": {"selector":".c","extra":true}}})"));
  // Roles and binding never mix (each type keeps its own wire form).
  EXPECT_TRUE(rejected(R"({"id":"x","enabled":true,"match":{"page":{"hosts":["a.com"]}},
    "detect":{"root":"r"},"type":"generic","roles":{"ok":{"selector":".c"}},
    "binding":{"background":"b","piece":"p","handle":"h","track":"t"}})"));
  EXPECT_TRUE(rejected(R"({"id":"x","enabled":true,"match":{"page":{"hosts":["a.com"]}},
    "detect":{"root":"r"},"type":"puzzle-slide","roles":{"ok":{"selector":".c"}},
    "binding":{"background":"b","piece":"p","handle":"h","track":"t"}})"));
  // An unknown type is refused.
  EXPECT_TRUE(rejected(R"({"id":"x","enabled":true,"match":{"page":{"hosts":["a.com"]}},
    "detect":{"root":"r"},"type":"widget","binding":{
      "background":"b","piece":"p","handle":"h","track":"t"}})"));
}

TEST(CaptchaRulesRolesTest, PuzzleSlideExpandsToTheLegacyRoles) {
  base::DictValue args =
      base::DictValue().Set("revision", 1).Set("rules", base::ListValue());
  args.FindList("rules")->Append(base::Value(ParseDict(kGoodRuleJson)));
  int revision = 0;
  std::vector<CaptchaRule> rules;
  std::vector<CaptchaRulesError> errors;
  ASSERT_TRUE(ParseCaptchaRules(args, &revision, &rules, &errors))
      << (errors.empty() ? "" : errors.front().error);
  ASSERT_EQ(rules.size(), 1u);
  const CaptchaRule& rule = rules[0];
  EXPECT_FALSE(rule.generic);
  ASSERT_EQ(rule.roles.size(), 4u);
  const char* kNames[] = {"background", "piece", "handle", "track"};
  for (size_t i = 0; i < 4; ++i) {
    EXPECT_EQ(rule.roles[i].name, kNames[i]);
    EXPECT_TRUE(rule.roles[i].required);
    EXPECT_FALSE(rule.roles[i].all);
    EXPECT_EQ(rule.roles[i].control, IsCaptchaControlRole(kNames[i]));
  }
  EXPECT_EQ(rule.roles[0].selector, ".bg");
  EXPECT_EQ(rule.roles[1].selector, ".piece");
  EXPECT_EQ(rule.roles[2].selector, ".hd");
  EXPECT_EQ(rule.roles[3].selector, ".tr");
  EXPECT_TRUE(CaptchaRuleHasContentRole(rule));
  // The alias keeps the pre-ITEM-3 wire shape (binding, no roles), so the
  // snapshot identity and an idempotent re-send of the same revision survive.
  const std::string canonical = CanonicalRuleJson(rule);
  EXPECT_EQ(canonical.find("\"roles\""), std::string::npos);
  EXPECT_NE(canonical.find("\"binding\""), std::string::npos);
  EXPECT_NE(canonical.find("\"type\":\"puzzle-slide\""), std::string::npos);
}

// --- Root sanity (ITEM 3) ------------------------------------------------------------

TEST(CaptchaRulesRootSanityTest, PageContainersAndOversizedRootsAreRefused) {
  // The page itself, in any spelling.
  EXPECT_FALSE(CaptchaRootSanityOk("html", 0, 0, 300, 200, 1280, 720));
  EXPECT_FALSE(CaptchaRootSanityOk(" BODY ", 0, 0, 300, 200, 1280, 720));
  EXPECT_FALSE(CaptchaRootSanityOk(":root", 0, 0, 300, 200, 1280, 720));
  // A real widget passes.
  EXPECT_TRUE(CaptchaRootSanityOk("div.pz", 10, 10, 340, 400, 1280, 720));
  // Over 900 px in either axis.
  EXPECT_FALSE(CaptchaRootSanityOk("div.pz", 0, 0, 901, 100, 2000, 2000));
  EXPECT_FALSE(CaptchaRootSanityOk("div.pz", 0, 0, 100, 901, 2000, 2000));
  // Over 60% of the viewport in either axis.
  EXPECT_FALSE(CaptchaRootSanityOk("div.pz", 0, 0, 800, 100, 1280, 720));
  EXPECT_FALSE(CaptchaRootSanityOk("div.pz", 0, 0, 100, 500, 1280, 720));
  EXPECT_TRUE(CaptchaRootSanityOk("div.pz", 0, 0, 700, 400, 1280, 720));
  // No layout and non-finite input: refused.
  EXPECT_FALSE(CaptchaRootSanityOk("div.pz", 0, 0, 0, 0, 1280, 720));
  EXPECT_FALSE(
      CaptchaRootSanityOk("div.pz", std::nan(""), 0, 10, 10, 1280, 720));
  // An unknown viewport skips only the percentage bounds.
  EXPECT_TRUE(CaptchaRootSanityOk("div.pz", 0, 0, 800, 700, 0, 0));
  EXPECT_FALSE(CaptchaRootSanityOk("div.pz", 0, 0, 901, 700, 0, 0));
}

// --- ruleHash (ITEM 3) ---------------------------------------------------------------
TEST(CaptchaRulesHashTest, IsStableSixteenLowercaseHex) {
  CaptchaRule rule;
  std::string error;
  ASSERT_TRUE(ParseOneRuleJson(kGenericRuleJson, &rule, &error)) << error;
  const std::string hash = CaptchaRuleHash(rule);
  EXPECT_EQ(hash.size(), 16u);
  for (char c : hash) {
    EXPECT_TRUE((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) << hash;
  }
  EXPECT_EQ(CaptchaRuleHash(rule), hash);  // deterministic
  // Any rule change moves the hash.
  CaptchaRule changed = rule;
  changed.roles.front().selector = ".tile2";
  EXPECT_NE(CaptchaRuleHash(changed), hash);
  changed = rule;
  changed.enabled = false;
  EXPECT_NE(CaptchaRuleHash(changed), hash);
}

TEST(CaptchaRulesHashTest, PuzzleSlideCanonicalIdentityIsPinned) {
  // The alias must keep the pre-ITEM-3 canonical JSON byte for byte, so an
  // existing snapshot (and its hash) survives the upgrade. Expected value is
  // sha256 of the canonical JSON, first 16 hex chars:
  // {"binding":{"background":"b","handle":"h","piece":"p","track":"t"},
  //  "detect":{"excludedSelectors":[],"requireVisible":true,
  //            "requiredSelectors":[],"root":"div.pz"},
  //  "enabled":true,"id":"hash-rule",
  //  "match":{"page":{"hosts":["a.com"]}},"type":"puzzle-slide"}
  CaptchaRule rule;
  std::string error;
  ASSERT_TRUE(
      ParseOneRuleJson(
          R"({"id":"hash-rule","enabled":true,)"
          R"("match":{"page":{"hosts":["a.com"]}},)"
          R"("detect":{"root":"div.pz"},"type":"puzzle-slide",)"
          R"("binding":{"background":"b","piece":"p","handle":"h",)"
          R"("track":"t"}})",
          &rule, &error))
      << error;
  EXPECT_EQ(CaptchaRuleHash(rule), "3d09f2f279440594");
}

// --- Gesture programs (ITEM 6) --------------------------------------------------------

namespace {

base::ListValue ProgramSteps(const char* json) {
  std::optional<base::Value> value =
      base::JSONReader::Read(json, base::JSON_PARSE_RFC);
  CHECK(value && value->is_list());
  return std::move(value->GetList());
}

}  // namespace

TEST(CaptchaRulesProgramTest, ParsesTheStepVocabulary) {
  std::vector<CaptchaProgramStep> steps;
  std::string error;
  ASSERT_TRUE(ParseCaptchaProgramSteps(
      ProgramSteps(R"([
        {"type":"press","x":10,"y":-4},
        {"type":"move","x":20,"y":0},
        {"type":"wait","ms":250},
        {"type":"click","x":0,"y":0,"clickCount":2},
        {"type":"read","selectors":[".tile",".status"]},
        {"type":"release","x":20,"y":0},
        {"type":"park"}
      ])"),
      &steps, &error))
      << error;
  ASSERT_EQ(steps.size(), 7u);
  EXPECT_EQ(steps[0].kind, CaptchaProgramStepKind::kPress);
  EXPECT_DOUBLE_EQ(steps[0].x, 10.0);
  EXPECT_DOUBLE_EQ(steps[0].y, -4.0);
  EXPECT_EQ(steps[2].kind, CaptchaProgramStepKind::kWait);
  EXPECT_EQ(steps[2].ms, 250);
  EXPECT_EQ(steps[3].click_count, 2);
  ASSERT_EQ(steps[4].selectors.size(), 2u);
  EXPECT_EQ(steps[4].selectors[1], ".status");
  // The parser only checks types/fields; well-formedness is a separate gate.
  EXPECT_TRUE(CaptchaProgramWellFormed(
      std::vector<CaptchaProgramStep>{steps[0], steps[5]},
      /*is_continue=*/false, &error))
      << error;
}

TEST(CaptchaRulesProgramTest, RejectsBadStepsAndCaps) {
  std::vector<CaptchaProgramStep> steps;
  std::string error;
  auto rejected = [&](const char* json) {
    return !ParseCaptchaProgramSteps(ProgramSteps(json), &steps, &error);
  };
  EXPECT_TRUE(rejected(R"([{"type":"fly","x":1,"y":1}])"));
  EXPECT_TRUE(rejected(R"([{"type":"move","x":1,"y":1,"z":2}])"));
  EXPECT_TRUE(rejected(R"([{"type":"move","x":1}])"));
  EXPECT_TRUE(rejected(R"([{"type":"move","x":1,"y":1e9}])"));
  EXPECT_TRUE(rejected(R"([{"type":"wait"}])"));
  EXPECT_TRUE(rejected(R"([{"type":"wait","ms":15001}])"));
  EXPECT_TRUE(rejected(R"([{"type":"click","x":0,"y":0,"clickCount":4}])"));
  EXPECT_TRUE(rejected(R"([{"type":"read","selectors":[]}])"));
  EXPECT_TRUE(rejected(R"([{"type":"read","selectors":[""]}])"));
  // The step cap counts every step (reads included): 301 entries are refused.
  std::string many = "[";
  for (int i = 0; i < 301; ++i) {
    many += i ? "," : "";
    many += R"({"type":"wait","ms":0})";
  }
  many += "]";
  EXPECT_TRUE(rejected(many.c_str()));
}

TEST(CaptchaRulesProgramTest, WellFormednessAndContinueRules) {
  std::vector<CaptchaProgramStep> program;
  std::string error;
  auto parse = [&](const char* json, bool is_continue) {
    if (!ParseCaptchaProgramSteps(ProgramSteps(json), &program, &error)) {
      return false;
    }
    return CaptchaProgramWellFormed(program, is_continue, &error);
  };
  EXPECT_TRUE(parse(R"([{"type":"press","x":0,"y":0},
                        {"type":"move","x":5,"y":0},
                        {"type":"release","x":5,"y":0}])", false))
      << error;
  EXPECT_TRUE(parse(R"([{"type":"press","x":0,"y":0},
                        {"type":"park"}])", false))
      << error;
  // No release: the button would stay down without a park.
  EXPECT_FALSE(parse(R"([{"type":"press","x":0,"y":0}])", false));
  // A park must be the last step and must follow a press.
  EXPECT_FALSE(parse(R"([{"type":"press","x":0,"y":0},
                         {"type":"park"},
                         {"type":"release","x":0,"y":0}])", false));
  EXPECT_FALSE(parse(R"([{"type":"move","x":0,"y":0},
                         {"type":"park"}])", false));
  // A continued program moves/releases only, and must end with the release.
  EXPECT_TRUE(parse(R"([{"type":"move","x":5,"y":0},
                        {"type":"release","x":5,"y":0}])", true))
      << error;
  EXPECT_FALSE(parse(R"([{"type":"press","x":0,"y":0},
                         {"type":"release","x":0,"y":0}])", true));
  EXPECT_FALSE(parse(R"([{"type":"click","x":0,"y":0},
                         {"type":"release","x":0,"y":0}])", true));
  EXPECT_FALSE(parse(R"([{"type":"move","x":5,"y":0}])", true));
}

TEST(CaptchaRulesProgramTest, ActiveAndParkedBudgets) {
  // Active stretch <= 15 s, parked <= 30 s (the executor/registry enforce the
  // wall clock; these are the shared constants the parser and tests agree on).
  EXPECT_EQ(kCaptchaActiveGestureLimit, base::Seconds(15));
  EXPECT_EQ(kCaptchaParkedGestureLimit, base::Seconds(30));
  std::vector<CaptchaProgramStep> steps;
  std::string error;
  ASSERT_TRUE(ParseCaptchaProgramSteps(
      ProgramSteps(R"([{"type":"wait","ms":8000},{"type":"wait","ms":7000}])"),
      &steps, &error));
  base::TimeDelta total;
  EXPECT_FALSE(CaptchaProgramWaitsFit(steps, &total));
  EXPECT_EQ(total, base::Seconds(15));
  ASSERT_TRUE(ParseCaptchaProgramSteps(
      ProgramSteps(R"([{"type":"wait","ms":7000},{"type":"wait","ms":7000}])"),
      &steps, &error));
  EXPECT_TRUE(CaptchaProgramWaitsFit(steps, nullptr));
}

TEST(CaptchaRulesProgramTest, PointsMustStayInsideTheRoot) {
  // root [100, 100] + 340x400, margin 16 px.
  EXPECT_TRUE(CaptchaProgramPointInsideRoot(116, 116, 100, 100, 340, 400));
  EXPECT_TRUE(CaptchaProgramPointInsideRoot(84, 84, 100, 100, 340, 400));
  EXPECT_TRUE(CaptchaProgramPointInsideRoot(456, 516, 100, 100, 340, 400));
  EXPECT_FALSE(CaptchaProgramPointInsideRoot(83.9, 300, 100, 100, 340, 400));
  EXPECT_FALSE(CaptchaProgramPointInsideRoot(300, 516.1, 100, 100, 340, 400));
  // A degenerate or non-finite root refuses every point.
  EXPECT_FALSE(CaptchaProgramPointInsideRoot(100, 100, 100, 100, 0, 400));
  EXPECT_FALSE(
      CaptchaProgramPointInsideRoot(std::nan(""), 100, 100, 100, 340, 400));
}

TEST(CaptchaRulesProgramTest, VerifyOverrideUsesTheRuleShape) {
  CaptchaMarkerRule success;
  CaptchaMarkerRule failure;
  std::string error;
  EXPECT_TRUE(ParseCaptchaVerifyOverride(
      ParseDict(R"({"success":{"text":"ok","url":"/done"},
                   "failure":{"selector":".no"}})"),
      &success, &failure, &error))
      << error;
  EXPECT_EQ(success.text, "ok");
  EXPECT_EQ(success.url, "/done");
  EXPECT_EQ(failure.selector, ".no");
  // An empty object yields no predicates; an empty marker is allowed too.
  EXPECT_TRUE(ParseCaptchaVerifyOverride(ParseDict("{}"), &success, &failure,
                                         &error));
  EXPECT_TRUE(success.empty());
  EXPECT_TRUE(ParseCaptchaVerifyOverride(
      ParseDict(R"({"success":{}})"), &success, &failure, &error));
  EXPECT_TRUE(success.empty());
  // Unknown keys and non-object markers are refused, like the rule parser.
  EXPECT_FALSE(ParseCaptchaVerifyOverride(
      ParseDict(R"({"predicates":[]})"), &success, &failure, &error));
  EXPECT_FALSE(ParseCaptchaVerifyOverride(
      ParseDict(R"({"success":"ok"})"), &success, &failure, &error));
}

// --- Widget discovery (discover-captcha-widget) ---------------------------------------

TEST(CaptchaRulesDiscoveryTest, StableSelectorOrder) {
  // A unique id wins.
  CaptchaSelectorParts by_id;
  by_id.tag = "div";
  by_id.id = "captcha-verify-container-main-page";
  by_id.id_unique = true;
  by_id.classes = {"cap-absolute", "cap-verify"};
  by_id.unique_class = "cap-verify";
  by_id.nth_of_type = 3;
  EXPECT_EQ(CaptchaStableSelector(by_id),
            "#captcha-verify-container-main-page");
  // Then tag.<first unique class>.
  CaptchaSelectorParts by_class;
  by_class.tag = "IMG";
  by_class.classes = {"cap-absolute", "cap-bg"};
  by_class.unique_class = "cap-bg";
  EXPECT_EQ(CaptchaStableSelector(by_class), "img.cap-bg");
  // Then tag.<first class>:nth-of-type(n) (no unique class).
  CaptchaSelectorParts by_nth;
  by_nth.tag = "div";
  by_nth.classes = {"tile"};
  by_nth.nth_of_type = 4;
  EXPECT_EQ(CaptchaStableSelector(by_nth), "div.tile:nth-of-type(4)");
  // Then tag:nth-of-type(n) when there is no class at all.
  CaptchaSelectorParts by_tag;
  by_tag.tag = "button";
  by_tag.nth_of_type = 2;
  EXPECT_EQ(CaptchaStableSelector(by_tag), "button:nth-of-type(2)");
  // A non-unique id is not used.
  CaptchaSelectorParts non_unique_id = by_id;
  non_unique_id.id_unique = false;
  EXPECT_EQ(CaptchaStableSelector(non_unique_id), "div.cap-verify");
}

TEST(CaptchaRulesDiscoveryTest, SelectorIdentifiersAreEscaped) {
  EXPECT_EQ(CaptchaCssEscapeIdent("cap-verify_2"), "cap-verify_2");
  EXPECT_EQ(CaptchaCssEscapeIdent("123"), "\\31 23");
  EXPECT_EQ(CaptchaCssEscapeIdent("a:b"), "a\\3a b");
  EXPECT_EQ(CaptchaCssEscapeIdent("a.b"), "a\\2e b");
  EXPECT_EQ(CaptchaCssEscapeIdent(""), "");
}

TEST(CaptchaRulesDiscoveryTest, RoleGuess) {
  // A Shopee-like widget: 340x400 container at (100, 100).
  CaptchaDiscoveryBox container;
  container.x = 100;
  container.y = 100;
  container.width = 340;
  container.height = 400;
  std::vector<CaptchaRoleCandidate> elements;
  // background: big image at the top.
  CaptchaRoleCandidate background;
  background.kind = CaptchaDiscoveryKind::kImage;
  background.box = {110, 120, 300, 200};
  elements.push_back(background);
  // piece: overlapping image.
  CaptchaRoleCandidate piece;
  piece.kind = CaptchaDiscoveryKind::kImage;
  piece.box = {140, 150, 60, 60};
  elements.push_back(piece);
  // track: wide parent of the handle.
  CaptchaRoleCandidate track;
  track.kind = CaptchaDiscoveryKind::kElement;
  track.box = {110, 440, 300, 20};
  elements.push_back(track);
  // handle: pointer element in the lower third, parent = the track.
  CaptchaRoleCandidate handle;
  handle.kind = CaptchaDiscoveryKind::kElement;
  handle.box = {110, 440, 40, 20};
  handle.cursor = "grab";
  handle.parent_index = 2;
  elements.push_back(handle);
  // unrelated element.
  elements.push_back(CaptchaRoleCandidate());
  const std::vector<std::string> roles =
      CaptchaGuessRoles(container, elements);
  ASSERT_EQ(roles.size(), 5u);
  EXPECT_EQ(roles[0], "background");
  EXPECT_EQ(roles[1], "piece");
  EXPECT_EQ(roles[2], "track");
  EXPECT_EQ(roles[3], "handle");
  EXPECT_EQ(roles[4], "other");
}

TEST(CaptchaRulesDiscoveryTest, RoleGuessGuards) {
  CaptchaDiscoveryBox container;
  container.x = 0;
  container.y = 0;
  container.width = 300;
  container.height = 300;
  // A pointer element in the TOP third is not a handle.
  std::vector<CaptchaRoleCandidate> top;
  CaptchaRoleCandidate pointer;
  pointer.box = {10, 10, 40, 20};
  pointer.cursor = "pointer";
  top.push_back(pointer);
  EXPECT_EQ(CaptchaGuessRoles(container, top)[0], "other");
  // A handle whose parent is not wide enough is not a track.
  std::vector<CaptchaRoleCandidate> narrow;
  CaptchaRoleCandidate parent;
  parent.box = {0, 200, 150, 40};
  narrow.push_back(parent);
  CaptchaRoleCandidate handle;
  handle.box = {0, 200, 40, 20};
  handle.cursor = "grab";
  handle.parent_index = 0;
  narrow.push_back(handle);
  const std::vector<std::string> narrow_roles =
      CaptchaGuessRoles(container, narrow);
  EXPECT_EQ(narrow_roles[0], "other");
  EXPECT_EQ(narrow_roles[1], "handle");
  // A small image is not a background, and a non-overlapping image is not a
  // piece.
  std::vector<CaptchaRoleCandidate> small;
  CaptchaRoleCandidate tiny;
  tiny.kind = CaptchaDiscoveryKind::kCanvas;
  tiny.box = {10, 10, 40, 40};
  small.push_back(tiny);
  CaptchaRoleCandidate big;
  big.kind = CaptchaDiscoveryKind::kImage;
  big.box = {10, 10, 80, 80};
  small.push_back(big);
  CaptchaRoleCandidate apart;
  apart.kind = CaptchaDiscoveryKind::kImage;
  apart.box = {200, 10, 80, 80};
  small.push_back(apart);
  const std::vector<std::string> small_roles =
      CaptchaGuessRoles(container, small);
  EXPECT_EQ(small_roles[0], "other");       // too small to be a background
  EXPECT_EQ(small_roles[1], "background");  // the first big enough image
  EXPECT_EQ(small_roles[2], "other");       // does not overlap the background
  // No elements: no roles.
  EXPECT_TRUE(CaptchaGuessRoles(container, {}).empty());
}

TEST(CaptchaRulesProgramTest, KeyTypeAndRotateSteps) {
  std::vector<CaptchaProgramStep> steps;
  std::string error;
  ASSERT_TRUE(ParseCaptchaProgramSteps(
      ProgramSteps(R"([
        {"type":"key","key":"Enter"},
        {"type":"type","text":"abc 123"},
        {"type":"rotate","cx":10,"cy":-5,"radius":40,"fromDeg":0,"toDeg":90,"ms":800}
      ])"),
      &steps, &error))
      << error;
  ASSERT_EQ(steps.size(), 3u);
  EXPECT_EQ(steps[0].kind, CaptchaProgramStepKind::kKey);
  EXPECT_EQ(steps[0].key, "Enter");
  EXPECT_EQ(steps[1].kind, CaptchaProgramStepKind::kType);
  EXPECT_EQ(steps[1].text, "abc 123");
  EXPECT_EQ(steps[2].kind, CaptchaProgramStepKind::kRotate);
  EXPECT_DOUBLE_EQ(steps[2].radius, 40.0);
  EXPECT_EQ(steps[2].ms, 800);
  // key/type never touch the button; a rotate is a self-contained press+release
  // pair, so this program is well formed.
  EXPECT_TRUE(CaptchaProgramWellFormed(steps, /*is_continue=*/false, &error))
      << error;
  // A rotate inside a held press is refused (it would press twice).
  std::vector<CaptchaProgramStep> held;
  ASSERT_TRUE(ParseCaptchaProgramSteps(
      ProgramSteps(R"([
        {"type":"press","x":0,"y":0},
        {"type":"rotate","cx":0,"cy":0,"radius":10,"fromDeg":0,"toDeg":45,"ms":100},
        {"type":"release","x":0,"y":0}
      ])"),
      &held, &error))
      << error;
  EXPECT_FALSE(CaptchaProgramWellFormed(held, /*is_continue=*/false, &error));
  // A continued (parked) run may type and press keys, but not rotate.
  std::vector<CaptchaProgramStep> continued;
  ASSERT_TRUE(ParseCaptchaProgramSteps(
      ProgramSteps(R"([
        {"type":"type","text":"abc"},
        {"type":"key","key":"Enter"},
        {"type":"release","x":5,"y":0}
      ])"),
      &continued, &error))
      << error;
  EXPECT_TRUE(CaptchaProgramWellFormed(continued, /*is_continue=*/true, &error))
      << error;
  std::vector<CaptchaProgramStep> continue_rotate;
  ASSERT_TRUE(ParseCaptchaProgramSteps(
      ProgramSteps(R"([
        {"type":"rotate","cx":0,"cy":0,"radius":10,"fromDeg":0,"toDeg":45,"ms":100},
        {"type":"release","x":0,"y":0}
      ])"),
      &continue_rotate, &error))
      << error;
  EXPECT_FALSE(
      CaptchaProgramWellFormed(continue_rotate, /*is_continue=*/true, &error));
  // Refusals: key whitelist, type bounds, rotate fields and per-type keys.
  auto rejected = [&](const char* json) {
    return !ParseCaptchaProgramSteps(ProgramSteps(json), &steps, &error);
  };
  EXPECT_TRUE(rejected(R"([{"type":"key","key":"F1"}])"));
  EXPECT_TRUE(rejected(R"([{"type":"key"}])"));
  EXPECT_TRUE(rejected(R"([{"type":"type","text":""}])"));
  EXPECT_TRUE(rejected(R"([{"type":"type","text":"a\nb"}])"));
  EXPECT_TRUE(rejected(R"([{"type":"type","text":"x","x":1,"y":1}])"));
  EXPECT_TRUE(rejected(
      R"([{"type":"rotate","cx":0,"cy":0,"radius":0,"fromDeg":0,"toDeg":90,"ms":10}])"));
  EXPECT_TRUE(rejected(
      R"([{"type":"rotate","cx":0,"cy":0,"radius":10,"fromDeg":0,"toDeg":90}])"));
  EXPECT_TRUE(rejected(
      R"([{"type":"rotate","cx":0,"cy":0,"radius":10,"fromDeg":0,"toDeg":90,"ms":0}])"));
  EXPECT_TRUE(rejected(
      R"([{"type":"rotate","cx":0,"cy":0,"radius":10,"fromDeg":0,"toDeg":90,"ms":10,"x":5}])"));
  // Rotate ms counts against the 15 s active budget.
  std::vector<CaptchaProgramStep> waits;
  ASSERT_TRUE(ParseCaptchaProgramSteps(
      ProgramSteps(R"([
        {"type":"rotate","cx":0,"cy":0,"radius":10,"fromDeg":0,"toDeg":90,"ms":15000},
        {"type":"wait","ms":1}
      ])"),
      &waits, &error))
      << error;
  EXPECT_FALSE(CaptchaProgramWaitsFit(waits, nullptr));
}

// --- Text / token / key / arc (typing, fill and rotate answers) ---------------------

TEST(CaptchaRulesTextTest, TypedTextIsPrintableAscii) {
  EXPECT_TRUE(IsValidCaptchaTypedText("abc123"));
  EXPECT_TRUE(IsValidCaptchaTypedText("a b!@#$%^&*()"));
  EXPECT_TRUE(IsValidCaptchaTypedText(std::string(512, 'x')));
  EXPECT_FALSE(IsValidCaptchaTypedText(""));
  EXPECT_FALSE(IsValidCaptchaTypedText(std::string(513, 'x')));
  EXPECT_FALSE(IsValidCaptchaTypedText("a\nb"));
  EXPECT_FALSE(IsValidCaptchaTypedText("a\tb"));
  EXPECT_FALSE(IsValidCaptchaTypedText(std::string("a\0b", 3)));
  EXPECT_FALSE(IsValidCaptchaTypedText("\x7f"));
  EXPECT_FALSE(IsValidCaptchaTypedText("caf\xc3\xa9"));  // non-ASCII
}

TEST(CaptchaRulesTextTest, ProgramKeyWhitelist) {
  EXPECT_TRUE(IsValidCaptchaProgramKey("Enter"));
  EXPECT_TRUE(IsValidCaptchaProgramKey("Tab"));
  EXPECT_TRUE(IsValidCaptchaProgramKey("Escape"));
  EXPECT_TRUE(IsValidCaptchaProgramKey("Backspace"));
  EXPECT_TRUE(IsValidCaptchaProgramKey("Space"));
  EXPECT_FALSE(IsValidCaptchaProgramKey("enter"));
  EXPECT_FALSE(IsValidCaptchaProgramKey("F1"));
  EXPECT_FALSE(IsValidCaptchaProgramKey(""));
  EXPECT_FALSE(IsValidCaptchaProgramKey("Enter "));
}

TEST(CaptchaRulesTextTest, TokenBounds) {
  EXPECT_TRUE(IsValidCaptchaToken(std::string(8, 'a')));
  EXPECT_TRUE(IsValidCaptchaToken(std::string(8192, 'a')));
  EXPECT_FALSE(IsValidCaptchaToken(std::string(7, 'a')));
  EXPECT_FALSE(IsValidCaptchaToken(std::string(8193, 'a')));
  EXPECT_FALSE(IsValidCaptchaToken(std::string("abcd\0efgh", 8)));
  // Tokens are opaque: any non-NUL bytes are allowed (base64-ish payloads).
  EXPECT_TRUE(IsValidCaptchaToken("eyJhbGciOiJIUzI1NiJ9.abc-_="));
}

TEST(CaptchaRulesArcTest, RadiusAndAnglesGiveTheArcPoints) {
  const std::vector<CaptchaArcPoint> arc =
      CaptchaArcPoints(0, 0, 100, 0, 90, 4);
  ASSERT_EQ(arc.size(), 5u);
  EXPECT_NEAR(arc.front().x, 100.0, 1e-9);
  EXPECT_NEAR(arc.front().y, 0.0, 1e-9);
  EXPECT_NEAR(arc.back().x, 0.0, 1e-6);
  EXPECT_NEAR(arc.back().y, 100.0, 1e-9);
  for (const CaptchaArcPoint& point : arc) {
    EXPECT_NEAR(std::sqrt(point.x * point.x + point.y * point.y), 100.0, 1e-6);
  }
  // Clockwise on screen (y down): a negative angle goes up.
  const std::vector<CaptchaArcPoint> up = CaptchaArcPoints(0, 0, 10, 0, -90, 2);
  ASSERT_EQ(up.size(), 3u);
  EXPECT_NEAR(up.back().y, -10.0, 1e-6);
  // Degenerate input: no points; the step count is clamped, never zero.
  EXPECT_TRUE(CaptchaArcPoints(0, 0, 0, 0, 90, 16).empty());
  EXPECT_TRUE(CaptchaArcPoints(std::nan(""), 0, 10, 0, 90, 16).empty());
  EXPECT_EQ(CaptchaArcPoints(0, 0, 10, 0, 90, 0).size(), 2u);
  EXPECT_EQ(CaptchaArcPoints(0, 0, 10, 0, 90, 1000).size(), 65u);
}

TEST(CaptchaRulesArcTest, PointsStayInsideTheRoot) {
  // Anchor at the root centre; a 40 px arc around it stays inside root + 16.
  const double root_x = 400;
  const double root_y = 300;
  const double root_w = 200;
  const double root_h = 100;
  const double anchor_x = root_x + root_w / 2;
  const double anchor_y = root_y + root_h / 2;
  for (const CaptchaArcPoint& point :
       CaptchaArcPoints(0, 0, 40, 0, 360, 16)) {
    EXPECT_TRUE(CaptchaProgramPointInsideRoot(anchor_x + point.x,
                                              anchor_y + point.y, root_x,
                                              root_y, root_w, root_h));
  }
  // A radius that leaves the root + 16 px margin trips the same check.
  bool any_outside = false;
  for (const CaptchaArcPoint& point :
       CaptchaArcPoints(0, 0, 200, 0, 360, 16)) {
    if (!CaptchaProgramPointInsideRoot(anchor_x + point.x, anchor_y + point.y,
                                       root_x, root_y, root_w, root_h)) {
      any_outside = true;
    }
  }
  EXPECT_TRUE(any_outside);
}

TEST(CaptchaRulesRateTest, SlidingWindowCapsAndRecovers) {
  std::deque<base::TimeTicks> calls;
  const base::TimeTicks t0 = base::TimeTicks() + base::Seconds(1000);
  // Three calls per second: the fourth in the same instant is refused and is
  // NOT recorded (a refused call must not eat someone else's slot).
  EXPECT_TRUE(CaptchaRateAllow(&calls, t0, base::Seconds(1), 3));
  EXPECT_TRUE(CaptchaRateAllow(&calls, t0, base::Seconds(1), 3));
  EXPECT_TRUE(CaptchaRateAllow(&calls, t0, base::Seconds(1), 3));
  EXPECT_FALSE(CaptchaRateAllow(&calls, t0, base::Seconds(1), 3));
  // Just before the window slides: still full.
  EXPECT_FALSE(CaptchaRateAllow(&calls, t0 + base::Milliseconds(999),
                                base::Seconds(1), 3));
  // One second after the first three: they have left the window.
  EXPECT_TRUE(
      CaptchaRateAllow(&calls, t0 + base::Seconds(1), base::Seconds(1), 3));
  EXPECT_TRUE(
      CaptchaRateAllow(&calls, t0 + base::Seconds(1), base::Seconds(1), 3));
  EXPECT_TRUE(
      CaptchaRateAllow(&calls, t0 + base::Seconds(1), base::Seconds(1), 3));
  EXPECT_FALSE(
      CaptchaRateAllow(&calls, t0 + base::Seconds(1), base::Seconds(1), 3));
  // Degenerate inputs: refused, no recording.
  EXPECT_FALSE(CaptchaRateAllow(nullptr, t0, base::Seconds(1), 3));
  EXPECT_FALSE(CaptchaRateAllow(&calls, t0, base::Seconds(1), 0));
  EXPECT_FALSE(CaptchaRateAllow(&calls, t0, base::TimeDelta(), 3));
}

}  // namespace
}  // namespace shuttle
