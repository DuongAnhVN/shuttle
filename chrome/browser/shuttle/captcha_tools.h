// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_SHUTTLE_CAPTCHA_TOOLS_H_
#define CHROME_BROWSER_SHUTTLE_CAPTCHA_TOOLS_H_

#include "base/values.h"
#include "chrome/browser/shuttle/mcp_tools.h"

namespace shuttle {
namespace captcha_tools {

// The /mcp tools of the native CAPTCHA detection (contract section 2;
// docs: tools/shuttle/docs/MCP.md). Same access class as create-agent and
// set-fingerprint: they ride the MCP endpoint's own authorization (the
// access token; over the network, admin) and are registered in the kTools
// table of mcp_tools.cc. All argument validation happens in the handlers and
// in CaptchaRegistry / ParseCaptchaRules; the schemas describe the contract.

// Schema JSONs (inline constexpr: mcp_tools.cc's constexpr kTools table
// needs complete arrays).

inline constexpr char kSetCaptchaRulesArgs[] = R"json({"type":"object","properties":{
  "revision":{"type":"integer","minimum":1,"description":"Monotonic snapshot revision. A revision below the applied one is refused with stale-revision unless the content is identical (idempotent retry). The snapshot replaces the previous one atomically; an invalid snapshot leaves the old one in place."},
  "rules":{"type":"array","maxItems":32,"description":"The whole snapshot (0..32 rules, <= 64 KB JSON). A rule: {id: '^[a-z0-9][a-z0-9-]{0,62}$', name?: <=80, enabled: bool, match: {page?: {hosts: 1..8, pathPrefixes?: <=8}, frame?: {scope: 'main'|'iframe', hosts: 1..8, pathPrefixes?: <=8}} (at least one), detect: {root: css, requiredSelectors?: <=8, excludedSelectors?: <=8, requireVisible?: true}, type?: 'puzzle-slide' (default) | 'generic', then EITHER binding: {background, piece, handle, track, instruction?} (puzzle-slide: expands to roles background/piece content and handle/track control, all required) OR roles: {<name>: {selector: css 1..512, required?: bool (default false), kind?: 'content'|'control' (default content), all?: bool (default false)}} with 1..12 names matching ^[a-z][a-z0-9_-]{0,31}$ and at least one content role; success?: {text?|selector?|url?}, failure?: {text?|selector?}, travelMode?: 'ratio'|'direct'}. Selectors are data (<= 200 chars in a binding, <= 512 in a role, no control characters), never JavaScript; unknown keys are rejected. Manager policy (mode, provider, maxAttempts) stays in the Manager and is never sent here."}},
  "required":["revision","rules"],"additionalProperties":false})json";

inline constexpr char kGetCaptchaRulesArgs[] =
    R"json({"type":"object","properties":{},"additionalProperties":false})json";

inline constexpr char kProbeCaptchaArgs[] = R"json({"type":"object","properties":{
  "targetId":{"type":"string","description":"A leased tab (the targetId of allocate-tab and the page tools)."}},"required":["targetId"],"additionalProperties":false})json";

inline constexpr char kWaitCaptchaEventsArgs[] = R"json({"type":"object","properties":{
  "cursor":{"type":"integer","minimum":0,"description":"Last seq returned; 0 or absent reads from the oldest buffered event (the browser keeps the last 256)."},
  "waitMs":{"type":"integer","minimum":0,"maximum":30000,"description":"Wait up to this long for a new event (default 20000). Answers at once when events are already buffered."}},
  "additionalProperties":false})json";

inline constexpr char kChallengeIdArgs[] = R"json({"type":"object","properties":{
  "challengeId":{"type":"string","description":"The opaque ch_<hex> id from a challenge-ready event."}},
  "required":["challengeId"],"additionalProperties":false})json";

