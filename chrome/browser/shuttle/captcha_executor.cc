// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Trusted slide input without DevTools.
//
// The mouse events are plain blink::WebMouseEvent objects delivered with
// content::RenderWidgetHost::ForwardMouseEvent (content/public/browser/
// render_widget_host.h:183) on the widget host of the frame,
// frame->GetRenderWidgetHost() (render_frame_host.h:321-329). This mirrors
// content/browser/devtools/protocol/input_handler.cc, which builds events the
// same way (constructor third_party/blink/public/common/input/
// web_mouse_event.h:74; click_count field line 25; button and position
// through WebPointerProperties, third_party/blink/public/common/input/
// web_pointer_properties.h:41-72) and injects them through the same
// ForwardMouseEvent call (input_handler.cc:767) - with these deliberate
// differences:
// - no blink::WebInputEvent::kFromDebugger modifier (browser-injected trusted
//   input, not debugger input);
// - the DOM buttons bit follows W3C exactly: kLeftButtonDown on the press and
//   on dragged moves, cleared on the release (web_input_event.h:99, the
//   correction blink's UpdateEventModifiersToMatchButton documents,
//   web_mouse_event.h:111-119). The `button` field stays kLeft on press,
//   pressed moves AND release, because blink suppresses a release whose
//   button is kNoButton outright (EventHandler::HandleMouseReleaseEvent,
//   third_party/blink/renderer/core/input/event_handler.cc:1269-1270).
//   DevTools likewise sets mouse_event->button from the CDP button for every
//   event type (input_handler.cc:506 and :2040 - the release of a real CDP
//   drag carries button "left").
// - position_in_screen = position_in_widget + the target view's bounds origin
//   in screen DIP, the same conversion DevTools applies through
//   ConvertWidgetPointToScreenPoint (input_handler.cc:635-642 used at :2041)
//   instead of the debugger shortcut at :516, so screenX differs from clientX
//   like it does for a real pointer. GetViewBounds() is documented "in screen
//   coordinates" (render_widget_host_view.h:154-155), in DIP on the platforms
//   Shuttle builds for; widget positions are DIP too (see below), so the
//   addition is unit-consistent.
//
// Coordinate spaces (verified in this tree):
// - WebMouseEvent position_in_widget is the widget's own coordinate space,
//   relative to the RenderWidget bounds, in DIP, without DevTools emulation
//   or overscroll (web_pointer_properties.h:116-119). DevTools converts CSS px
//   -> widget by multiplying by the zoom factor (input_handler.cc:65-67 +
//   ScaleFactor() lines 1561-1584).
// - The target widget is the frame's own RenderWidgetHost. For the main frame
//   and out-of-process frames the widget origin IS the frame viewport, so the
//   plan's frame-viewport CSS px need only the zoom multiply. A same-process
//   child frame shares the root widget, so its iframe-chain offset (including
//   the iframe element's client border and padding) is first read from the
//   page (the /*captcha-frame-offset*/ script, the same one the collector
//   uses).
// - RenderWidgetHostView::TransformPointToRootCoordSpaceF
//   (render_widget_host_view.h:109-122) maps a child view point into ROOT
//   widget space; it is deliberately not used for delivery: events go to the
//   frame's own widget host, the same way content's InputHandler injects them
//   for frame targets.
// Known limits: pinch page-scale and CSS zoom applied to the embedding
// element are content/browser internals (Page::GetPageScaleFactor,
// RenderWidgetHostViewBase::GetCSSZoomFactor), not public chrome/browser API,
// so they are treated as 1 here. Captcha widgets essentially never use
// either; a wrong scale would only shift the gesture proportionally.
//
// Frame survival: a FrameTreeNode outlives its RenderFrameHost across a
// cross-process navigation (content/public/browser/frame_tree_node_id.h:13-
// 33). Once acted_, deleting our RFH does not end the run: the poll re-finds
// the frame's current RFH through WebContents::UnsafeFindFrameByFrameTreeNode
// Id (web_contents.h:586-594) and keeps reading the verdict, so a solve that
// navigates the frame cross-site can still match `success_url`. Before acted_
// the run ends with the frame, as before.

#include "chrome/browser/shuttle/captcha_executor.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "base/json/json_writer.h"
#include "base/json/string_escape.h"
#include "base/memory/raw_ptr.h"
#include "base/rand_util.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/strcat.h"
#include "base/strings/utf_string_conversions.h"
#include "base/task/single_thread_task_runner.h"
#include "base/time/time.h"
#include "base/values.h"
#include "chrome/browser/shuttle/captcha_collector.h"
#include "chrome/browser/shuttle/captcha_rules.h"
#include "components/input/native_web_keyboard_event.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/host_zoom_map.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/render_widget_host.h"
#include "content/public/browser/render_widget_host_view.h"
#include "content/public/browser/web_contents.h"
#include "content/public/common/isolated_world_ids.h"
#include "mojo/public/cpp/bindings/callback_helpers.h"
#include "third_party/blink/public/common/input/web_input_event.h"
#include "third_party/blink/public/common/input/web_mouse_event.h"
#include "third_party/blink/public/common/page/page_zoom.h"
#include "ui/events/keycodes/dom/dom_key.h"
#include "ui/gfx/geometry/point_f.h"
#include "ui/gfx/geometry/rect.h"

namespace shuttle {
namespace {

// Mirrors Manager captcha/executor.js and mcp/pointer.js.
constexpr base::TimeDelta kStepDelay = base::Milliseconds(12);
constexpr base::TimeDelta kMaxRunTime = base::Seconds(15);  // POINTER cap
constexpr base::TimeDelta kVerifyPoll = base::Milliseconds(200);
constexpr int kMaxVerifyErrors = 3;
constexpr double kCoordLimit = 16384.0;
constexpr int kMaxMoves = 200;
constexpr int kMaxHoldMs = 5000;

// Crawl mode (sample-captcha-trajectory): the press..park cap, the plan
// bounds the executor enforces on its own (the registry clamps to the
// collected geometry first) and the per-session sample bound
// (kMaxCaptchaCrawlSamples, captcha_executor.h) that keeps a pathological
// step/limit pair from running forever.
constexpr base::TimeDelta kMaxCrawlTime = base::Seconds(30);
constexpr double kMaxCrawlLimitPx = 1200.0;
constexpr double kMaxCrawlStepPx = 50.0;
constexpr int kMaxCrawlDelayMs = 500;

// Click mode (reset-captcha-challenge): a real click holds the button for a
// few dozen milliseconds; the release never moves.
constexpr base::TimeDelta kClickHoldMs = base::Milliseconds(60);

// Program mode (run/continue-captcha-gesture): the verdict window after the
// release (the tool has no verifyTimeoutMs) and the click hold.
constexpr base::TimeDelta kProgramVerifyMs = base::Milliseconds(6000);

// The same isolated world the collector reads the page from:
// content::ISOLATED_WORLD_ID_CONTENT_END (= 1), justified in detail in
// captcha_collector.cc (it is the only id in the API's legal 1..11 range
// nothing else can claim); it must stay identical across the two files.
constexpr int32_t kShuttleCaptchaWorldId =
    content::ISOLATED_WORLD_ID_CONTENT_END;

// Text a widget uses when its challenge went away (Manager EXPIRY_MARKERS;
// the verdict text from the page script is already lower-cased).
constexpr const char* kExpiryMarkers[] = {"expired", "timed out", "time out",
                                          "try again", "session over",
                                          "reload"};

std::string JsonQuote(std::string_view value) {
  return base::GetQuotedJSONString(value);
}

// The predicate list as the page script consumes it: [{k, v?}], every value a
// JSON string literal (data, never code). A kContentChanged value is a ROLE
// NAME resolved through the spec's role map (an unknown role yields an empty
// selector, which the page reports as unavailable -> inert).
std::string PredicatesJson(
    const std::vector<CaptchaVerifyPredicate>& predicates,
    const std::map<std::string, std::string>& role_selectors) {
  std::string out = "[";
  bool first = true;
  for (const CaptchaVerifyPredicate& predicate : predicates) {
    if (!first) {
      out += ",";
    }
    first = false;
    const char* key = "appear";
    std::string value;
    switch (predicate.kind) {
      case CaptchaPredicateKind::kAppear:
        key = "appear";
        value = predicate.value;
        break;
      case CaptchaPredicateKind::kDisappear:
        key = "disappear";
        value = predicate.value;
        break;
      case CaptchaPredicateKind::kTextAppears:
        key = "text";
        value = predicate.value;
        break;
      case CaptchaPredicateKind::kUrlContains:
        key = "url";
        value = predicate.value;
        break;
      case CaptchaPredicateKind::kUrlChanged:
        key = "urlChanged";
        break;
      case CaptchaPredicateKind::kContentChanged: {
        key = "content";
        const auto selector = role_selectors.find(predicate.value);
        value = selector != role_selectors.end() ? selector->second
                                                 : std::string();
        break;
      }
    }
    out += std::string("{\"k\":") + JsonQuote(key);
    if (predicate.kind != CaptchaPredicateKind::kUrlChanged) {
      out += ",\"v\":" + JsonQuote(value);
    }
    out += "}";
  }
  return out + "]";
}

// JS smoothstep, the same curve as Manager executor.js easeInOut / pointer.js.
double EaseInOut(double t) {
  return t * t * (3.0 - 2.0 * t);
}

bool CoordsOk(double x, double y) {
  return std::isfinite(x) && std::isfinite(y) && std::abs(x) <= kCoordLimit &&
         std::abs(y) <= kCoordLimit;
}

// One read of every verdict predicate (ITEM 2): the page evaluates each
// predicate NOW and returns a typed answer per predicate (boolean, or a
// signature the browser compares with the baseline). The caller (the executor)
// owns the baseline, so it can treat a predicate that was already true at the
// press as inert. `href` in the reply is the ORIGIN only: the full URL is
// compared in-page for urlContains/urlChanged and never leaves the document
// beyond the origin (the outcome detail used to carry the whole URL).
std::string BuildVerifyScript(const CaptchaVerifySpec& verify) {
  const std::string conditions =
      std::string("{\"success\":") +
      PredicatesJson(verify.success, verify.role_selectors) +
      ",\"failure\":" +
      PredicatesJson(verify.failure, verify.role_selectors) + "}";
  return "(() => { /*captcha-verify*/\n  const V = " + conditions + R"JS(;
  const norm = (s) => String(s || '').replace(/\s+/g, ' ').toLowerCase();
  const text = norm(document.body ? document.body.innerText : '').slice(0, 40000);
  const visible = (sel) => {
    let el = null;
    try { el = document.querySelector(sel); } catch (e) { return false; }
    if (!el) return false;
    const r = el.getBoundingClientRect();
    if (r.width <= 0 || r.height <= 0) return false;
    const cs = getComputedStyle(el);
    return cs.display !== 'none' && cs.visibility !== 'hidden';
  };
  const sig = (sel) => {
    let el = null;
    try { el = document.querySelector(sel); } catch (e) { return ''; }
    if (!el) return '';
    if (el.tagName === 'CANVAS') {
      const w = el.width | 0, h = el.height | 0;
      if (w <= 0 || h <= 0) return '';
      if (w * h > 4194304) return 'big:' + w + 'x' + h;
      try {
        const u = el.toDataURL('image/png');
        return 'c:' + u.length + ':' + u.slice(-64);
      } catch (e) {
        return 't:' + w + 'x' + h;
      }
    }
    if (el.tagName === 'IMG') {
      const src = String(el.currentSrc || el.src || '');
      return 'i:' + src.length + ':' + (el.naturalWidth | 0) + 'x' + (el.naturalHeight | 0);
    }
    return 'e:' + String(el.innerHTML || '').length;
  };
  const ev = (p) => {
    if (p.k === 'appear') return { b: visible(p.v) };
    if (p.k === 'disappear') return { b: !visible(p.v) };
    if (p.k === 'text') return { b: text.indexOf(norm(p.v)) >= 0 };
    if (p.k === 'url') return { b: String(location.href).indexOf(p.v) >= 0 };
    if (p.k === 'urlChanged') return { s: String(location.href) };
    if (p.k === 'content') return { s: sig(p.v) };
    return { b: false };
  };
  const run = (list) => (list || []).map(ev);
  return { ok: true, href: String(location.origin).slice(0, 300), text,
           success: run(V.success), failure: run(V.failure) };
})())JS";
}

// One predicate answer from the reply/[[baseline]] encoded as "1"/"0" for a
// boolean predicate or "s<signature>" for a signature predicate.
bool PredicateAnswer(const base::DictValue& entry, std::string* out) {
  if (const std::optional<bool> boolean = entry.FindBool("b")) {
    *out = *boolean ? "1" : "0";
    return true;
  }
  if (const std::string* signature = entry.FindString("s")) {
    *out = "s" + *signature;
    return true;
  }
  return false;
}

// A predicate whose baseline already satisfies it is inert: it can never
// produce a verdict for this attempt (ITEM 2).
bool PredicateInert(CaptchaPredicateKind kind, const std::string& baseline) {
  switch (kind) {
    case CaptchaPredicateKind::kUrlChanged:
    case CaptchaPredicateKind::kContentChanged:
      return baseline.size() <= 1;  // "s" with no signature: unreadable
    case CaptchaPredicateKind::kAppear:
    case CaptchaPredicateKind::kDisappear:
    case CaptchaPredicateKind::kTextAppears:
    case CaptchaPredicateKind::kUrlContains:
      return baseline == "1";
  }
  return true;
}

