// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_SHUTTLE_CAPTCHA_RULES_H_
#define CHROME_BROWSER_SHUTTLE_CAPTCHA_RULES_H_

#include <cstddef>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/time/time.h"
#include "base/values.h"

namespace shuttle {

// The CAPTCHA rule snapshot of the native-detection contract
// (captcha-contract.md section 1): the strict parser, the host/path matching,
// the puzzle-slide plan maths and the JSON string-literal escaping that keeps
// rule selectors data (never code) when they reach the page. Pure data: no
// Profile, no content, no collector. Unit tested alone
// (captcha_rules_unittest.cc).

// Contract limits.
inline constexpr size_t kMaxCaptchaRules = 32;
inline constexpr size_t kMaxCaptchaRulesJsonBytes = 64 * 1024;
inline constexpr size_t kMaxCaptchaRuleIdLen = 63;    // [a-z0-9][a-z0-9-]{0,62}
inline constexpr size_t kMaxCaptchaRuleNameLen = 80;
inline constexpr size_t kMaxCaptchaSelectorLen = 200;
inline constexpr size_t kMaxCaptchaHosts = 8;
inline constexpr size_t kMaxCaptchaPathPrefixes = 8;
inline constexpr size_t kMaxCaptchaSelectors = 8;
inline constexpr size_t kMaxCaptchaTextLen = 200;

// Is this binding role a control affordance rather than puzzle content? The
// puzzle-slide contract's `handle` (the knob) and `track` (the rail it slides
// on) animate on their own: measured live on Shopee, both repaint about every
// 1.3 s while the background and piece stay byte-stable. A freshness recheck
// therefore still validates their selector, presence, visibility and geometry
// (a > 1 CSS px move is stale), but never compares their encoded bytes.
// Superseded by the declared kind on each role (CaptchaRoleSpec::control); a
// rule's kind is authoritative, this name mapping is only the puzzle-slide
// alias expansion.
bool IsCaptchaControlRole(std::string_view role);

// One role of a rule (ITEM 3 wire: roles.<name>{selector, required?, kind?,
// all?}). `control` is kind "control": geometry-only for freshness, excluded
// from the state digest. `all` means the selector is a group: every match must
// be present/visible and the role's box is the union of the matches.
struct CaptchaRoleSpec {
  CaptchaRoleSpec();
  CaptchaRoleSpec(const CaptchaRoleSpec&);
  CaptchaRoleSpec& operator=(const CaptchaRoleSpec&);
  CaptchaRoleSpec(CaptchaRoleSpec&&);
  CaptchaRoleSpec& operator=(CaptchaRoleSpec&&);
  ~CaptchaRoleSpec();
  std::string name;
  std::string selector;
  bool required = false;
  bool control = false;
  bool all = false;
};

inline constexpr size_t kMaxCaptchaRoles = 12;
inline constexpr size_t kMaxCaptchaRoleNameLen = 32;  // [a-z][a-z0-9_-]{0,31}
inline constexpr size_t kMaxCaptchaRoleSelectorLen = 512;

// One page/frame URL selector: hosts (exact or "*." suffix) and optional
// path prefixes. At least one host (contract: hosts is 1..8).
struct CaptchaUrlMatch {
  CaptchaUrlMatch();
  CaptchaUrlMatch(const CaptchaUrlMatch&);
  CaptchaUrlMatch& operator=(const CaptchaUrlMatch&);
  CaptchaUrlMatch(CaptchaUrlMatch&&);
  CaptchaUrlMatch& operator=(CaptchaUrlMatch&&);
  ~CaptchaUrlMatch();

  std::vector<std::string> hosts;
  std::vector<std::string> path_prefixes;
};

// The in-frame readiness check (contract `detect`).
struct CaptchaDetectSpec {
  CaptchaDetectSpec();
  CaptchaDetectSpec(const CaptchaDetectSpec&);
  CaptchaDetectSpec& operator=(const CaptchaDetectSpec&);
  CaptchaDetectSpec(CaptchaDetectSpec&&);
  CaptchaDetectSpec& operator=(CaptchaDetectSpec&&);
  ~CaptchaDetectSpec();

  std::string root;
  std::vector<std::string> required_selectors;
  std::vector<std::string> excluded_selectors;
  bool require_visible = true;
};

// The widget bindings. Field-for-field the same aggregate as
// `CaptchaBindingSpec` in captcha_collector.h; the type is duplicated here on
// purpose so this header keeps no dependency on the collector (and the rules
// unit tests link without content). captcha_registry.cc converts field by
// field.
struct CaptchaBinding {
  CaptchaBinding();
  CaptchaBinding(const CaptchaBinding&);
  CaptchaBinding& operator=(const CaptchaBinding&);
  CaptchaBinding(CaptchaBinding&&);
  CaptchaBinding& operator=(CaptchaBinding&&);
  ~CaptchaBinding();