inline constexpr char kSolveCaptchaArgs[] = R"json({"type":"object","properties":{
  "challengeId":{"type":"string"},
  "stateRevision":{"type":"integer","minimum":1,"description":"The revision of the fetched Challenge. An older one is answered stale with no input sent; so is a fresh digest that differs from the stored one."},
  "solution":{"type":"object","properties":{"slideXProportion":{"type":"number","minimum":0,"maximum":1,"description":"Target x along the background, as in the Manager puzzle-slide maths."}},"required":["slideXProportion"],"additionalProperties":false},
  "verifyTimeoutMs":{"type":"integer","minimum":0,"maximum":20000,"description":"Verdict wait after the drag (default 6000)."},
   "deadlineMs":{"type":"integer","minimum":500,"maximum":15000,"description":"Hard stop for the whole attempt (default 15000)."}},
  "required":["challengeId","stateRevision","solution"],"additionalProperties":false})json";

// sample-captcha-trajectory / finish-captcha-crawl (contract section 2, the
// measured non-linear puzzle-slide trajectory): press-and-sample in one call,
// release-and-verify in another, with the solver's answer in between.
inline constexpr char kSampleCaptchaTrajectoryArgs[] = R"json({"type":"object","properties":{
  "challengeId":{"type":"string","description":"The opaque ch_<hex> id from a challenge-ready event."},
  "stateRevision":{"type":"integer","minimum":1,"description":"The revision of the fetched Challenge. An older one is answered stale with no input sent; the same freshness recheck as solve-captcha-challenge runs before anything is pressed."},
  "limitPx":{"type":"integer","minimum":1,"maximum":1200,"description":"Last slider displacement to sample, CSS px from the handle centre. Clamped to min(track.width - handle.width, background.width * 0.85); absent: that maximum."},
  "stepPx":{"type":"integer","minimum":1,"maximum":50,"description":"Sampling step, CSS px (default 3). limitPx/stepPx + 1 reads must stay within 1024 samples per session."},
  "stopProportion":{"type":"number","minimum":0,"maximum":1,"description":"Optional early stop (the vendor flow): once a sample's pieceCenter.proportionX reaches this value, sampling continues 15 px past that crossing and then parks instead of sweeping to limitPx. Absent: sweep to limitPx."}},
  "required":["challengeId","stateRevision"],"additionalProperties":false})json";

inline constexpr char kFinishCaptchaCrawlArgs[] = R"json({"type":"object","properties":{
  "challengeId":{"type":"string","description":"The challenge whose crawl session is pressed."},
  "targetPx":{"type":"number","minimum":0,"description":"Slider displacement to release at, CSS px; clamped to [0, limitPx]. Absent: release at the current position."},
  "verifyTimeoutMs":{"type":"integer","minimum":0,"maximum":20000,"description":"Verdict wait after the release (default 6000)."},
  "deadlineMs":{"type":"integer","minimum":500,"maximum":15000,"description":"Hard stop for the finish gesture and verdict (default 15000)."}},
  "required":["challengeId"],"additionalProperties":false})json";

// reset-captcha-challenge: the vendor's first step, a click on the widget's
// reset control before the capture, then a bounded wait for the picture to
// change (the detector recollects; nothing is dragged).
inline constexpr char kResetCaptchaChallengeArgs[] = R"json({"type":"object","properties":{
  "challengeId":{"type":"string","description":"The challenge whose widget holds the reset control."},
  "selector":{"type":"string","minLength":1,"maxLength":512,"description":"CSS selector of the reset control, e.g. \"#NEW_CAPTCHA svg[viewBox='0 0 16 16']\". Data like every rule selector (no control characters; reaches the page only as a JSON string literal inside querySelector in try/catch); clicked at its element centre through the trusted input path."},
  "waitMs":{"type":"integer","minimum":500,"maximum":15000,"description":"How long to wait for the stored background image bytes to change after the click (default 8000). The detector recollects on its own; nothing is collected by this tool."}},
  "required":["challengeId","selector"],"additionalProperties":false})json";

// read-captcha-elements / capture-captcha-elements (ITEM 4/5): root-scoped
// numeric reads and validated element pictures of arbitrary selectors.
inline constexpr char kReadCaptchaElementsArgs[] = R"json({"type":"object","properties":{
  "challengeId":{"type":"string","description":"The challenge whose frame and detect.root scope the read."},
  "selectors":{"type":"array","minItems":1,"maxItems":8,"items":{"type":"string","minLength":1,"maxLength":512},"description":"CSS selectors resolved with root.querySelectorAll inside the challenge frame, never document; a match outside the root is not returned."},
  "all":{"type":"boolean","description":"Enumerate every match of each selector (default false: only match index 0)."}},
  "required":["challengeId","selectors"],"additionalProperties":false})json";