// The predicate is true NOW, relative to its baseline.
bool PredicateTrue(CaptchaPredicateKind kind,
                   const std::string& baseline,
                   const std::string& current) {
  switch (kind) {
    case CaptchaPredicateKind::kUrlChanged:
    case CaptchaPredicateKind::kContentChanged:
      return current != baseline;
    case CaptchaPredicateKind::kDisappear:
    case CaptchaPredicateKind::kAppear:
    case CaptchaPredicateKind::kTextAppears:
    case CaptchaPredicateKind::kUrlContains:
      return current == "1";
  }
  return false;
}

// The predicate lists of one reply, in order. False when the reply is malformed
// (treated as a failed read, like a null reply).
bool ParsePredicateAnswers(const base::ListValue* list,
                           size_t expected,
                           std::vector<std::string>* out) {
  if (!list || list->size() != expected) {
    return false;
  }
  out->clear();
  for (const base::Value& item : *list) {
    const base::DictValue* entry = item.GetIfDict();
    std::string answer;
    if (!entry || !PredicateAnswer(*entry, &answer)) {
      return false;
    }
    out->push_back(std::move(answer));
  }
  return true;
}

// The same /*captcha-frame-offset*/ read the collector makes: the frame's
// viewport origin inside its shared widget's viewport. `depth` is the
// same-widget ancestor chain length, computed browser-side; the walk stops
// (returns null) when an embedding frame is cross-origin and its
// frameElement unreadable. The child viewport starts at the iframe element's
// CONTENT box, so the border (clientLeft/clientTop) and the padding add to
// the border-box rect.
std::string FrameOffsetScript(int depth) {
  return "(() => { /*captcha-frame-offset*/\n"
         "  const DEPTH = " +
         std::to_string(depth) +
         ";\n"
         "  let x = 0;\n"
         "  let y = 0;\n"
         "  try {\n"
         "    let w = window;\n"
         "    for (let i = 0; i < DEPTH; i++) {\n"
         "      if (w === w.top) return { x, y };\n"
         "      const fe = w.frameElement;\n"
         "      if (!fe) return null;\n"
         "      const r = fe.getBoundingClientRect();\n"
         "      const cs = getComputedStyle(fe);\n"
         "      x += r.left + (fe.clientLeft || 0) + (parseFloat(cs.paddingLeft) || 0);\n"
         "      y += r.top + (fe.clientTop || 0) + (parseFloat(cs.paddingTop) || 0);\n"
         "      w = w.parent;\n"
         "    }\n"
         "  } catch (e) { return null; }\n"
         "  return { x, y };\n"
         "})()";
}

bool MentionsExpiry(std::string_view lower_text) {
  for (const char* marker : kExpiryMarkers) {
    if (lower_text.find(marker) != std::string_view::npos) {
      return true;
    }
  }
  return false;
}

// The crawl's per-step read (sample-captcha-trajectory): the piece centre in
// the frame viewport and its inline rotation. The selector is data, exactly
// like the collector's: one JSON string literal handed to querySelector
// inside try/catch, never concatenated as code.
std::string BuildCrawlSampleScript(std::string_view piece_selector) {
  return "(() => { /*captcha-crawl-sample*/\n  const SEL = " +
         JsonQuote(piece_selector) + R"JS(;
  let el = null;
  try { el = document.querySelector(SEL); } catch (e) { return { ok: false, error: 'bad-selector' }; }
  if (!el) return { ok: false, error: 'missing' };
  const r = el.getBoundingClientRect();
  if (!(r.width > 0) || !(r.height > 0)) return { ok: false, error: 'hidden' };
  let rot = 0;
  const t = (el.style && el.style.transform) || '';
  const m = /rotate\(\s*(-?\d+(?:\.\d+)?)deg\s*\)/.exec(t);
  if (m) {
    rot = parseFloat(m[1]);
  } else {
    const rp = (el.style && el.style.rotate) || '';
    const m2 = /(-?\d+(?:\.\d+)?)deg/.exec(rp);
    if (m2) rot = parseFloat(m2[1]);
  }
  return { ok: true, x: r.left + r.width / 2, y: r.top + r.height / 2, w: r.width, h: r.height, rot };
})())JS";
}

// The reset control's centre (reset-captcha-challenge), read before the click
// so the press lands where the element is NOW (the widget may have re-laid
// itself out since capture). The selector is data, exactly like the crawl's.
std::string BuildClickTargetScript(std::string_view selector) {
  return "(() => { /*captcha-reset-target*/\n  const SEL = " +
         JsonQuote(selector) + R"JS(;
  let el = null;
  try { el = document.querySelector(SEL); } catch (e) { return { ok: false, error: 'bad-selector' }; }
  if (!el) return { ok: false, error: 'missing' };
  const r = el.getBoundingClientRect();
  if (!(r.width > 0) || !(r.height > 0)) return { ok: false, error: 'hidden' };
  const x = r.left + r.width / 2;
  const y = r.top + r.height / 2;
  if (x < 0 || y < 0 || x >= window.innerWidth || y >= window.innerHeight) {
    return { ok: false, error: 'offscreen' };
  }
  return { ok: true, x, y, w: r.width, h: r.height };
})())JS";
}

// A root-scoped element action target (type-captcha-text's input and its
// submit control, fill-captcha-token's submit): the selector is resolved from
// the rule root, and with `require_editable` the element must be an
// input/textarea/contenteditable so typing lands in something that accepts it.
std::string BuildRootTargetScript(std::string_view root_selector,
                                  std::string_view selector,
                                  bool require_editable) {
  return "(() => { /*captcha-root-target*/\n  const ROOT = " +
         JsonQuote(root_selector) + ";\n  const SEL = " + JsonQuote(selector) +
         ";\n  const EDITABLE = " + (require_editable ? "true" : "false") +
         R"JS(;
  let root = null;
  try { root = document.querySelector(ROOT); } catch (e) { return { ok: false, error: 'bad-selector' }; }
  if (!root) return { ok: false, error: 'missing-root' };
  let el = null;
  try { el = root.querySelector(SEL); } catch (e) { return { ok: false, error: 'bad-selector' }; }
  if (!el) return { ok: false, error: 'bad-target' };
  if (EDITABLE) {
    const tag = el.tagName;
    if (!(tag === 'INPUT' || tag === 'TEXTAREA' || el.isContentEditable === true)) {
      return { ok: false, error: 'bad-target' };
    }
  }
  const r = el.getBoundingClientRect();
  if (!(r.width > 0) || !(r.height > 0)) return { ok: false, error: 'hidden' };
  const x = r.left + r.width / 2;
  const y = r.top + r.height / 2;
  if (x < 0 || y < 0 || x >= window.innerWidth || y >= window.innerHeight) {
    return { ok: false, error: 'offscreen' };
  }
  return { ok: true, x, y };
})())JS";
}

// fill-captcha-token's write (the one allowed DOM write): a root-scoped value
// assignment plus input/change so frameworks notice. The token is passed as a
// JSON string literal (data, never code) and never leaves the page again.
std::string BuildTokenFillScript(std::string_view root_selector,
                                 std::string_view selector,
                                 std::string_view token) {
  return "(() => { /*captcha-token-fill*/\n  const ROOT = " +
         JsonQuote(root_selector) + ";\n  const SEL = " + JsonQuote(selector) +
         ";\n  const TOKEN = " + JsonQuote(token) + R"JS(;
  let root = null;
  try { root = document.querySelector(ROOT); } catch (e) { return { ok: false, error: 'bad-selector' }; }
  if (!root) return { ok: false, error: 'missing-root' };
  let el = null;
  try { el = root.querySelector(SEL); } catch (e) { return { ok: false, error: 'bad-selector' }; }
  if (!el) return { ok: false, error: 'bad-target' };
  try {
    if (el.tagName === 'INPUT' || el.tagName === 'TEXTAREA') {
      el.value = TOKEN;
    } else {
      el.textContent = TOKEN;
    }
    el.dispatchEvent(new Event('input', { bubbles: true }));
    el.dispatchEvent(new Event('change', { bubbles: true }));
  } catch (e) {
    return { ok: false, error: 'bad-target' };
  }
  return { ok: true };
})())JS";
}

// The VKEY a printable ASCII character carries (letters, digits and space;
// punctuation keeps 0 - the DOM key/text still carry the character).
int VkeyForChar(char c) {
  if (c >= 'a' && c <= 'z') {
    return 0x41 + (c - 'a');
  }
  if (c >= 'A' && c <= 'Z') {
    return 0x41 + (c - 'A');
  }
  if (c >= '0' && c <= '9') {
    return 0x30 + (c - '0');
  }
  if (c == ' ') {
    return 0x20;
  }
  return 0;
}

// The whitelisted program keys: virtual key code, character (0 = none) and DOM
// key value.
bool NamedKeyFor(std::string_view key,
                 int* windows_key_code,
                 char16_t* text,
                 int* dom_key) {
  if (key == "Enter") {
    *windows_key_code = 0x0D;
    *text = 0;
    *dom_key = static_cast<int>(ui::DomKey::ENTER);
    return true;
  }
  if (key == "Tab") {
    *windows_key_code = 0x09;
    *text = 0;
    *dom_key = static_cast<int>(ui::DomKey::TAB);
    return true;
  }
  if (key == "Escape") {
    *windows_key_code = 0x1B;
    *text = 0;
    *dom_key = static_cast<int>(ui::DomKey::ESCAPE);
    return true;
  }
  if (key == "Backspace") {
    *windows_key_code = 0x08;
    *text = 0;
    *dom_key = static_cast<int>(ui::DomKey::BACKSPACE);
    return true;
  }
  if (key == "Space") {
    *windows_key_code = 0x20;
    *text = u' ';
    *dom_key = static_cast<int>(ui::DomKey::FromCharacter(u' '));
    return true;
  }
  return false;
}

// The program's anchor and root rects (run/continue-captcha-gesture, ITEM 6):
// the anchor is resolved INSIDE the root, and both rects are read once before
// any input so every point can be validated browser-side.
std::string BuildProgramFrameScript(std::string_view root_selector,
                                    std::string_view anchor_selector) {
  return "(() => { /*captcha-program-frame*/\n  const ROOT = " +
         JsonQuote(root_selector) + ";\n  const ANCHOR = " +
         JsonQuote(anchor_selector) + R"JS(;
  let root = null;
  try { root = document.querySelector(ROOT); } catch (e) { return { ok: false, error: 'bad-selector' }; }
  if (!root) return { ok: false, error: 'missing-root' };
  let anchor = null;
  try { anchor = root.querySelector(ANCHOR); } catch (e) { return { ok: false, error: 'bad-selector' }; }
  if (!anchor) return { ok: false, error: 'missing-anchor' };
  const rr = root.getBoundingClientRect();
  const ar = anchor.getBoundingClientRect();
  return { ok: true,
           root: { x: rr.left, y: rr.top, w: rr.width, h: rr.height },
           anchor: { x: ar.left + ar.width / 2, y: ar.top + ar.height / 2 } };
})())JS";
}

}  // namespace

CaptchaVerifySpec::CaptchaVerifySpec() = default;
CaptchaVerifySpec::CaptchaVerifySpec(const CaptchaVerifySpec&) = default;
CaptchaVerifySpec& CaptchaVerifySpec::operator=(const CaptchaVerifySpec&) = default;
CaptchaVerifySpec::CaptchaVerifySpec(CaptchaVerifySpec&&) = default;
CaptchaVerifySpec& CaptchaVerifySpec::operator=(CaptchaVerifySpec&&) = default;
CaptchaVerifySpec::~CaptchaVerifySpec() = default;

CaptchaGestureProgram::CaptchaGestureProgram() = default;
CaptchaGestureProgram::CaptchaGestureProgram(const CaptchaGestureProgram&) =
    default;
CaptchaGestureProgram& CaptchaGestureProgram::operator=(
    const CaptchaGestureProgram&) = default;
CaptchaGestureProgram::CaptchaGestureProgram(CaptchaGestureProgram&&) = default;
CaptchaGestureProgram& CaptchaGestureProgram::operator=(
    CaptchaGestureProgram&&) = default;
CaptchaGestureProgram::~CaptchaGestureProgram() = default;

CaptchaExecResult::CaptchaExecResult() = default;
CaptchaExecResult::CaptchaExecResult(const CaptchaExecResult&) = default;
CaptchaExecResult& CaptchaExecResult::operator=(const CaptchaExecResult&) = default;
CaptchaExecResult::CaptchaExecResult(CaptchaExecResult&&) = default;
CaptchaExecResult& CaptchaExecResult::operator=(CaptchaExecResult&&) = default;
CaptchaExecResult::~CaptchaExecResult() = default;

CaptchaExecutor::CaptchaExecutor(content::WebContents* contents,
                                 content::RenderFrameHost* frame)
    : content::WebContentsObserver(
          contents ? contents
                   : (frame ? content::WebContents::FromRenderFrameHost(frame)
                            : nullptr)),
      frame_(frame) {
  if (frame_) {
    frame_node_id_ = frame_->GetFrameTreeNodeId();
  }
}