  std::string root;
  std::string background;
  std::string piece;
  std::string handle;
  std::string track;
  std::string instruction;
};

// A success/failure marker (contract `success` / `failure`). All fields
// optional; the `url` field exists for success only.
struct CaptchaMarkerRule {
  CaptchaMarkerRule();
  CaptchaMarkerRule(const CaptchaMarkerRule&);
  CaptchaMarkerRule& operator=(const CaptchaMarkerRule&);
  CaptchaMarkerRule(CaptchaMarkerRule&&);
  CaptchaMarkerRule& operator=(CaptchaMarkerRule&&);
  ~CaptchaMarkerRule();

  std::string text;
  std::string selector;
  std::string url;
  bool empty() const {
    return text.empty() && selector.empty() && url.empty();
  }
};

// One validated rule. Everything a later stage needs is copied into it: the
// snapshot is immutable once applied.
struct CaptchaRule {
  CaptchaRule();
  CaptchaRule(const CaptchaRule&);
  CaptchaRule& operator=(const CaptchaRule&);
  CaptchaRule(CaptchaRule&&);
  CaptchaRule& operator=(CaptchaRule&&);
  ~CaptchaRule();

  std::string id;
  std::string name;
  bool enabled = true;
  // type: false = "puzzle-slide" (the default and the only type before ITEM 3),
  // true = "generic". Both carry `roles`: puzzle-slide expands its binding to
  // background/piece (content) and handle/track (control), every one required,
  // so no downstream path special-cases the type.
  bool generic = false;
  std::vector<CaptchaRoleSpec> roles;
  bool has_page = false;
  CaptchaUrlMatch page;
  bool has_frame = false;
  CaptchaUrlMatch frame;
  // frame.scope: true = "main", false = "iframe".
  bool frame_scope_main = true;
  CaptchaDetectSpec detect;
  CaptchaBinding binding;
  bool has_success = false;
  CaptchaMarkerRule success;
  bool has_failure = false;
  CaptchaMarkerRule failure;
  // travelMode: false = "ratio" (default), true = "direct".
  bool travel_direct = false;
};

// Whether `pattern` matches `host` (both already lowercase; the pattern is an
// exact host or a "*." suffix of one label or more).
bool CaptchaHostMatches(std::string_view pattern, std::string_view host);

// A role name of the generic wire format: ^[a-z][a-z0-9_-]{0,31}$.
bool IsValidCaptchaRoleName(std::string_view name);

// The role of `rule` named `name`, or null.
const CaptchaRoleSpec* FindCaptchaRole(const CaptchaRule& rule,
                                       std::string_view name);

// Whether `rule` has at least one content role (the wire's minimum).
bool CaptchaRuleHasContentRole(const CaptchaRule& rule);

// Root sanity (ITEM 3): a detected widget root must be a real container, not
// the page. False (refuse, no input) when the selector is html/body/:root
// (case-insensitive) or the root's rect exceeds 900x900 CSS px, or 60% of the
// viewport in either axis. A non-positive viewport skips the percentage checks
// (the 900 px bound still applies).
bool CaptchaRootSanityOk(std::string_view root_selector,
                         double x,
                         double y,
                         double width,
                         double height,
                         double viewport_width,
                         double viewport_height);
inline constexpr double kMaxCaptchaRootPx = 900.0;
inline constexpr double kMaxCaptchaRootViewportFraction = 0.6;

// sha256 of CanonicalRuleJson(rule), lowercase hex, first 16 chars: the
// challenge's rule identity for events and outcomes.
std::string CaptchaRuleHash(const CaptchaRule& rule);

// A sliding-window call limiter (ITEM 4/5): true when fewer than `max` calls
// were recorded in the last `window`; a permitted call is recorded, a refused
// one is not. Pure (base only), so the read/capture caps are unit tested.
bool CaptchaRateAllow(std::deque<base::TimeTicks>* calls,
                      base::TimeTicks now,
                      base::TimeDelta window,
                      size_t max);

// --- Trusted-input programs (ITEM 6) ---------------------------------------
//
// One gesture step (wire: {type, x?, y?, ms?, clickCount?, selectors?}).
// Coordinates are relative to the anchor element's rect centre, CSS px.
enum class CaptchaProgramStepKind {
  kPress,
  kMove,
  kRelease,
  kWait,
  kClick,
  kRead,
  kPark,
  kKey,
  kType,
  kRotate
};

struct CaptchaProgramStep {
  CaptchaProgramStep();
  CaptchaProgramStep(const CaptchaProgramStep&);
  CaptchaProgramStep& operator=(const CaptchaProgramStep&);
  CaptchaProgramStep(CaptchaProgramStep&&);
  CaptchaProgramStep& operator=(CaptchaProgramStep&&);
  ~CaptchaProgramStep();
  CaptchaProgramStepKind kind = CaptchaProgramStepKind::kPress;
  double x = 0;
  double y = 0;
  int ms = 0;
  int click_count = 1;
  std::vector<std::string> selectors;
  // kKey: the whitelisted key name. kType: the printable text. kRotate: the
  // anchor-relative rotation centre (cx, cy), radius, angles and duration.
  std::string key;
  std::string text;
  double cx = 0;
  double cy = 0;
  double radius = 0;
  double from_deg = 0;
  double to_deg = 0;
};

// Bounds (ITEM 6): at most 300 steps counting reads, a point margin of 16 px
// around the challenge root, 15 s per active stretch (button down and the
// program running) and 30 s parked.
inline constexpr size_t kMaxCaptchaProgramSteps = 300;
inline constexpr double kCaptchaGestureMarginPx = 16.0;
inline constexpr base::TimeDelta kCaptchaActiveGestureLimit = base::Seconds(15);
inline constexpr base::TimeDelta kCaptchaParkedGestureLimit = base::Seconds(30);

// Strict parse of the `steps` array: 1..300 entries, unknown keys and
// per-type field rules enforced, coordinates finite within 16384, `wait.ms` in
// 0..15000, `click.clickCount` in 1..3, `read.selectors` 1..8 data selectors
// (see kMaxCaptchaActionSelectorLen). On false `error` says which step.
bool ParseCaptchaProgramSteps(const base::ListValue& steps,
                              std::vector<CaptchaProgramStep>* out,
                              std::string* error);

// Structural rules of a program: a park only while pressed; a press must be
// released or parked; the final step is a release or a park (a program that
// ends with the button down without a park is refused). "continue" programs
// (resumed after a park) must end with a release, never a park.
bool CaptchaProgramWellFormed(const std::vector<CaptchaProgramStep>& steps,
                              bool is_continue,
                              std::string* error);

// The declared waits of one active stretch must fit kCaptchaActiveGestureLimit
// (the executor adds its own step delays). A park ends the stretch; the sum is
// reported in `total`.
bool CaptchaProgramWaitsFit(const std::vector<CaptchaProgramStep>& steps,
                            base::TimeDelta* total);

// A gesture point (root rect, CSS px, expanded by kCaptchaGestureMarginPx): a
// point outside is refused, never clamped.
bool CaptchaProgramPointInsideRoot(double point_x,
                                   double point_y,
                                   double root_x,
                                   double root_y,
                                   double root_width,
                                   double root_height);

// The gesture tools' `verify` object, the SAME shape the rule takes:
// {"success":{text?,selector?,url?}, "failure":{text?,selector?,url?}}. The
// aliases are exactly ToVerifySpec's (selector -> appear, text -> textAppears,
// url -> urlContains); no predicate array exists on the wire. An empty object
// is allowed (it yields no predicates).
bool ParseCaptchaVerifyOverride(const base::DictValue& verify,
                                CaptchaMarkerRule* success,
                                CaptchaMarkerRule* failure,
                                std::string* error);

// --- Widget discovery (discover-captcha-widget) ----------------------------
//
// A stable selector for one element, from page-provided parts (data only).
// Order: a unique `#id`, then `tag.<first unique class>`, then
// `tag.<first class>:nth-of-type(n)`, then `tag:nth-of-type(n)`. Identifiers
// are CSS-escaped with CaptchaCssEscapeIdent. An empty tag with no class
// answers "".
struct CaptchaSelectorParts {
  std::string tag;                   // lowercase; empty when unknown
  std::string id;
  bool id_unique = false;
  std::vector<std::string> classes;  // authored order
  std::string unique_class;  // first class whose `tag.class` is unique
  int nth_of_type = 1;
};
std::string CaptchaStableSelector(const CaptchaSelectorParts& parts);

// CSSOM identifier escaping: [A-Za-z0-9_-] and non-ASCII pass through, a
// leading digit and every other byte become `\` + lowercase hex + space.
std::string CaptchaCssEscapeIdent(std::string_view value);

// The role guesser: one role per element, in order. "background" is the first
// image/canvas bigger than 60 px near the container centre or top; "piece" the
// next image/canvas overlapping the background; "handle" an element with a
// grab/grabbing/pointer cursor, >= 20 px tall, in the lower third; "track" the
// handle's parent when wider than 200 px; everything else "other".
enum class CaptchaDiscoveryKind { kImage, kCanvas, kElement };
// A viewport box (CSS px) for the heuristics: field-for-field the collector's
// CaptchaBox, duplicated here so this header stays content-free and the guesser
// is unit tested alone.
struct CaptchaDiscoveryBox {
  double x = 0;
  double y = 0;
  double width = 0;
  double height = 0;
};
struct CaptchaRoleCandidate {
  CaptchaDiscoveryKind kind = CaptchaDiscoveryKind::kElement;
  CaptchaDiscoveryBox box;  // viewport CSS px
  std::string cursor;       // computed cursor when not auto, else ""
  int parent_index = -1;    // index of the parent in the same list
};
std::vector<std::string> CaptchaGuessRoles(
    const CaptchaDiscoveryBox& container,
    const std::vector<CaptchaRoleCandidate>& elements);

// --- Text, keys, tokens and arcs (typing/fill/rotate answers) --------------
//
// type-captcha-text: 1..512 printable ASCII characters (0x20..0x7E); every
// other byte (control characters, NUL, non-ASCII) is refused as bad text.
inline constexpr size_t kMaxCaptchaTextInputLen = 512;
bool IsValidCaptchaTypedText(std::string_view text);

// fill-captcha-token: 8..8192 characters, no NUL (solver tokens are opaque
// ASCII/base64-ish payloads; only the length and NUL are bounded because the
// token is the answer).
inline constexpr size_t kMinCaptchaTokenLen = 8;
inline constexpr size_t kMaxCaptchaTokenLen = 8192;
bool IsValidCaptchaToken(std::string_view token);

// The program `key` step whitelist: Enter, Tab, Escape, Backspace, Space. No
// modifiers exist on the wire.
bool IsValidCaptchaProgramKey(std::string_view key);

// One point of a rotate step's arc, relative to the anchor (like every other
// step coordinate). The rotation centre (cx, cy) is anchor-relative too.
struct CaptchaArcPoint {
  double x = 0;
  double y = 0;
};
// `steps + 1` points from from_deg to to_deg (degrees, clockwise on screen:
// the y axis points down), at cx + radius*cos(a), cy + radius*sin(a). Empty on
// non-finite input or radius <= 0; steps are clamped to 1..64.
std::vector<CaptchaArcPoint> CaptchaArcPoints(double cx,
                                              double cy,
                                              double radius,
                                              double from_deg,
                                              double to_deg,
                                              int steps);

// Whether any host of `match` hits `host` and (when path_prefixes is non-
// empty) `path` starts with one of its prefixes. Empty path_prefixes = any
// path.
bool CaptchaUrlMatchHits(const CaptchaUrlMatch& match,
                         std::string_view host,
                         std::string_view path);

// Whether `rule` asks the detector to look inside one frame:
//  - page.match (when present) must hit the page's main-frame URL;
//  - a rule with page only checks the main frame;
//  - frame.match checks frames of its scope against its hosts/paths;
//  - with both, both must match (frame.scope picks the frame).
// `frame_host`/`frame_path` name the frame under consideration;
// `page_host`/`page_path` the tab's main-frame URL.
bool CaptchaRuleAppliesToFrame(const CaptchaRule& rule,
                               bool is_main_frame,
                               std::string_view frame_host,
                               std::string_view frame_path,
                               std::string_view page_host,
                               std::string_view page_path);

// One invalid entry of a rejected snapshot (contract details[{ruleId?,error}]).
struct CaptchaRulesError {
  std::string rule_id;  // empty when the problem is not one rule's
  std::string error;
};

// Strict parse of `set-captcha-rules` arguments (contract section 1):
//  - args keys exactly {revision, rules};
//  - revision an integer >= 1;
//  - rules: array of 0..32 objects; the serialized snapshot <= 64 KB;
//  - every unknown key rejected; id/name/match/detect/binding/success/
//    failure/type validated as documented in captcha-contract.md;
//  - type is "puzzle-slide" (default) or "generic"; puzzle-slide keeps its
//    binding{background,piece,handle,track,instruction?} and expands to the
//    four legacy roles, generic takes roles{<name>:{selector,required?,kind?,
//    all?}} (1..12 names, at least one content role);
//  - selectors are data: <=200 chars (binding) / <=512 (roles), no control
//    characters, no NUL.
// On false, `errors` carries the per-rule problems (never empty).
bool ParseCaptchaRules(const base::DictValue& args,
                       int* revision,
                       std::vector<CaptchaRule>* rules,
                       std::vector<CaptchaRulesError>* errors);

// The rules re-serialized in canonical order (the snapshot identity used for
// the "same content at a lower revision" idempotence check).
std::string SerializeCaptchaRules(const std::vector<CaptchaRule>& rules);
// Canonical JSON serialization of one rule, for snapshot identity checks.
std::string CanonicalRuleJson(const CaptchaRule& rule);

// The JSON array the page script consumes: one object per rule with the
// detect spec and the binding selectors. It reaches the renderer only inside
// a JSON string literal (QuoteAsJsonLiteral), never concatenated as code.
std::string CaptchaCheckSpecJson(const std::vector<const CaptchaRule*>& rules);

// `value` as a quoted JSON string literal (with its surrounding quotes):
// valid JS, and the rule text stays inert data wherever it is embedded.
std::string QuoteAsJsonLiteral(std::string_view value);

// The puzzle-slide travel of a solution, contract section 2:
//   pieceTargetX = p * background.width
//   direct: travel = pieceTargetX
//   ratio:  travel = pieceTargetX * (track.width - handle.width)
//                    / (background.width - piece.width)   (direct when <= 0)
//   travel clamped to [0, track.width - handle.width];
// drag from the handle centre to centre + (travel, 0).
// Field-for-field `CaptchaSlidePlan` in captcha_executor.h (again so this
// header pulls no content dependency); `moves`/`hold_ms` carry the contract
// defaults (14, 120). nullopt on non-finite or negative input sizes.
struct CaptchaSlideMath {
  double from_x = 0;
  double from_y = 0;
  double to_x = 0;
  double to_y = 0;
  int moves = 14;
  int hold_ms = 120;
};
std::optional<CaptchaSlideMath> BuildSlidePlan(double slide_x_proportion,
                                               double background_width,
                                               double piece_width,
                                               double handle_width,
                                               double handle_center_x,
                                               double handle_center_y,
                                               double track_width,
                                               bool travel_direct);

// The crawl plan of sample-captcha-trajectory (contract section 2; the piece
// of a puzzle-slide widget does not travel linearly with the handle, so a
// single proportion cannot land it and the caller samples the trajectory
// instead):
//   press point   = the handle centre (frame viewport CSS px);
//   max travel    = min(track.width - handle.width, background.width * 0.85);
//   limit_px      = clamp(requested_limit_px, 1, max travel), max travel when
//                   the request is <= 0 (absent);
//   step_px       = clamp(requested_step_px, 1, 50), 3 when <= 0 (absent).
// nullopt on non-finite input, a non-positive background/track width or a max
// travel below 1 px (there is nothing to sample). Field-for-field the steps
// the executor's crawl mode runs.
struct CaptchaCrawlMath {
  double from_x = 0;
  double from_y = 0;
  double limit_px = 0;
  double step_px = 3;
};
std::optional<CaptchaCrawlMath> BuildCrawlPlan(double background_width,
                                               double handle_width,
                                               double handle_center_x,
                                               double handle_center_y,
                                               double track_width,
                                               double requested_limit_px,
                                               double requested_step_px);

// One crawl sample's coordinate: `center` relative to the box
// [origin, origin + size], rounded to 1e-4 (the contract's wire precision).
// A degenerate box (size <= 0 or non-finite) reports 0 instead of NaN/inf.
double CrawlProportion(double center, double box_origin, double box_size);

// The reset control's selector (reset-captcha-challenge): the same data rules
// as rule selectors (non-empty, no control characters, no NUL; it reaches the
// page only as a JSON string literal inside querySelector in try/catch) with
// its own length bound, because vendor reset paths are long.
inline constexpr size_t kMaxCaptchaActionSelectorLen = 512;
bool IsValidCaptchaActionSelector(std::string_view selector);

// sample-captcha-trajectory's optional early stop (the vendor flow): once a
// sample's piece proportionX reaches `stop_proportion`, keep sampling until
// the slider is kCaptchaCrawlOvershootPx past that crossing, then park.
// `crossing_px` is the state carried across samples (< 0 = not crossed yet);
// the function updates it and returns true when the crawl should park.
// A negative/non-finite stop_proportion disables the stop (false, unchanged).
inline constexpr double kCaptchaCrawlOvershootPx = 15.0;
bool CrawlStopAfterSample(double stop_proportion,
                          double proportion_x,
                          double px,
                          double* crossing_px);

}  // namespace shuttle

#endif  // CHROME_BROWSER_SHUTTLE_CAPTCHA_RULES_H_