inline constexpr char kCaptureCaptchaElementsArgs[] = R"json({"type":"object","properties":{
  "challengeId":{"type":"string","description":"The challenge whose frame and detect.root scope the capture."},
  "selectors":{"type":"array","minItems":1,"maxItems":8,"items":{"type":"string","minLength":1,"maxLength":512},"description":"CSS selectors resolved with root.querySelectorAll inside the challenge frame, never document."},
  "mode":{"type":"string","enum":["rendered","source"],"description":"rendered (default): CopyFromSurface of each element's box; source: the element's canvas/img bytes. Caps: <=8 elements, <=1024x1024 CSS px at DPR<=2, <=2 MB per PNG, <=8 MB per call, <=30 calls/minute."}},
  "required":["challengeId","selectors"],"additionalProperties":false})json";

// run-captcha-gesture / continue-captcha-gesture (ITEM 6): one trusted-input
// program, played by the executor; coordinates are relative to the anchor's
// rect centre and must fall inside the challenge root + 16 px.
inline constexpr char kRunCaptchaGestureArgs[] = R"json({"type":"object","properties":{
  "challengeId":{"type":"string","description":"The challenge the program acts on (root sanity and liveness are re-checked)."},
  "anchor":{"type":"string","minLength":1,"maxLength":512,"description":"CSS selector of the anchor element inside the challenge root; step coordinates are relative to its rect centre."},
  "steps":{"type":"array","minItems":1,"maxItems":300,"description":"The program (<=300 steps counting reads): {type:'press'|'move'|'release'|'click', x, y} (CSS px from the anchor centre, <x,y in -16384..16384>), {type:'wait', ms: 0..15000}, {type:'read', selectors: [1..8]}, {type:'park'}. Every point must fall inside the challenge root expanded by 16 px (outside-root, never clamped). A park must be last; otherwise the program must end with a release."},
  "verify":{"type":"object","description":"Optional verdict markers, exactly the rule's shape: {success:{text?,selector?,url?}, failure:{text?,selector?,url?}} (selector -> appear, text -> textAppears, url -> urlContains). Absent: the challenge rule's own success/failure. The baseline is read immediately before the first press; a condition already true there is inert.","additionalProperties":false}},
  "required":["challengeId","anchor","steps"],"additionalProperties":false})json";

inline constexpr char kContinueCaptchaGestureArgs[] = R"json({"type":"object","properties":{
  "challengeId":{"type":"string","description":"The challenge whose parked program is continued."},
  "steps":{"type":"array","minItems":1,"maxItems":300,"description":"The remaining steps (move/wait/read/release only; no press/click/park), ending with release. <=300 steps counting reads; waits <=15 s of active time."},
  "verify":{"type":"object","description":"Optional verdict markers, same shape as run-captcha-gesture. The baseline is taken immediately before the resume.","additionalProperties":false}},
  "required":["challengeId","steps"],"additionalProperties":false})json";

// discover-captcha-widget: read-only reconnaissance of a tab that has no rule
// yet (selectors, boxes, roles, scores; never text/HTML/src).
inline constexpr char kDiscoverCaptchaWidgetArgs[] = R"json({"type":"object","properties":{
  "targetId":{"type":"string","description":"A leased tab (the targetId of allocate-tab and the page tools). No CAPTCHA rule is needed."},
  "maxCandidates":{"type":"integer","minimum":1,"maximum":8,"description":"Top-scored candidate containers to describe (default 3)."}},
  "required":["targetId"],"additionalProperties":false})json";