CaptchaExecutor::~CaptchaExecutor() {
  // The guarantee, even on teardown: a press we opened is released if the
  // widget is still reachable (if the frame is already gone its renderer
  // died with the button state).
  timer_.Stop();
  watchdog_.Stop();
  verify_deadline_.Stop();
  ReleasePressed();
  if (frame_) {
    if (content::RenderWidgetHost* widget = frame_->GetRenderWidgetHost()) {
      widget->SetShuttleDragArmed(false);
    }
  }
  // The Run() callback is deliberately NOT run after destruction: the posted
  // DeliverResult is weak-bound and dies with this object, and callback_ is
  // dropped here.
  callback_ = base::OnceCallback<void(CaptchaExecResult)>();
  has_pending_result_ = false;
}

void CaptchaExecutor::Run(
    const CaptchaSlidePlan& plan,
    const CaptchaVerifySpec& verify,
    base::TimeDelta verify_timeout,
    base::TimeTicks deadline,
    base::OnceCallback<void(CaptchaExecResult)> callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (started_) {
    CaptchaExecResult result;
    result.outcome = "error";
    result.reason = "execute-failed";
    result.detail = "this executor has already run";
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE,
        base::BindOnce(std::move(callback), std::move(result)));
    return;
  }
  started_ = true;
  callback_ = std::move(callback);
  plan_ = plan;
  verify_ = verify;
  verify_timeout_ = verify_timeout;
  t0_ = base::TimeTicks::Now();
  // Hard cap = min(deadline, 15 s) (Manager: Math.min(deadlineAt, t0 +
  // POINTER_TIME_LIMIT_MS)). A null deadline means "not given".
  const base::TimeTicks cap = t0_ + kMaxRunTime;
  hard_stop_ = (!deadline.is_null() && deadline < cap) ? deadline : cap;
  // Watchdog: the hard stop stays true even when the next continuation is a
  // page-script reply that never arrives (finding: no timer is armed while a
  // JS reply is outstanding).
  watchdog_.Start(FROM_HERE, hard_stop_ - t0_, this,
                  &CaptchaExecutor::OnWatchdog);
  if (cancel_before_run_) {
    // Cancel() arrived before the first Run(): honour it, touch nothing.
    Finish("error", "cancelled",
           base::StrCat({"cancelled before Run(): ", pre_cancel_reason_}));
    return;
  }

  if (!frame_ || !web_contents() || !frame_->IsRenderFrameLive()) {
    Finish("error", "execute-failed", "no live frame for this executor");
    return;
  }
  // The whole plan is checked before anything is sent: a refused plan moves
  // no mouse (Manager planProblem; its reason 'bad-plan' is kept).
  if (!CoordsOk(plan_.from_x, plan_.from_y) ||
      !CoordsOk(plan_.to_x, plan_.to_y)) {
    Finish("error", "bad-plan",
           "a plan point is not a finite viewport coordinate within 16384");
    return;
  }
  if (plan_.moves < 1 || plan_.moves > kMaxMoves) {
    Finish("error", "bad-plan",
           base::StrCat({"moves ", base::NumberToString(plan_.moves),
                         " is outside 1..",
                         base::NumberToString(kMaxMoves)}));
    return;
  }
  if (plan_.hold_ms < 0 || plan_.hold_ms > kMaxHoldMs) {
    Finish("error", "bad-plan", "hold_ms is outside 0..5000");
    return;
  }
  if (!deadline.is_null() && base::TimeTicks::Now() >= deadline) {
    Finish("stale", "deadline-exceeded",
           base::StrCat({"the deadline had passed ",
                         base::NumberToString((base::TimeTicks::Now() -
                                               deadline)
                                                  .InMillisecondsF()),
                         " ms before Run()"}));
    return;
  }

  // Map the frame-viewport coordinate space onto the target widget (see the
  // file note), then start the gesture.
  BeginMapping();
}

void CaptchaExecutor::BeginMapping() {
  // Map the frame-viewport coordinate space onto the target widget (see the
  // file note): main frame and out-of-process guest frames need no offset; a
  // same-process child first reads the iframe-chain offset from the page.
  content::RenderFrameHost* widget_root = frame_;
  int depth = 0;
  while (content::RenderFrameHost* parent = widget_root->GetParent()) {
    if (parent->GetRenderWidgetHost() != frame_->GetRenderWidgetHost()) {
      break;  // the frame is the root of its own (guest) widget
    }
    ++depth;
    widget_root = parent;
  }
  content::RenderFrameHost* frame_ptr = frame_;
  content::RenderFrameHost* zoom_frame = depth == 0 ? frame_ptr : widget_root;
  const double zoom_factor = blink::ZoomLevelToZoomFactor(
      content::HostZoomMap::GetZoomLevel(web_contents(),
                                         zoom_frame->GetGlobalId()));
  widget_scale_ =
      std::isfinite(zoom_factor) && zoom_factor > 0 ? zoom_factor : 1.0;

  if (depth == 0) {
    offset_ready_ = true;
    StartMappedGesture();
    return;
  }
  frame_->ExecuteJavaScriptInIsolatedWorld(
      base::UTF8ToUTF16(FrameOffsetScript(depth)),
      mojo::WrapCallbackWithDefaultInvokeIfNotRun(
          base::BindOnce(&CaptchaExecutor::OnFrameOffset,
                         weak_factory_.GetWeakPtr()),
          base::Value()),
      kShuttleCaptchaWorldId);
}

void CaptchaExecutor::StartMappedGesture() {
  switch (mode_) {
    case Mode::kCrawl:
      if (!verify_baseline_taken_) {
        ReadVerifyBaseline(
            base::BindOnce(&CaptchaExecutor::StartCrawl,
                           weak_factory_.GetWeakPtr()));
        return;
      }
      StartCrawl();
      return;
    case Mode::kClick:
      StartClick();
      return;
    case Mode::kSlide:
      if (!verify_baseline_taken_) {
        ReadVerifyBaseline(
            base::BindOnce(&CaptchaExecutor::StartGesture,
                           weak_factory_.GetWeakPtr()));
        return;
      }
      StartGesture();
      return;
    case Mode::kProgram:
      ReadProgramFrame();
      return;
    case Mode::kType:
    case Mode::kFill:
      // Typing and token fill run their own scripts; nothing to map here.
      Finish("error", "internal-error", "mode has no mapped gesture");
      return;
  }
}

void CaptchaExecutor::ReadVerifyBaseline(base::OnceClosure then) {
  if (finished_) {
    return;
  }
  if (!frame_) {
    verify_baseline_failed_ = true;
    verify_baseline_taken_ = true;
    std::move(then).Run();
    return;
  }
  // A spec with no predicates needs no baseline: the run answers
  // unconfirmed/no-verify exactly as before, and a parked crawl's finish can
  // still take its own baseline later.
  if (verify_.empty()) {
    std::move(then).Run();
    return;
  }
  after_baseline_ = std::move(then);
  frame_->ExecuteJavaScriptInIsolatedWorld(
      base::UTF8ToUTF16(BuildVerifyScript(verify_)),
      mojo::WrapCallbackWithDefaultInvokeIfNotRun(
          base::BindOnce(&CaptchaExecutor::OnVerifyBaseline,
                         weak_factory_.GetWeakPtr()),
          base::Value()),
      kShuttleCaptchaWorldId);
}

void CaptchaExecutor::OnVerifyBaseline(base::Value value) {
  if (!started_ || finished_) {
    return;
  }
  const base::DictValue* dict = value.GetIfDict();
  const bool ok = dict && dict->FindBool("ok").value_or(false);
  const base::ListValue* success = ok ? dict->FindList("success") : nullptr;
  const base::ListValue* failure = ok ? dict->FindList("failure") : nullptr;
  if (!ok || !ParsePredicateAnswers(success, verify_.success.size(),
                                    &verify_baseline_success_) ||
      !ParsePredicateAnswers(failure, verify_.failure.size(),
                             &verify_baseline_failure_)) {
    verify_baseline_failed_ = true;
  } else {
    // How many predicates are inert for this attempt (detail only): a
    // condition already true at the press can never produce a verdict.
    verify_inert_ = 0;
    for (size_t i = 0; i < verify_.success.size(); ++i) {
      if (PredicateInert(verify_.success[i].kind, verify_baseline_success_[i])) {
        ++verify_inert_;
      }
    }
    for (size_t i = 0; i < verify_.failure.size(); ++i) {
      if (PredicateInert(verify_.failure[i].kind, verify_baseline_failure_[i])) {
        ++verify_inert_;
      }
    }
  }
  verify_baseline_taken_ = true;
  base::OnceClosure then = std::move(after_baseline_);
  after_baseline_ = base::OnceClosure();
  if (then) {
    std::move(then).Run();
  }
}

void CaptchaExecutor::OnFrameOffset(base::Value value) {
  if (!started_ || finished_) {
    return;
  }
  if (!frame_) {  // the reply arrived during/after the frame teardown
    Finish("error", "execute-failed",
           "the frame died before the gesture began");
    return;
  }
  const base::DictValue* dict = value.GetIfDict();
  const std::optional<double> x = dict ? dict->FindDouble("x") : std::nullopt;
  const std::optional<double> y = dict ? dict->FindDouble("y") : std::nullopt;
  if (!x || !y || !std::isfinite(*x) || !std::isfinite(*y)) {
    // A same-process child frame whose embedding chain is cross-origin: its
    // place in the shared widget is unknown, so NO input is sent (sending at
    // an assumed offset would act on the wrong element).
    Finish("error", "execute-failed",
           "the iframe offset of this same-process frame is not readable "
           "(cross-origin embedding); no input was sent");
    return;
  }
  offset_x_ = *x;
  offset_y_ = *y;
  offset_ready_ = true;
  StartMappedGesture();
}

void CaptchaExecutor::RunCrawl(
    const CaptchaCrawlPlan& plan,
    base::TimeTicks deadline,
    base::OnceCallback<void(CaptchaExecResult)> callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (started_) {
    CaptchaExecResult result;
    result.outcome = "error";
    result.reason = "execute-failed";
    result.detail = "this executor has already run";
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE, base::BindOnce(std::move(callback), std::move(result)));
    return;
  }
  started_ = true;
  mode_ = Mode::kCrawl;
  callback_ = std::move(callback);
  crawl_ = plan;
  t0_ = base::TimeTicks::Now();
  const base::TimeTicks cap = t0_ + kMaxCrawlTime;
  hard_stop_ = (!deadline.is_null() && deadline < cap) ? deadline : cap;
  watchdog_.Start(FROM_HERE, hard_stop_ - t0_, this,
                  &CaptchaExecutor::OnWatchdog);
  if (cancel_before_run_) {
    Finish("error", "cancelled",
           base::StrCat({"cancelled before RunCrawl(): ", pre_cancel_reason_}));
    return;
  }
  if (!frame_ || !web_contents() || !frame_->IsRenderFrameLive()) {
    Finish("error", "execute-failed", "no live frame for this executor");
    return;
  }
  if (!CoordsOk(crawl_.from_x, crawl_.from_y)) {
    Finish("error", "bad-plan",
           "the press point is not a finite viewport coordinate within 16384");
    return;
  }
  if (!std::isfinite(crawl_.limit_px) || crawl_.limit_px < 1.0 ||
      crawl_.limit_px > kMaxCrawlLimitPx) {
    Finish("error", "bad-plan", "limitPx is outside 1..1200");
    return;
  }
  if (!std::isfinite(crawl_.step_px) || crawl_.step_px < 1.0 ||
      crawl_.step_px > kMaxCrawlStepPx) {
    Finish("error", "bad-plan", "stepPx is outside 1..50");
    return;
  }
  if (crawl_.hold_ms < 0 || crawl_.hold_ms > kMaxHoldMs) {
    Finish("error", "bad-plan", "hold_ms is outside 0..5000");
    return;
  }
  if (crawl_.step_delay_ms < 0 || crawl_.step_delay_ms > kMaxCrawlDelayMs) {
    Finish("error", "bad-plan", "step_delay_ms is outside 0..500");
    return;
  }
  if (crawl_.piece_selector.empty()) {
    Finish("error", "bad-plan", "no piece selector to sample");
    return;
  }
  if (crawl_.stop_proportion >= 0.0 &&
      (!std::isfinite(crawl_.stop_proportion) ||
       crawl_.stop_proportion > 1.0)) {
    Finish("error", "bad-plan", "stop_proportion is outside 0..1");
    return;
  }
  // Fail fast instead of walking into the sample bound: limit/step + 1 reads
  // (the origin counts) must fit the catalog of one session.
  const double planned_samples =
      std::ceil(crawl_.limit_px / crawl_.step_px) + 1.0;
  if (planned_samples > kMaxCaptchaCrawlSamples) {
    Finish("error", "bad-plan",
           base::StrCat({"limitPx/stepPx needs ",
                         base::NumberToString(planned_samples),
                         " samples, more than ",
                         base::NumberToString(kMaxCaptchaCrawlSamples)}));
    return;
  }
  if (!deadline.is_null() && base::TimeTicks::Now() >= deadline) {
    Finish("stale", "deadline-exceeded",
           base::StrCat({"the deadline had passed ",
                         base::NumberToString((base::TimeTicks::Now() -
                                               deadline)
                                                  .InMillisecondsF()),
                         " ms before RunCrawl()"}));
    return;
  }
  BeginMapping();
}

void CaptchaExecutor::StartCrawl() {
  if (finished_) {
    return;
  }
  crawl_px_ = 0;
  crawl_step_index_ = 0;
  crawl_samples_.clear();
  crawl_crossing_px_ = -1;
  // The same two events Run() opens with (a move onto the handle, then the
  // press), so the pointer never jumps; only one origin read follows the
  // settle.
  if (!SendMouseEvent(GestureAction::Kind::kMove, /*button_down=*/false,
                      crawl_.from_x, crawl_.from_y, 0) ||
      !SendMouseEvent(GestureAction::Kind::kDown, /*button_down=*/true,
                      crawl_.from_x, crawl_.from_y, 1)) {
    Finish("error", "execute-failed",
           "the frame widget died before the press was delivered");
    return;
  }
  acted_ = true;
  press_open_ = true;
  press_at_ = base::TimeTicks::Now();
  CrawlNext();
}

void CaptchaExecutor::CrawlNext() {
  if (finished_) {
    return;
  }
  if (base::TimeTicks::Now() >= hard_stop_) {
    DeadlineExceeded();
    return;
  }
  if (crawl_step_index_ > 0) {
    if (static_cast<int>(crawl_samples_.size()) >= kMaxCaptchaCrawlSamples) {
      Finish("error", "crawl-too-long",
             base::StrCat({"the crawl needs more than ",
                           base::NumberToString(kMaxCaptchaCrawlSamples),
                           " samples (limitPx=",
                           base::NumberToString(crawl_.limit_px),
                           ", stepPx=", base::NumberToString(crawl_.step_px),
                           ")"}));
      return;
    }
    const double px =
        std::min(crawl_step_index_ * crawl_.step_px, crawl_.limit_px);
    if (!SendMouseEvent(GestureAction::Kind::kMove, /*button_down=*/true,
                        crawl_.from_x + px, crawl_.from_y, 0)) {
      // No verdict to follow here: the next read would address a dead
      // document, so the crawl ends (Finish releases what is still open).
      Finish("error", "execute-failed",
             base::StrCat({"the frame widget died mid-crawl (events=",
                           base::NumberToString(events_sent_), ")"}));
      return;
    }
    crawl_px_ = px;
  }
  crawl_read_px_ = crawl_px_;
  const base::TimeDelta settle =
      crawl_step_index_ == 0 ? base::Milliseconds(crawl_.hold_ms)
                             : base::Milliseconds(crawl_.step_delay_ms);
  const base::TimeDelta left = hard_stop_ - base::TimeTicks::Now();
  timer_.Start(FROM_HERE,
               std::min(settle, std::max(base::TimeDelta(), left)), this,
               &CaptchaExecutor::CrawlRead);
}

void CaptchaExecutor::CrawlRead() {
  if (finished_) {
    return;
  }
  if (base::TimeTicks::Now() >= hard_stop_) {
    DeadlineExceeded();
    return;
  }
  if (!frame_) {
    Finish("error", "execute-failed", "the frame died during the crawl");
    return;
  }
  frame_->ExecuteJavaScriptInIsolatedWorld(
      base::UTF8ToUTF16(BuildCrawlSampleScript(crawl_.piece_selector)),
      mojo::WrapCallbackWithDefaultInvokeIfNotRun(
          base::BindOnce(&CaptchaExecutor::OnCrawlSample,
                         weak_factory_.GetWeakPtr()),
          base::Value()),
      kShuttleCaptchaWorldId);
}

void CaptchaExecutor::OnCrawlSample(base::Value value) {
  if (!started_ || finished_) {
    return;
  }
  const base::DictValue* dict = value.GetIfDict();
  const bool ok = dict && dict->FindBool("ok").value_or(false);
  const std::optional<double> x = dict ? dict->FindDouble("x") : std::nullopt;
  const std::optional<double> y = dict ? dict->FindDouble("y") : std::nullopt;
  if (!ok || !x || !y || !std::isfinite(*x) || !std::isfinite(*y)) {
    // A trajectory without the piece is worthless: release and report.
    const std::string* why = dict ? dict->FindString("error") : nullptr;
    Finish("error", "sample-failed",
           base::StrCat({"the piece could not be read at px=",
                         base::NumberToString(crawl_read_px_), " (",
                         why ? *why : std::string("no reply"), ")"}));
    return;
  }
  CaptchaCrawlSample sample;
  sample.px = crawl_read_px_;
  sample.center_x = *x;
  sample.center_y = *y;
  const std::optional<double> rotation = dict->FindDouble("rot");
  sample.rotation_deg =
      (rotation && std::isfinite(*rotation)) ? *rotation : 0.0;
  crawl_samples_.push_back(sample);
  // Early stop (sample-captcha-trajectory stopProportion): once the piece's
  // proportionX reaches the prediction, keep going kCaptchaCrawlOvershootPx
  // past the first crossing and park. The limit still wins when it is reached
  // first. `crawl_crossing_px_` carries the crossing state across the samples.
  bool overshot = false;
  if (crawl_.stop_proportion >= 0.0 && crawl_.background_width > 0.0) {
    overshot = CrawlStopAfterSample(
        crawl_.stop_proportion,
        CrawlProportion(sample.center_x, crawl_.background_x,
                        crawl_.background_width),
        sample.px, &crawl_crossing_px_);
  }
  const bool at_limit = crawl_read_px_ + 1e-9 >= crawl_.limit_px;
  if (at_limit || overshot) {
    ParkCrawl(at_limit ? "limit" : "stopProportion");
    return;
  }
  ++crawl_step_index_;
  timer_.Start(FROM_HERE, base::TimeDelta(), this,
               &CaptchaExecutor::CrawlNext);
}

void CaptchaExecutor::ParkCrawl(const std::string& stop_reason) {
  timer_.Stop();
  // No watchdog while parked: the wait for finish-captcha-crawl is a caller
  // decision, not a stuck gesture. The registry owns the abandoned-press
  // timeout and maps it to Cancel(), which releases the button.
  watchdog_.Stop();
  crawl_parked_ = true;
  execute_ms_ = (base::TimeTicks::Now() - press_at_).InMilliseconds();
  execute_measured_ = true;
  const int sample_count = static_cast<int>(crawl_samples_.size());
  CaptchaExecResult result;
  result.outcome = "parked";  // internal: the run continues
  // The registry keys the park report off this flag (and the outcome); without
  // it the samples would be lost in the verdict path and the press released.
  result.parked = true;
  result.acted = acted_;
  result.execute_ms = execute_ms_;
  result.last_px = crawl_px_;
  result.samples = std::move(crawl_samples_);
  result.stop_reason = stop_reason;
  result.detail = base::StrCat({"events=", base::NumberToString(events_sent_),
                                " samples=",
                                base::NumberToString(sample_count), " stop=",
                                stop_reason});
  pending_result_ = std::move(result);
  PostPendingResult();
}

void CaptchaExecutor::FinishCrawl(
    double target_px,
    const CaptchaVerifySpec& verify,
    base::TimeDelta verify_timeout,
    base::TimeTicks deadline,
    base::OnceCallback<void(CaptchaExecResult)> callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  auto fail = [&callback](std::string detail) {
    CaptchaExecResult result;
    result.outcome = "error";
    result.reason = "execute-failed";
    result.detail = std::move(detail);
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE, base::BindOnce(std::move(callback), std::move(result)));
  };
  if (!started_ || finished_ || mode_ != Mode::kCrawl || !crawl_parked_ ||
      callback_) {
    fail("no parked crawl to finish");
    return;
  }
  crawl_parked_ = false;
  callback_ = std::move(callback);
  verify_ = verify;
  verify_timeout_ = verify_timeout;
  crawl_target_px_ = std::isfinite(target_px)
                         ? std::clamp(target_px, 0.0, crawl_.limit_px)
                         : crawl_.limit_px;
  const base::TimeTicks now = base::TimeTicks::Now();
  const base::TimeTicks cap = now + kMaxRunTime;
  hard_stop_ = (!deadline.is_null() && deadline < cap) ? deadline : cap;
  watchdog_.Start(FROM_HERE, hard_stop_ - now, this,
                  &CaptchaExecutor::OnWatchdog);
  // The parked crawl's press happened before the verify spec existed, so the
  // baseline is taken here, before the release: a condition that became true
  // during the (slow) sampling is inert, exactly like one true at the press.
  ReadVerifyBaseline(base::BindOnce(&CaptchaExecutor::PlayCrawlFinishSwing,
                                    weak_factory_.GetWeakPtr()));
}

void CaptchaExecutor::PlayCrawlFinishSwing() {
  if (finished_) {
    return;
  }
  // The human-like ending: two swing passes around the target with a
  // shrinking amplitude, a small +3 px overshoot back to it, then the pause
  // and the release at the target. Bounded: 6 moves + 1 release, every point
  // inside the sampled track range.
  const double target = crawl_target_px_;
  const double max_x = crawl_.from_x + crawl_.limit_px;
  const double y = crawl_.from_y;
  auto at = [&](double px) {
    return std::clamp(crawl_.from_x + px, crawl_.from_x, max_x);
  };
  actions_.clear();
  action_index_ = 0;
  actions_.push_back(
      {GestureAction::Kind::kMove, at(target - 12.0), y, base::TimeDelta()});
  actions_.push_back(
      {GestureAction::Kind::kMove, at(target + 12.0), y, kStepDelay});
  actions_.push_back(
      {GestureAction::Kind::kMove, at(target - 6.0), y, kStepDelay});
  actions_.push_back(
      {GestureAction::Kind::kMove, at(target + 6.0), y, kStepDelay});
  actions_.push_back(
      {GestureAction::Kind::kMove, at(target + 3.0), y, kStepDelay});
  actions_.push_back(
      {GestureAction::Kind::kMove, at(target), y, base::Milliseconds(
                                                   base::RandIntInclusive(900, 1600))});
  actions_.push_back({GestureAction::Kind::kUp, at(target), y,
                      base::TimeDelta()});
  timer_.Start(FROM_HERE, base::TimeDelta(), this, &CaptchaExecutor::Tick);
}

void CaptchaExecutor::RunClick(
    std::string_view selector,
    base::TimeTicks deadline,
    base::OnceCallback<void(CaptchaExecResult)> callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (started_) {
    CaptchaExecResult result;
    result.outcome = "error";
    result.reason = "execute-failed";
    result.detail = "this executor has already run";
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE, base::BindOnce(std::move(callback), std::move(result)));
    return;
  }
  started_ = true;
  mode_ = Mode::kClick;
  callback_ = std::move(callback);
  click_selector_ = std::string(selector);
  t0_ = base::TimeTicks::Now();
  const base::TimeTicks cap = t0_ + kMaxCrawlTime;
  hard_stop_ = (!deadline.is_null() && deadline < cap) ? deadline : cap;
  watchdog_.Start(FROM_HERE, hard_stop_ - t0_, this,
                  &CaptchaExecutor::OnWatchdog);
  if (cancel_before_run_) {
    Finish("error", "cancelled",
           base::StrCat(
               {"cancelled before RunClick(): ", pre_cancel_reason_}));
    return;
  }
  if (!frame_ || !web_contents() || !frame_->IsRenderFrameLive()) {
    Finish("error", "execute-failed", "no live frame for this executor");
    return;
  }
  if (click_selector_.empty()) {
    Finish("error", "bad-selector", "no selector to click");
    return;
  }
  if (!deadline.is_null() && base::TimeTicks::Now() >= deadline) {
    Finish("stale", "deadline-exceeded",
           "the deadline had passed before RunClick()");
    return;
  }
  BeginMapping();
}

void CaptchaExecutor::StartClick() {
  if (finished_) {
    return;
  }
  if (!frame_) {
    Finish("error", "execute-failed", "the frame died before the click");
    return;
  }
  // Resolve the element first: the click must land where it is NOW, and a
  // missing/hidden/offscreen control sends no input at all.
  frame_->ExecuteJavaScriptInIsolatedWorld(
      base::UTF8ToUTF16(BuildClickTargetScript(click_selector_)),
      mojo::WrapCallbackWithDefaultInvokeIfNotRun(
          base::BindOnce(&CaptchaExecutor::OnClickTarget,
                         weak_factory_.GetWeakPtr()),
          base::Value()),
      kShuttleCaptchaWorldId);
}

void CaptchaExecutor::OnClickTarget(base::Value value) {
  if (!started_ || finished_) {
    return;
  }
  const base::DictValue* dict = value.GetIfDict();
  const bool ok = dict && dict->FindBool("ok").value_or(false);
  const std::optional<double> x = dict ? dict->FindDouble("x") : std::nullopt;
  const std::optional<double> y = dict ? dict->FindDouble("y") : std::nullopt;
  if (!ok || !x || !y || !std::isfinite(*x) || !std::isfinite(*y)) {
    const std::string* why = dict ? dict->FindString("error") : nullptr;
    Finish("error", why && !why->empty() ? *why : std::string("missing"),
           "the click target could not be resolved in the frame");
    return;
  }
  // One move onto the centre, the press, and the release 60 ms later - never
  // a drag (the release carries the same point) - through the same Tick()
  // schedule as the other gestures, so the button guarantee is shared.
  actions_.clear();
  action_index_ = 0;
  actions_.push_back(
      {GestureAction::Kind::kMove, *x, *y, base::TimeDelta()});
  actions_.push_back({GestureAction::Kind::kDown, *x, *y, base::TimeDelta()});
  actions_.push_back(
      {GestureAction::Kind::kUp, *x, *y, kClickHoldMs});
  timer_.Start(FROM_HERE, base::TimeDelta(), this, &CaptchaExecutor::Tick);
}