// type-captcha-text / fill-captcha-token: the two answer shapes that are not a
// gesture (typing and the solver token), both root-scoped with an optional
// trusted submit click.
inline constexpr char kTypeCaptchaTextArgs[] = R"json({"type":"object","properties":{
  "challengeId":{"type":"string","description":"The challenge being answered (live, root-sane, unlocked)."},
  "selector":{"type":"string","minLength":1,"maxLength":512,"description":"Optional input/textarea/contenteditable inside the challenge root to focus and type into. Absent: the challenge frame's currently focused element (the frame must be focused, else not-focused)."},
  "text":{"type":"string","minLength":1,"maxLength":512,"description":"1..512 printable ASCII characters; typed as real key events through the widget host (keydown + keypress/textInput + keyup), 8..25 ms apart. Never echoed."},
  "submit":{"type":"string","minLength":1,"maxLength":512,"description":"Optional selector inside the root to click (trusted input, same path as the reset click) after the last character."}},
  "required":["challengeId","text"],"additionalProperties":false})json";

inline constexpr char kFillCaptchaTokenArgs[] = R"json({"type":"object","properties":{
  "challengeId":{"type":"string","description":"The challenge being answered (live, root-sane, unlocked)."},
  "selector":{"type":"string","minLength":1,"maxLength":512,"description":"The element inside the challenge root that receives the token (usually a hidden input/textarea; any other element gets textContent)."},
  "token":{"type":"string","minLength":8,"maxLength":8192,"description":"The solver token (reCAPTCHA/hCaptcha/Turnstile style). Written with a root-scoped value/textContent assignment plus input and change events (bubbles). Bounded to 8..8192 chars, no NUL; never echoed."},
  "submit":{"type":"string","minLength":1,"maxLength":512,"description":"Optional selector inside the root to click (trusted input) after the write."}},
  "required":["challengeId","selector","token"],"additionalProperties":false})json";

// Handlers (the kTools signature). Registration lives in mcp_tools.cc.
void SetCaptchaRulesTool(const ToolContext& context,
                         const base::DictValue& args,
                         ToolCallback callback);
void GetCaptchaRulesTool(const ToolContext& context,
                         const base::DictValue& args,
                         ToolCallback callback);
void ProbeCaptchaTool(const ToolContext& context,
                      const base::DictValue& args,
                      ToolCallback callback);
void WaitCaptchaEventsTool(const ToolContext& context,
                           const base::DictValue& args,
                           ToolCallback callback);
void GetCaptchaChallengeTool(const ToolContext& context,
                             const base::DictValue& args,
                             ToolCallback callback);
void DiagnoseCaptchaRecheckTool(const ToolContext& context,
                               const base::DictValue& args,
                               ToolCallback callback);
void SolveCaptchaChallengeTool(const ToolContext& context,
                               const base::DictValue& args,
                               ToolCallback callback);
void SampleCaptchaTrajectoryTool(const ToolContext& context,
                                 const base::DictValue& args,
                                 ToolCallback callback);
void FinishCaptchaCrawlTool(const ToolContext& context,
                            const base::DictValue& args,
                            ToolCallback callback);
void ResetCaptchaChallengeTool(const ToolContext& context,
                               const base::DictValue& args,
                               ToolCallback callback);
void ReadCaptchaElementsTool(const ToolContext& context,
                             const base::DictValue& args,
                             ToolCallback callback);
void CaptureCaptchaElementsTool(const ToolContext& context,
                                const base::DictValue& args,
                                ToolCallback callback);
void RunCaptchaGestureTool(const ToolContext& context,
                           const base::DictValue& args,
                           ToolCallback callback);
void ContinueCaptchaGestureTool(const ToolContext& context,
                                const base::DictValue& args,
                                ToolCallback callback);
void DiscoverCaptchaWidgetTool(const ToolContext& context,
                               const base::DictValue& args,
                               ToolCallback callback);
void TypeCaptchaTextTool(const ToolContext& context,
                         const base::DictValue& args,
                         ToolCallback callback);
void FillCaptchaTokenTool(const ToolContext& context,
                          const base::DictValue& args,
                          ToolCallback callback);
void CancelCaptchaChallengeTool(const ToolContext& context,
                                const base::DictValue& args,
                                ToolCallback callback);

}  // namespace captcha_tools
}  // namespace shuttle

#endif  // CHROME_BROWSER_SHUTTLE_CAPTCHA_TOOLS_H_