void CaptchaExecutor::RunProgram(
    const CaptchaGestureProgram& program,
    const CaptchaVerifySpec& verify,
    base::TimeTicks deadline,
    base::OnceCallback<void(CaptchaExecResult)> callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (started_) {
    CaptchaExecResult result;
    result.outcome = "error";
    result.reason = "execute-failed";
    result.detail = "this executor has already run";
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE, base::BindOnce(std::move(callback), std::move(result)));
    return;
  }
  started_ = true;
  mode_ = Mode::kProgram;
  callback_ = std::move(callback);
  program_ = program;
  verify_ = verify;
  verify_timeout_ = kProgramVerifyMs;
  program_parked_ = false;
  program_resume_ = false;
  program_reads_.clear();
  t0_ = base::TimeTicks::Now();
  const base::TimeTicks cap = t0_ + kMaxRunTime;
  hard_stop_ = (!deadline.is_null() && deadline < cap) ? deadline : cap;
  watchdog_.Start(FROM_HERE, hard_stop_ - t0_, this,
                  &CaptchaExecutor::OnWatchdog);
  if (cancel_before_run_) {
    Finish("error", "cancelled",
           base::StrCat(
               {"cancelled before RunProgram(): ", pre_cancel_reason_}));
    return;
  }
  if (!frame_ || !web_contents() || !frame_->IsRenderFrameLive()) {
    Finish("error", "execute-failed", "no live frame for this executor");
    return;
  }
  if (!deadline.is_null() && base::TimeTicks::Now() >= deadline) {
    Finish("stale", "deadline-exceeded",
           "the deadline had passed before RunProgram()");
    return;
  }
  // Map the frame onto its widget first (offset + zoom): without it
  // SendMouseEvent() refuses every event and the first press fails.
  BeginMapping();
}

void CaptchaExecutor::ContinueProgram(
    const CaptchaGestureProgram& program,
    const CaptchaVerifySpec& verify,
    base::TimeTicks deadline,
    base::OnceCallback<void(CaptchaExecResult)> callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  auto fail = [&callback](std::string detail) {
    CaptchaExecResult result;
    result.outcome = "error";
    result.reason = "execute-failed";
    result.detail = std::move(detail);
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE, base::BindOnce(std::move(callback), std::move(result)));
  };
  if (!started_ || finished_ || mode_ != Mode::kProgram || !program_parked_ ||
      callback_) {
    fail("no parked program to continue");
    return;
  }
  program_parked_ = false;
  callback_ = std::move(callback);
  program_ = program;
  verify_ = verify;
  verify_timeout_ = kProgramVerifyMs;
  program_resume_ = true;
  // ITEM 6: a resumed run takes a fresh baseline immediately before the resume.
  verify_baseline_taken_ = false;
  verify_baseline_failed_ = false;
  verify_baseline_success_.clear();
  verify_baseline_failure_.clear();
  verify_inert_ = 0;
  const base::TimeTicks now = base::TimeTicks::Now();
  const base::TimeTicks cap = now + kMaxRunTime;
  hard_stop_ = (!deadline.is_null() && deadline < cap) ? deadline : cap;
  watchdog_.Start(FROM_HERE, hard_stop_ - now, this,
                  &CaptchaExecutor::OnWatchdog);
  ReadProgramFrame();
}

void CaptchaExecutor::ReadProgramFrame() {
  if (!frame_) {
    Finish("error", "execute-failed", "the frame died before the program");
    return;
  }
  frame_->ExecuteJavaScriptInIsolatedWorld(
      base::UTF8ToUTF16(BuildProgramFrameScript(program_.root_selector,
                                                program_.anchor_selector)),
      mojo::WrapCallbackWithDefaultInvokeIfNotRun(
          base::BindOnce(&CaptchaExecutor::OnProgramFrame,
                         weak_factory_.GetWeakPtr()),
          base::Value()),
      kShuttleCaptchaWorldId);
}

void CaptchaExecutor::OnProgramFrame(base::Value value) {
  if (!started_ || finished_) {
    return;
  }
  const base::DictValue* dict = value.GetIfDict();
  const bool ok = dict && dict->FindBool("ok").value_or(false);
  const base::DictValue* root = dict ? dict->FindDict("root") : nullptr;
  const base::DictValue* anchor = dict ? dict->FindDict("anchor") : nullptr;
  double root_x = 0;
  double root_y = 0;
  double root_w = 0;
  double root_h = 0;
  double anchor_x = 0;
  double anchor_y = 0;
  const auto number = [](const base::DictValue* source, std::string_view key,
                         double* out) {
    if (!source) {
      return false;
    }
    if (const std::optional<double> found = source->FindDouble(key)) {
      *out = *found;
      return true;
    }
    if (const std::optional<int> found = source->FindInt(key)) {
      *out = static_cast<double>(*found);
      return true;
    }
    return false;
  };
  if (!ok || !root || !anchor || !number(root, "x", &root_x) ||
      !number(root, "y", &root_y) || !number(root, "w", &root_w) ||
      !number(root, "h", &root_h) || !number(anchor, "x", &anchor_x) ||
      !number(anchor, "y", &anchor_y)) {
    const std::string* why = dict ? dict->FindString("error") : nullptr;
    Finish("error", why && !why->empty() ? *why : std::string("missing-anchor"),
           "the program anchor could not be resolved in the frame");
    return;
  }
  // Every point is validated BEFORE any input: a point outside the challenge
  // root (16 px margin) refuses the whole program, never clamps it.
  actions_.clear();
  action_index_ = 0;
  bool have_point = false;
  for (size_t i = 0; i < program_.steps.size(); ++i) {
    const CaptchaProgramStep& step = program_.steps[i];
    const GestureAction::Kind kind =
        step.kind == CaptchaProgramStepKind::kPress      ? GestureAction::Kind::kDown
        : step.kind == CaptchaProgramStepKind::kMove     ? GestureAction::Kind::kMove
        : step.kind == CaptchaProgramStepKind::kRelease  ? GestureAction::Kind::kUp
        : step.kind == CaptchaProgramStepKind::kWait     ? GestureAction::Kind::kWait
        : step.kind == CaptchaProgramStepKind::kRead     ? GestureAction::Kind::kRead
        : step.kind == CaptchaProgramStepKind::kPark     ? GestureAction::Kind::kPark
        : step.kind == CaptchaProgramStepKind::kKey      ? GestureAction::Kind::kKey
        : step.kind == CaptchaProgramStepKind::kType     ? GestureAction::Kind::kType
                                                         : GestureAction::Kind::kDown;
    const bool has_point = step.kind == CaptchaProgramStepKind::kPress ||
                           step.kind == CaptchaProgramStepKind::kMove ||
                           step.kind == CaptchaProgramStepKind::kRelease ||
                           step.kind == CaptchaProgramStepKind::kClick;
    double point_x = anchor_x;
    double point_y = anchor_y;
    if (has_point) {
      point_x = anchor_x + step.x;
      point_y = anchor_y + step.y;
      if (!CaptchaProgramPointInsideRoot(point_x, point_y, root_x, root_y,
                                         root_w, root_h)) {
        Finish("error", "outside-root",
               base::StrCat({"step ", base::NumberToString(i),
                             " is outside the challenge root"}));
        return;
      }
      if (!have_point) {
        have_point = true;
        program_box_min_x_ = point_x;
        program_box_min_y_ = point_y;
        program_box_max_x_ = point_x;
        program_box_max_y_ = point_y;
      } else {
        program_box_min_x_ = std::min(program_box_min_x_, point_x);
        program_box_min_y_ = std::min(program_box_min_y_, point_y);
        program_box_max_x_ = std::max(program_box_max_x_, point_x);
        program_box_max_y_ = std::max(program_box_max_y_, point_y);
      }
    }
    if (step.kind == CaptchaProgramStepKind::kRotate) {
      // A rotate is a press, an arc of ~16 moves and a release, expanded at
      // plan time; every arc point must stay inside the root + 16 px.
      const std::vector<CaptchaArcPoint> arc = CaptchaArcPoints(
          step.cx, step.cy, step.radius, step.from_deg, step.to_deg, 16);
      if (arc.size() < 2) {
        Finish("error", "bad-program", "the rotate arc is empty");
        return;
      }
      std::vector<std::pair<double, double>> points;
      points.reserve(arc.size());
      for (const CaptchaArcPoint& point : arc) {
        const double px = anchor_x + point.x;
        const double py = anchor_y + point.y;
        if (!CaptchaProgramPointInsideRoot(px, py, root_x, root_y, root_w,
                                           root_h)) {
          Finish("error", "outside-root",
                 base::StrCat({"step ", base::NumberToString(i),
                               " arc leaves the challenge root"}));
          return;
        }
        points.emplace_back(px, py);
        if (!have_point) {
          have_point = true;
          program_box_min_x_ = px;
          program_box_min_y_ = py;
          program_box_max_x_ = px;
          program_box_max_y_ = py;
        } else {
          program_box_min_x_ = std::min(program_box_min_x_, px);
          program_box_min_y_ = std::min(program_box_min_y_, py);
          program_box_max_x_ = std::max(program_box_max_x_, px);
          program_box_max_y_ = std::max(program_box_max_y_, py);
        }
      }
      const int per_move_ms =
          std::max(1, step.ms / static_cast<int>(points.size() - 1));
      actions_.push_back({GestureAction::Kind::kDown, points.front().first,
                          points.front().second, base::TimeDelta(), i});
      for (size_t k = 1; k < points.size(); ++k) {
        actions_.push_back({GestureAction::Kind::kMove, points[k].first,
                            points[k].second, base::Milliseconds(per_move_ms),
                            i});
      }
      actions_.push_back({GestureAction::Kind::kUp, points.back().first,
                          points.back().second, base::TimeDelta(), i});
      continue;
    }
    if (step.kind == CaptchaProgramStepKind::kClick) {
      for (int click = 0; click < step.click_count; ++click) {
        actions_.push_back({GestureAction::Kind::kDown, point_x, point_y,
                            base::TimeDelta(), i});
        actions_.push_back(
            {GestureAction::Kind::kUp, point_x, point_y, kClickHoldMs, i});
      }
      continue;
    }
    if (step.kind == CaptchaProgramStepKind::kWait) {
      actions_.push_back({GestureAction::Kind::kWait, 0, 0,
                          base::Milliseconds(step.ms), i});
      continue;
    }
    actions_.push_back({kind, point_x, point_y, base::TimeDelta(), i});
  }
  // The verify baseline is read immediately before the first press (or before
  // the resume, when the caller reset it), then the schedule starts.
  if (program_resume_ && !verify_.empty() && !verify_baseline_taken_) {
    ReadVerifyBaseline(
        base::BindOnce(&CaptchaExecutor::StartProgramSchedule,
                       weak_factory_.GetWeakPtr()));
    return;
  }
  StartProgramSchedule();
}

void CaptchaExecutor::StartProgramSchedule() {
  if (finished_) {
    return;
  }
  timer_.Start(FROM_HERE, base::TimeDelta(), this, &CaptchaExecutor::Tick);
}

void CaptchaExecutor::ProgramPark(size_t step_index) {
  timer_.Stop();
  // The registry owns the 30 s parked budget; no executor watchdog runs while
  // the caller decides whether to continue.
  watchdog_.Stop();
  program_parked_ = true;
  program_last_index_ = static_cast<int>(step_index);
  execute_ms_ = (base::TimeTicks::Now() - press_at_).InMilliseconds();
  execute_measured_ = true;
  CaptchaExecResult result;
  result.outcome = "parked";
  result.parked = true;
  result.acted = acted_;
  result.execute_ms = execute_ms_;
  result.program_parked = true;
  result.program_last_index = program_last_index_;
  result.program_steps = static_cast<int>(program_.steps.size());
  result.program_reads = std::move(program_reads_);
  result.program_box_min_x = program_box_min_x_;
  result.program_box_min_y = program_box_min_y_;
  result.program_box_max_x = program_box_max_x_;
  result.program_box_max_y = program_box_max_y_;
  result.detail = base::StrCat(
      {"events=", base::NumberToString(events_sent_), " steps=",
       base::NumberToString(program_.steps.size()), " park=",
       base::NumberToString(step_index)});
  pending_result_ = std::move(result);
  PostPendingResult();
}

void CaptchaExecutor::OnProgramRead(
    size_t step_index,
    base::expected<std::vector<CaptchaElementRef>, CollectError> result) {
  if (!started_ || finished_) {
    return;
  }
  if (!result.has_value()) {
    Finish("error", "execute-failed",
           base::StrCat({"the read step ", base::NumberToString(step_index),
                         " failed"}));
    return;
  }
  for (const CaptchaElementRef& ref : *result) {
    base::DictValue entry;
    entry.Set("selectorIndex", ref.selector_index);
    entry.Set("index", ref.index);
    entry.Set("count", ref.count);
    entry.Set("rect", base::DictValue()
                          .Set("x", ref.box.x)
                          .Set("y", ref.box.y)
                          .Set("w", ref.box.width)
                          .Set("h", ref.box.height));
    entry.Set("angleDeg", ref.angle_deg);
    entry.Set("visible", ref.visible);
    entry.Set("canvasHash", ref.canvas_hash);
    entry.Set("imgSrcLen", ref.img_src_len);
    // One compact JSON object: the result stays copyable (ITEM 6 build fix).
    program_reads_.push_back(
        base::WriteJson(base::Value(std::move(entry))).value_or("{}"));
  }
  ++action_index_;
  if (action_index_ >= actions_.size()) {
    FinishProgramEnd();
    return;
  }
  ScheduleNextAction();
}

void CaptchaExecutor::FinishProgramEnd() {
  if (finished_) {
    return;
  }
  if (mode_ != Mode::kProgram) {
    StartVerify();
    return;
  }
  if (press_open_) {
    Finish("error", "bad-program",
           "the program ended with the button still down");
    return;
  }
  StartVerify();
}

void CaptchaExecutor::ScheduleNextAction() {
  const base::TimeDelta delay = actions_[action_index_].delay;
  // Never sleep past the hard stop (Manager: gap = min(delay, left())).
  const base::TimeDelta left = hard_stop_ - base::TimeTicks::Now();
  timer_.Start(FROM_HERE, std::min(delay, std::max(base::TimeDelta(), left)),
               this, &CaptchaExecutor::Tick);
}

void CaptchaExecutor::RunTyping(
    std::string_view root_selector,
    std::string_view selector,
    const std::string& text,
    std::string_view submit_selector,
    base::TimeTicks deadline,
    base::OnceCallback<void(CaptchaExecResult)> callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (started_) {
    CaptchaExecResult result;
    result.outcome = "error";
    result.reason = "execute-failed";
    result.detail = "this executor has already run";
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE, base::BindOnce(std::move(callback), std::move(result)));
    return;
  }
  started_ = true;
  mode_ = Mode::kType;
  callback_ = std::move(callback);
  type_root_ = std::string(root_selector);
  type_selector_ = std::string(selector);
  type_submit_selector_ = std::string(submit_selector);
  type_text_ = text;
  typed_count_ = 0;
  submitted_ = false;
  type_phase_ = TypePhase::kNone;
  t0_ = base::TimeTicks::Now();
  const base::TimeTicks cap = t0_ + kMaxRunTime;
  hard_stop_ = (!deadline.is_null() && deadline < cap) ? deadline : cap;
  watchdog_.Start(FROM_HERE, hard_stop_ - t0_, this,
                  &CaptchaExecutor::OnWatchdog);
  if (cancel_before_run_) {
    Finish("error", "cancelled",
           base::StrCat({"cancelled before RunTyping(): ", pre_cancel_reason_}));
    return;
  }
  if (!frame_ || !web_contents() || !frame_->IsRenderFrameLive()) {
    Finish("error", "execute-failed", "no live frame for this executor");
    return;
  }
  if (!deadline.is_null() && base::TimeTicks::Now() >= deadline) {
    Finish("stale", "deadline-exceeded",
           "the deadline had passed before RunTyping()");
    return;
  }
  if (type_selector_.empty()) {
    // No selector: type into the frame's focused element, which requires the
    // frame itself to be focused.
    content::WebContents* contents = web_contents();
    if (!contents || contents->GetFocusedFrame() != frame_.get()) {
      Finish("error", "not-focused", "the challenge frame is not focused");
      return;
    }
    BeginTyping();
    return;
  }
  StartTypingTarget();
}

void CaptchaExecutor::StartTypingTarget() {
  if (!frame_) {
    Finish("error", "execute-failed", "the frame died before typing");
    return;
  }
  frame_->ExecuteJavaScriptInIsolatedWorld(
      base::UTF8ToUTF16(
          BuildRootTargetScript(type_root_, type_selector_, /*require_editable=*/true)),
      mojo::WrapCallbackWithDefaultInvokeIfNotRun(
          base::BindOnce(&CaptchaExecutor::OnTypingTarget,
                         weak_factory_.GetWeakPtr()),
          base::Value()),
      kShuttleCaptchaWorldId);
}

void CaptchaExecutor::OnTypingTarget(base::Value value) {
  if (!started_ || finished_) {
    return;
  }
  const base::DictValue* dict = value.GetIfDict();
  const bool ok = dict && dict->FindBool("ok").value_or(false);
  const std::optional<double> x = dict ? dict->FindDouble("x") : std::nullopt;
  const std::optional<double> y = dict ? dict->FindDouble("y") : std::nullopt;
  if (!ok || !x || !y || !std::isfinite(*x) || !std::isfinite(*y)) {
    const std::string* why = dict ? dict->FindString("error") : nullptr;
    Finish("error", why && !why->empty() ? *why : std::string("bad-target"),
           "the typing target could not be resolved in the root");
    return;
  }
  // A trusted click focuses the input before the keys arrive.
  actions_.clear();
  action_index_ = 0;
  actions_.push_back(
      {GestureAction::Kind::kMove, *x, *y, base::TimeDelta()});
  actions_.push_back({GestureAction::Kind::kDown, *x, *y, base::TimeDelta()});
  actions_.push_back({GestureAction::Kind::kUp, *x, *y, kClickHoldMs});
  type_phase_ = TypePhase::kFocusClick;
  timer_.Start(FROM_HERE, base::TimeDelta(), this, &CaptchaExecutor::Tick);
}

void CaptchaExecutor::BeginTyping() {
  if (finished_) {
    return;
  }
  StartTypingText(type_text_,
                  base::BindOnce(&CaptchaExecutor::AfterTyping,
                                 weak_factory_.GetWeakPtr()));
}

void CaptchaExecutor::AfterTyping() {
  if (finished_) {
    return;
  }
  typed_count_ = static_cast<int>(type_text_.size());
  if (!type_submit_selector_.empty()) {
    StartSubmitClick(type_submit_selector_, TypePhase::kSubmitClick);
    return;
  }
  FinishTyped();
}

void CaptchaExecutor::StartTypingText(const std::string& text,
                                      base::OnceClosure done) {
  typing_text_ = text;
  typing_index_ = 0;
  typing_done_ = std::move(done);
  TypeNextChar();
}

void CaptchaExecutor::TypeNextChar() {
  if (finished_) {
    return;
  }
  if (typing_index_ >= typing_text_.size()) {
    base::OnceClosure done = std::move(typing_done_);
    typing_done_ = base::OnceClosure();
    if (done) {
      std::move(done).Run();
    }
    return;
  }
  const char c = typing_text_[typing_index_++];
  if (!SendKeyPress(VkeyForChar(c), static_cast<char16_t>(c),
                    static_cast<int>(ui::DomKey::FromCharacter(
                        static_cast<uint32_t>(static_cast<unsigned char>(c)))))) {
    typing_done_ = base::OnceClosure();
    Finish("error", "execute-failed",
           "the frame widget died while typing");
    return;
  }
  typing_timer_.Start(FROM_HERE,
                      base::Milliseconds(base::RandIntInclusive(8, 25)), this,
                      &CaptchaExecutor::TypeNextChar);
}

void CaptchaExecutor::StartSubmitClick(const std::string& selector,
                                       TypePhase phase) {
  type_phase_ = phase;
  if (!frame_) {
    Finish("error", "execute-failed", "the frame died before the submit click");
    return;
  }
  frame_->ExecuteJavaScriptInIsolatedWorld(
      base::UTF8ToUTF16(
          BuildRootTargetScript(type_root_, selector, /*require_editable=*/false)),
      mojo::WrapCallbackWithDefaultInvokeIfNotRun(
          base::BindOnce(&CaptchaExecutor::OnSubmitTarget,
                         weak_factory_.GetWeakPtr()),
          base::Value()),
      kShuttleCaptchaWorldId);
}

void CaptchaExecutor::OnSubmitTarget(base::Value value) {
  if (!started_ || finished_) {
    return;
  }
  const base::DictValue* dict = value.GetIfDict();
  const bool ok = dict && dict->FindBool("ok").value_or(false);
  const std::optional<double> x = dict ? dict->FindDouble("x") : std::nullopt;
  const std::optional<double> y = dict ? dict->FindDouble("y") : std::nullopt;
  if (!ok || !x || !y || !std::isfinite(*x) || !std::isfinite(*y)) {
    const std::string* why = dict ? dict->FindString("error") : nullptr;
    Finish("error", why && !why->empty() ? *why : std::string("bad-target"),
           "the submit target could not be resolved in the root");
    return;
  }
  actions_.clear();
  action_index_ = 0;
  actions_.push_back(
      {GestureAction::Kind::kMove, *x, *y, base::TimeDelta()});
  actions_.push_back({GestureAction::Kind::kDown, *x, *y, base::TimeDelta()});
  actions_.push_back({GestureAction::Kind::kUp, *x, *y, kClickHoldMs});
  timer_.Start(FROM_HERE, base::TimeDelta(), this, &CaptchaExecutor::Tick);
}

void CaptchaExecutor::FinishTyped() {
  Finish("typed", std::string(),
         base::StrCat({"chars=", base::NumberToString(typed_count_),
                       submitted_ ? " submitted=1" : ""}));
}

void CaptchaExecutor::RunTokenFill(
    std::string_view root_selector,
    std::string_view selector,
    const std::string& token,
    std::string_view submit_selector,
    base::TimeTicks deadline,
    base::OnceCallback<void(CaptchaExecResult)> callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (started_) {
    CaptchaExecResult result;
    result.outcome = "error";
    result.reason = "execute-failed";
    result.detail = "this executor has already run";
    content::GetUIThreadTaskRunner({})->PostTask(
        FROM_HERE, base::BindOnce(std::move(callback), std::move(result)));
    return;
  }
  started_ = true;
  mode_ = Mode::kFill;
  callback_ = std::move(callback);
  type_root_ = std::string(root_selector);
  type_selector_ = std::string(selector);
  type_submit_selector_ = std::string(submit_selector);
  fill_token_ = token;
  submitted_ = false;
  type_phase_ = TypePhase::kNone;
  t0_ = base::TimeTicks::Now();
  const base::TimeTicks cap = t0_ + kMaxRunTime;
  hard_stop_ = (!deadline.is_null() && deadline < cap) ? deadline : cap;
  watchdog_.Start(FROM_HERE, hard_stop_ - t0_, this,
                  &CaptchaExecutor::OnWatchdog);
  if (cancel_before_run_) {
    Finish("error", "cancelled",
           base::StrCat({"cancelled before RunTokenFill(): ",
                         pre_cancel_reason_}));
    return;
  }
  if (!frame_ || !web_contents() || !frame_->IsRenderFrameLive()) {
    Finish("error", "execute-failed", "no live frame for this executor");
    return;
  }
  if (!deadline.is_null() && base::TimeTicks::Now() >= deadline) {
    Finish("stale", "deadline-exceeded",
           "the deadline had passed before RunTokenFill()");
    return;
  }
  frame_->ExecuteJavaScriptInIsolatedWorld(
      base::UTF8ToUTF16(
          BuildTokenFillScript(type_root_, type_selector_, fill_token_)),
      mojo::WrapCallbackWithDefaultInvokeIfNotRun(
          base::BindOnce(&CaptchaExecutor::OnTokenFillResult,
                         weak_factory_.GetWeakPtr()),
          base::Value()),
      kShuttleCaptchaWorldId);
}

void CaptchaExecutor::OnTokenFillResult(base::Value value) {
  if (!started_ || finished_) {
    return;
  }
  const base::DictValue* dict = value.GetIfDict();
  const bool ok = dict && dict->FindBool("ok").value_or(false);
  if (!ok) {
    const std::string* why = dict ? dict->FindString("error") : nullptr;
    Finish("error", why && !why->empty() ? *why : std::string("bad-target"),
           "the token target could not be written");
    return;
  }
  if (!type_submit_selector_.empty()) {
    StartSubmitClick(type_submit_selector_, TypePhase::kFillSubmit);
    return;
  }
  Finish("filled", std::string(), "token written");
}

bool CaptchaExecutor::SendKeyPress(int windows_key_code,
                                   char16_t text,
                                   int dom_key) {
  if (!frame_) {
    return false;
  }
  content::RenderWidgetHost* widget = frame_->GetRenderWidgetHost();
  if (!widget) {
    return false;
  }
  auto send = [&](blink::WebInputEvent::Type type, bool with_text) {
    input::NativeWebKeyboardEvent event(type, blink::WebInputEvent::kNoModifiers,
                                        base::TimeTicks::Now());
    event.windows_key_code = windows_key_code;
    event.native_key_code = windows_key_code;
    event.dom_key = dom_key;
    event.is_system_key = false;
    if (with_text && text) {
      // kKeyDown with a character: blink dispatches keydown, then keypress and
      // textInput from this same event (KeyboardEventManager falls through to
      // the kChar case), so no separate char event is sent (it would insert
      // the character twice).
      event.text[0] = text;
      event.text[1] = 0;
      event.unmodified_text[0] = text;
      event.unmodified_text[1] = 0;
    }
    widget->ForwardKeyboardEvent(event);
  };
  send(blink::WebInputEvent::Type::kKeyDown, /*with_text=*/true);
  send(blink::WebInputEvent::Type::kKeyUp, /*with_text=*/false);
  return true;
}

void CaptchaExecutor::AfterProgramType() {
  if (finished_) {
    return;
  }
  ++action_index_;
  if (action_index_ >= actions_.size()) {
    FinishProgramEnd();
    return;
  }
  ScheduleNextAction();
}

void CaptchaExecutor::StartGesture() {
  if (finished_) {
    return;
  }
  // move to the handle, press, hold, eased moves (12 ms apart), release at
  // the target - the Manager drag step, verbatim in event order.
  actions_.clear();
  action_index_ = 0;
  actions_.push_back({GestureAction::Kind::kMove, plan_.from_x, plan_.from_y,
                      base::TimeDelta()});
  actions_.push_back({GestureAction::Kind::kDown, plan_.from_x, plan_.from_y,
                      base::TimeDelta()});
  for (int i = 1; i <= plan_.moves; ++i) {
    const double t = EaseInOut(static_cast<double>(i) / plan_.moves);
    double x = plan_.from_x + (plan_.to_x - plan_.from_x) * t;
    double y = plan_.from_y + (plan_.to_y - plan_.from_y) * t;
    if (i == plan_.moves) {
      x = plan_.to_x;  // the last step lands exactly on the target
      y = plan_.to_y;
    }
    // The first move waits out the hold; later moves 12 ms; the release
    // follows the last move at once (Manager moveTo()/mouseReleased order).
    actions_.push_back(
        {GestureAction::Kind::kMove, x, y,
         i == 1 ? base::Milliseconds(plan_.hold_ms) : kStepDelay});
  }
  actions_.push_back({GestureAction::Kind::kUp, plan_.to_x, plan_.to_y,
                      base::TimeDelta()});
  timer_.Start(FROM_HERE, base::TimeDelta(), this, &CaptchaExecutor::Tick);
}

void CaptchaExecutor::Tick() {
  if (!started_ || finished_) {
    return;
  }
  const base::TimeTicks now = base::TimeTicks::Now();
  if (now >= hard_stop_) {
    DeadlineExceeded();
    return;
  }
  // ITEM 6: the program's verify baseline is read immediately before its first
  // press (a resume read it before the schedule instead).
  if (mode_ == Mode::kProgram && !verify_baseline_taken_ && !verify_.empty() &&
      actions_[action_index_].kind == GestureAction::Kind::kDown) {
    ReadVerifyBaseline(
        base::BindOnce(&CaptchaExecutor::Tick, weak_factory_.GetWeakPtr()));
    return;
  }
  const GestureAction action = actions_[action_index_];
  switch (action.kind) {
    case GestureAction::Kind::kMove: {
      if (!SendMouseEvent(action.kind, press_open_, action.css_x, action.css_y,
                          0)) {
        if (acted_ && mode_ == Mode::kClick) {
          // The press was delivered; the widget died before the release. The
          // page already got the click, so report it (the caller then waits on
          // a challenge that is about to retire).
          press_open_ = false;
          Finish("clicked", "frame-gone",
                 base::StrCat({"the frame widget died mid-click (events=",
                               base::NumberToString(events_sent_), ")"}));
          return;
        }
        if (acted_) {
          // The frame was replaced (cross-process navigation) mid-drag after
          // the press: stop sending, release state, and let the verdict poll
          // follow the new document (file note; finding 6).
          press_open_ = false;
          execute_ms_ = (now - press_at_).InMilliseconds();
          execute_measured_ = true;
          StartVerify();
          return;
        }
        Finish("error", "execute-failed",
               base::StrCat({"the frame widget died mid-gesture (events=",
                             base::NumberToString(events_sent_), ")"}));
        return;
      }
      break;
    }
    case GestureAction::Kind::kDown: {
      if (!SendMouseEvent(action.kind, /*button_down=*/true, action.css_x,
                          action.css_y, 1)) {
        Finish("error", "execute-failed",
               "the frame widget died before the press was delivered");
        return;
      }
      // acted=true from the first delivered mouseDown (contract).
      acted_ = true;
      press_open_ = true;
      press_at_ = base::TimeTicks::Now();
      break;
    }
    case GestureAction::Kind::kUp: {
      SendMouseEvent(action.kind, /*button_down=*/false, action.css_x,
                     action.css_y, 1);
      press_open_ = false;  // sent or not, we are past the schedule
      break;
    }
    case GestureAction::Kind::kWait: {
      // The wait was the delay before this action; nothing to send.
      break;
    }
    case GestureAction::Kind::kRead: {
      // Pause the schedule while the read runs; OnProgramRead resumes it.
      const CaptchaProgramStep& step = program_.steps[action.step];
      ReadCaptchaElements(
          frame_, program_.root_selector, step.selectors, /*all=*/true,
          base::BindOnce(&CaptchaExecutor::OnProgramRead,
                         weak_factory_.GetWeakPtr(), action.step));
      return;
    }
    case GestureAction::Kind::kPark: {
      ProgramPark(action.step);
      return;
    }
    case GestureAction::Kind::kKey: {
      const CaptchaProgramStep& step = program_.steps[action.step];
      int windows_key_code = 0;
      char16_t text = 0;
      int dom_key = 0;
      if (!NamedKeyFor(step.key, &windows_key_code, &text, &dom_key) ||
          !SendKeyPress(windows_key_code, text, dom_key)) {
        Finish("error", "execute-failed",
               "the key step could not be delivered");
        return;
      }
      break;
    }
    case GestureAction::Kind::kType: {
      const CaptchaProgramStep& step = program_.steps[action.step];
      StartTypingText(step.text,
                      base::BindOnce(&CaptchaExecutor::AfterProgramType,
                                     weak_factory_.GetWeakPtr()));
      return;
    }
  }
  ++action_index_;
  if (action_index_ >= actions_.size()) {
    // execute_ms is the gesture itself: press delivered .. release delivered
    // (header contract), not the run since Run().
    execute_ms_ = (base::TimeTicks::Now() - press_at_).InMilliseconds();
    execute_measured_ = true;
    if (mode_ == Mode::kClick) {
      // A click has no verdict to wait for: the release was delivered, which
      // is the whole result.
      Finish("clicked", std::string(),
             base::StrCat({"events=", base::NumberToString(events_sent_)}));
      return;
    }
    if (mode_ == Mode::kType) {
      if (type_phase_ == TypePhase::kFocusClick) {
        type_phase_ = TypePhase::kNone;
        BeginTyping();
        return;
      }
      if (type_phase_ == TypePhase::kSubmitClick) {
        submitted_ = true;
        type_phase_ = TypePhase::kNone;
        FinishTyped();
        return;
      }
    }
    if (mode_ == Mode::kFill) {
      if (type_phase_ == TypePhase::kFillSubmit) {
        submitted_ = true;
        type_phase_ = TypePhase::kNone;
        Finish("filled", std::string(), "token written");
        return;
      }
    }
    if (mode_ == Mode::kProgram) {
      FinishProgramEnd();
      return;
    }
    StartVerify();
    return;
  }
  const base::TimeDelta delay = actions_[action_index_].delay;
  // Never sleep past the hard stop (Manager: gap = min(delay, left())).
  const base::TimeDelta left = hard_stop_ - base::TimeTicks::Now();
  timer_.Start(FROM_HERE, std::min(delay, std::max(base::TimeDelta(), left)),
               this, &CaptchaExecutor::Tick);
}

void CaptchaExecutor::DeadlineExceeded() {
  const std::string detail =
      base::StrCat({"events=", base::NumberToString(events_sent_)});
  if (acted_) {
    // The page was touched and the schedule never reached its release:
    // Finish() releases the button, the verdict is simply unknown
    // (Manager: acted ? unconfirmed : stale, both deadline-exceeded).
    Finish("unconfirmed", "deadline-exceeded", detail);
  } else {
    Finish("stale", "deadline-exceeded", detail);
  }
}

void CaptchaExecutor::OnWatchdog() {
  if (!started_ || finished_) {
    return;
  }
  if (verify_phase_) {
    // Hard stop reached while a verdict poll was outstanding.
    Finish("unconfirmed", "verify-timeout",
           base::StrCat({"events=", base::NumberToString(events_sent_),
                         " polls=", base::NumberToString(verify_polls_),
                         " capped=1 watchdog=1"}));
    return;
  }
  DeadlineExceeded();
}

void CaptchaExecutor::OnVerifyDeadline() {
  if (!started_ || finished_ || !verify_phase_) {
    return;
  }
  // The verdict window closed while a poll reply was outstanding; the reply
  // (WrapCallbackWithDefaultInvokeIfNotRun) will arrive too late and be
  // ignored by the finished_ guard.
  Finish("unconfirmed", "verify-timeout",
         base::StrCat({"events=", base::NumberToString(events_sent_),
                       " polls=", base::NumberToString(verify_polls_),
                       " in-flight=1"}));
}

void CaptchaExecutor::StartVerify() {
  if (finished_ || verify_phase_) {
    return;
  }
  timer_.Stop();
  have_verify_ = !verify_.empty();
  if (!have_verify_) {
    Finish("unconfirmed", "no-verify",
           base::StrCat({"events=", base::NumberToString(events_sent_)}));
    return;
  }
  if (!verify_baseline_taken_ || verify_baseline_failed_) {
    // Without a trustworthy baseline no predicate can be judged: never guess a
    // verdict (ITEM 2), and never answer rejected from an un-based condition.
    Finish("unconfirmed", "verify-baseline-failed",
           base::StrCat({"events=", base::NumberToString(events_sent_),
                         " baseline=",
                         verify_baseline_taken_ ? "failed" : "missing"}));
    return;
  }
  const size_t total = verify_.success.size() + verify_.failure.size();
  if (verify_inert_ >= total) {
    // Every condition was already satisfied at the press: none of them can
    // produce a verdict for this attempt.
    Finish("unconfirmed", "verify-ambiguous",
           base::StrCat({"events=", base::NumberToString(events_sent_),
                         " baseline-true=", base::NumberToString(verify_inert_),
                         "/", base::NumberToString(total)}));
    return;
  }
  // The verdict window: min(caller's verify_timeout, remaining hard cap).
  verify_phase_ = true;
  verify_end_ = std::min(base::TimeTicks::Now() +
                             std::max(base::TimeDelta(), verify_timeout_),
                         hard_stop_);
  verify_deadline_.Start(FROM_HERE, verify_end_ - base::TimeTicks::Now(), this,
                         &CaptchaExecutor::OnVerifyDeadline);
  PollVerify();
}

void CaptchaExecutor::PollVerify() {
  if (!started_ || finished_) {
    return;
  }
  const base::TimeTicks now = base::TimeTicks::Now();
  // Manager polls in a do-while: the verdict is read at least once even with
  // a zero window, and the expiry is decided after that read.
  if (now >= verify_end_ && verify_first_poll_done_) {
    const bool capped = verify_end_ >= hard_stop_;
    Finish("unconfirmed", "verify-timeout",
           base::StrCat({"events=", base::NumberToString(events_sent_),
                         " polls=", base::NumberToString(verify_polls_),
                         " baseline-true=", base::NumberToString(verify_inert_),
                         "/", base::NumberToString(verify_.success.size() +
                                                   verify_.failure.size()),
                         capped ? " capped=1" : ""}));
    return;
  }
  if (!frame_) {
    // The acting frame was replaced by a navigation: re-find the node's
    // current RFH and keep polling it (the verdict script needs no
    // coordinates; the gesture is over). A node with no live RFH yet waits
    // for RenderFrameHostChanged or the next poll; kMaxVerifyErrors misses
    // end the run like a page that cannot be read.
    content::WebContents* wc = web_contents();
    content::RenderFrameHost* replacement =
        (wc && frame_node_id_)
            ? wc->UnsafeFindFrameByFrameTreeNodeId(frame_node_id_)
            : nullptr;
    if (replacement && replacement->IsActive() &&
        replacement->IsRenderFrameLive()) {
      // RenderFrameHost::IsActive() is the documented-safe liveness guard
      // (render_frame_host.h:807-822); ExecuteJavaScriptInIsolatedWorld
      // CHECKs a committed frame (render_frame_host_impl.cc AssertFrameWas-
      // Committed), so never adopt a speculative/pending-commit/BFCached host.
      frame_ = replacement;
      frame_misses_ = 0;
      // Coordinates for further input are not needed any more (the press was
      // already released or died with its widget); do not trust the stale
      // mapping for anything beyond that.
      offset_ready_ = false;
    } else if (++frame_misses_ >= kMaxVerifyErrors) {
      Finish("error", "execute-failed",
             base::StrCat({"the frame could not be re-found after its "
                           "deletion (misses=",
                           base::NumberToString(frame_misses_),
                           ", polls=", base::NumberToString(verify_polls_),
                           ")"}));
      return;
    } else {
      ScheduleNextPoll();  // wait for the swap to land
      return;
    }
  }
  verify_first_poll_done_ = true;
  frame_->ExecuteJavaScriptInIsolatedWorld(
      base::UTF8ToUTF16(BuildVerifyScript(verify_)),
      mojo::WrapCallbackWithDefaultInvokeIfNotRun(
          base::BindOnce(&CaptchaExecutor::OnVerifyResult,
                         weak_factory_.GetWeakPtr()),
          base::Value()),
      kShuttleCaptchaWorldId);
}

void CaptchaExecutor::ScheduleNextPoll() {
  // <=250 ms ticks (Manager DEFAULT_VERIFY_POLL_MS = 200), never past the
  // verdict window; the next PollVerify turns an expiry into the final
  // unconfirmed/verify-timeout answer.
  const base::TimeDelta gap =
      std::min(kVerifyPoll, verify_end_ - base::TimeTicks::Now());
  timer_.Start(FROM_HERE, std::max(base::TimeDelta(), gap), this,
               &CaptchaExecutor::PollVerify);
}

void CaptchaExecutor::OnVerifyResult(base::Value value) {
  if (!started_ || finished_) {
    return;
  }
  const base::DictValue* dict = value.GetIfDict();
  const bool ok = dict && dict->FindBool("ok").value_or(false);
  std::vector<std::string> success;
  std::vector<std::string> failure;
  if (!ok ||
      !ParsePredicateAnswers(dict->FindList("success"), verify_.success.size(),
                             &success) ||
      !ParsePredicateAnswers(dict->FindList("failure"), verify_.failure.size(),
                             &failure)) {
    // A failed read: a navigation may cost one, a dead frame costs three
    // (Manager MAX_VERIFY_ERRORS). The next poll is scheduled regardless;
    // PollVerify re-resolves a replaced frame, the watchdog ends the run if
    // nothing ever replies.
    if (++verify_errors_ >= kMaxVerifyErrors) {
      Finish("error", "execute-failed",
             base::StrCat({"the page could not be read for the verdict (",
                           base::NumberToString(verify_errors_),
                           " consecutive reads failed; polls=",
                           base::NumberToString(verify_polls_), ")"}));
      return;
    }
    ScheduleNextPoll();
    return;
  }
  verify_errors_ = 0;
  ++verify_polls_;
  const std::string text =
      dict->FindString("text") ? *dict->FindString("text") : std::string();
  // The origin only: the full URL stays in the page (see BuildVerifyScript).
  const std::string href =
      dict->FindString("href") ? *dict->FindString("href") : std::string();
  const size_t total = verify_.success.size() + verify_.failure.size();
  const std::string counts =
      base::StrCat({"events=", base::NumberToString(events_sent_),
                    " polls=", base::NumberToString(verify_polls_),
                    " baseline-true=", base::NumberToString(verify_inert_), "/",
                    base::NumberToString(total), " href=", href});
  // Failure is checked FIRST: a page reporting both has not been passed. Only
  // a predicate that was false at the baseline can fire (ITEM 2).
  bool rejected = false;
  for (size_t i = 0; i < verify_.failure.size(); ++i) {
    if (PredicateInert(verify_.failure[i].kind, verify_baseline_failure_[i])) {
      continue;
    }
    if (PredicateTrue(verify_.failure[i].kind, verify_baseline_failure_[i],
                      failure[i])) {
      rejected = true;
      break;
    }
  }
  if (rejected) {
    Finish("rejected", "verify-failure",
           base::StrCat({counts, MentionsExpiry(text)
                                     ? " page-reported-expiry=1"
                                     : ""}));
    return;
  }
  bool verified = false;
  for (size_t i = 0; i < verify_.success.size(); ++i) {
    if (PredicateInert(verify_.success[i].kind, verify_baseline_success_[i])) {
      continue;
    }
    if (PredicateTrue(verify_.success[i].kind, verify_baseline_success_[i],
                      success[i])) {
      verified = true;
      break;
    }
  }
  if (verified) {
    Finish("verified", "", counts);
    return;
  }
  ScheduleNextPoll();
}

bool CaptchaExecutor::SendMouseEvent(GestureAction::Kind kind,
                                     bool button_down,
                                     double css_x,
                                     double css_y,
                                     int click_count) {
  if (!frame_ || !offset_ready_) {
    return false;
  }
  content::RenderWidgetHost* widget = frame_->GetRenderWidgetHost();
  if (!widget) {
    return false;
  }
  blink::WebInputEvent::Type type = blink::WebInputEvent::Type::kMouseMove;
  if (kind == GestureAction::Kind::kDown) {
    type = blink::WebInputEvent::Type::kMouseDown;
  } else if (kind == GestureAction::Kind::kUp) {
    type = blink::WebInputEvent::Type::kMouseUp;
  }
  blink::WebMouseEvent event(type, blink::WebInputEvent::kNoModifiers,
                             base::TimeTicks::Now());
  // `button` and the buttons modifier are separate states (file note): the
  // release must carry kLeft or blink suppresses it as
  // kHandledSuppressed (event_handler.cc:1269-1270); only the modifier is
  // cleared for the release.
  const bool carries_left = button_down || kind == GestureAction::Kind::kUp;
  event.button = carries_left ? blink::WebMouseEvent::Button::kLeft
                              : blink::WebMouseEvent::Button::kNoButton;
  if (button_down) {
    event.SetModifiers(blink::WebInputEvent::kLeftButtonDown);
  }
  event.click_count = click_count;
  const double scale = widget_scale_ > 0 ? widget_scale_ : 1.0;
  const gfx::PointF in_widget((css_x + offset_x_) * scale,
                              (css_y + offset_y_) * scale);
  event.SetPositionInWidget(in_widget);
  // Screen position = widget position + the target view's origin on screen,
  // the real-input convention (DevTools' ConvertWidgetPointToScreenPoint,
  // input_handler.cc:635-642). This is what puts a browser-chrome offset
  // between screenX and clientX, which an all-zero screen position would
  // betray as automation.
  gfx::PointF in_screen = in_widget;
  if (content::RenderWidgetHostView* view = widget->GetView()) {
    const gfx::Rect bounds = view->GetViewBounds();  // screen DIP
    in_screen = gfx::PointF(in_widget.x() + bounds.x(),
                            in_widget.y() + bounds.y());
  }
  event.SetPositionInScreen(in_screen);
  event.force = 0.0f;  // like CDP-injected mouse events (input_handler.cc:509)
  if (kind == GestureAction::Kind::kDown) {
    widget->SetShuttleDragArmed(true);
  }
  widget->ForwardMouseEvent(event);
  last_x_ = css_x;
  last_y_ = css_y;
  ++events_sent_;
  return true;
}

void CaptchaExecutor::ReleasePressed() {
  if (!press_open_) {
    return;
  }
  press_open_ = false;
  if (!frame_) {
    return;  // the widget died with the button state
  }
  // Manager retries a lost CDP release once; ForwardMouseEvent is a
  // synchronous browser->widget hand-off with no failure path to retry on,
  // so one release at the last position is the complete equivalent. The
  // release carries button=kLeft (see SendMouseEvent).
  SendMouseEvent(GestureAction::Kind::kUp, /*button_down=*/false, last_x_,
                 last_y_, 1);
}

void CaptchaExecutor::Finish(const std::string& outcome,
                             const std::string& reason,
                             const std::string& detail) {
  if (finished_) {
    return;
  }
  finished_ = true;
  timer_.Stop();
  watchdog_.Stop();
  typing_timer_.Stop();
  verify_deadline_.Stop();
  // The guarantee, whatever path leaves this run: no button of ours stays
  // down (contract §2: the button is ALWAYS released).
  ReleasePressed();
  if (frame_) {
    if (content::RenderWidgetHost* widget = frame_->GetRenderWidgetHost()) {
      widget->SetShuttleDragArmed(false);
    }
  }

  CaptchaExecResult result;
  result.outcome = outcome;
  result.acted = acted_;
  // verified is true ONLY for outcome "verified" (contract §2).
  result.verified = outcome == "verified";
  result.reason = reason;
  // execute_ms covers press..release (or press..finish when the schedule was
  // cut short after the press); a run that never pressed reports 0.
  if (acted_ && !execute_measured_) {
    execute_ms_ = (base::TimeTicks::Now() - press_at_).InMilliseconds();
    execute_measured_ = true;
  }
  result.execute_ms = execute_ms_;
  result.detail = detail;
  if (mode_ == Mode::kProgram) {
    // The audit ring's step count covers verdicts and errors too (a park
    // result sets its own).
    result.program_steps = static_cast<int>(program_.steps.size());
    result.program_box_min_x = program_box_min_x_;
    result.program_box_min_y = program_box_min_y_;
    result.program_box_max_x = program_box_max_x_;
    result.program_box_max_y = program_box_max_y_;
  }
  if (mode_ == Mode::kType) {
    result.typed_chars = typed_count_;
    result.submitted = submitted_;
  }
  if (mode_ == Mode::kFill) {
    result.submitted = submitted_;
  }

  // Posted, never inline: an observer notification / dropped-mojo-callback
  // teardown must not run caller code inside it (the reply arrives as a
  // default-injected null during RenderFrameHost::TearDownMojoConnection,
  // right after this notification).
  pending_result_ = std::move(result);
  PostPendingResult();
}

void CaptchaExecutor::PostPendingResult() {
  has_pending_result_ = true;
  content::GetUIThreadTaskRunner({})->PostTask(
      FROM_HERE, base::BindOnce(&CaptchaExecutor::DeliverResult,
                                weak_factory_.GetWeakPtr()));
}

void CaptchaExecutor::DeliverResult() {
  if (!has_pending_result_) {
    return;  // the destructor already dropped it
  }
  has_pending_result_ = false;
  if (!callback_) {
    // A parked crawl has no caller waiting (its park report was already
    // delivered, and the registry ends the session through Cancel): the run
    // just ends. Nothing to answer.
    return;
  }
  base::OnceCallback<void(CaptchaExecResult)> callback = std::move(callback_);
  callback_ = base::OnceCallback<void(CaptchaExecResult)>();
  CaptchaExecResult result = std::move(pending_result_);
  std::move(callback).Run(std::move(result));
}

void CaptchaExecutor::Cancel(const std::string& reason) {
  if (!started_) {
    // No Run() yet: remember it, the next Run() answers error/cancelled and
    // touches nothing (running Finish() here would run a null callback_).
    cancel_before_run_ = true;
    pre_cancel_reason_ = reason;
    return;
  }
  if (finished_) {
    return;
  }
  timer_.Stop();
  watchdog_.Stop();
  verify_deadline_.Stop();
  ReleasePressed();
  const std::string detail =
      base::StrCat({"caller cancel: ", reason,
                    " events=", base::NumberToString(events_sent_)});
  // Manager: acted + abort -> unconfirmed/cancelled; untouched ->
  // error/cancelled.
  if (acted_) {
    Finish("unconfirmed", "cancelled", detail);
  } else {
    Finish("error", "cancelled", detail);
  }
}

void CaptchaExecutor::RenderFrameDeleted(
    content::RenderFrameHost* render_frame_host) {
  if (render_frame_host != frame_) {
    return;
  }
  // Always clear: a frame may die between construction and Run(), and a
  // dangling raw_ptr would make Run() unsafe later.
  frame_ = nullptr;
  if (!started_ || finished_) {
    return;  // no callback to run yet; a finished run is already reported
  }
  if (crawl_parked_) {
    // A parked crawl has no verdict to read: the press died with the widget.
    // The registry's safety timer ends the session (Cancel/release) and the
    // next finish call reports the failure.
    press_open_ = false;
    return;
  }
  if (mode_ == Mode::kProgram && program_parked_) {
    // Same for a parked program: the registry's 30 s safety ends the session.
    press_open_ = false;
    return;
  }
  if (mode_ == Mode::kClick) {
    // A click has no verdict either: both states end the run here, and the
    // press (if any) died with the widget.
    press_open_ = false;
    Finish(acted_ ? "clicked" : "error",
           acted_ ? "frame-gone" : "execute-failed",
           base::StrCat({"the frame was deleted during the click (acted=",
                         acted_ ? "1" : "0", ", events=",
                         base::NumberToString(events_sent_), ")"}));
    return;
  }
  if (!acted_) {
    // Nothing reached the page: the widget is gone, its button state died
    // with it, there is nothing to release and nothing to verify.
    Finish("error", "execute-failed",
           base::StrCat({"the frame was deleted mid-run (acted=0, events=",
                         base::NumberToString(events_sent_), ")"}));
    return;
  }
  // acted already: the solve may have navigated the frame. Wait for the
  // replacement RFH of the same FrameTreeNode; PollVerify re-resolves and the
  // verify deadline bounds the wait.
  press_open_ = false;  // the old widget (and its press state) is gone
  if (!verify_phase_) {
    // Deleted between the press and the gesture's end: stop the schedule and
    // judge the new document instead.
    if (!execute_measured_) {
      execute_ms_ = (base::TimeTicks::Now() - press_at_).InMilliseconds();
      execute_measured_ = true;
    }
    StartVerify();
  }
}

void CaptchaExecutor::RenderFrameHostChanged(
    content::RenderFrameHost* old_host,
    content::RenderFrameHost* new_host) {
  if (finished_ || old_host != frame_) {
    return;
  }
  if (!acted_) {
    RenderFrameDeleted(old_host);
    return;
  }
  if (new_host && new_host->IsActive() && new_host->IsRenderFrameLive()) {
    frame_ = new_host;
    frame_node_id_ = new_host->GetFrameTreeNodeId();
    // The new document may have committed while a poll was outstanding; the
    // mapping of the OLD document no longer addresses anything (input is
    // already done in this phase), so do not trust it again.
    offset_ready_ = false;
    press_open_ = false;
    return;
  }
  RenderFrameDeleted(old_host);
}

void CaptchaExecutor::WebContentsDestroyed() {
  frame_ = nullptr;  // always clear: may fire between construction and Run()
  if (!started_ || finished_) {
    return;
  }
  Finish(acted_ ? "unconfirmed" : "error", "tab-closed",
         base::StrCat({"the tab closed mid-run (events=",
                       base::NumberToString(events_sent_), ")"}));
}

}  // namespace shuttle
