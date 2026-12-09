// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_SHUTTLE_CAPTCHA_COLLECTOR_H_
#define CHROME_BROWSER_SHUTTLE_CAPTCHA_COLLECTOR_H_

#include <map>
#include <optional>
#include <string>
#include <vector>

#include "base/functional/callback.h"
#include "base/types/expected.h"
#include "base/values.h"

namespace content {
class RenderFrameHost;
class WebContents;
}  // namespace content

namespace shuttle {

// Reads one puzzle-slide challenge out of a frame WITHOUT DevTools/CDP: the
// page scripts run through content::RenderFrameHost::ExecuteJavaScriptInIso-
// latedWorld (synchronous IIFEs; that API does not await promises) and the
// image fallback is a browser-side content::RenderWidgetHostView::CopyFrom-
// Surface of the element's own box, PNG-encoded with gfx::PNGCodec. Behaviour
// mirrors shuttle-manager captcha/collector.js; the reason slugs and the state
// digest follow the shared contract (captcha-contract.md §2).
//
// Selectors are DATA: every selector reaches the page only as a JSON string
// literal (base::GetQuotedJSONString) handed to querySelector inside a
// try/catch, never concatenated as code.

// One role of the rule's role map (ITEM 3), flattened for the collector:
// `control` roles are geometry-only for freshness and excluded from the state
// digest; `all` roles are groups (every match measured, union box).
struct CaptchaRoleBinding {
  std::string name;
  std::string selector;
  bool required = false;
  bool control = false;
  bool all = false;
};

// A rule's role -> CSS selector map (contract §1 `binding` / `roles`, plus the
// `detect` root so geometry can be reported for the widget container). Empty
// string = the role is not bound. `roles` is authoritative; `binding` is the
// puzzle-slide alias the registry expands into it.
struct CaptchaBindingSpec {
  CaptchaBindingSpec();
  CaptchaBindingSpec(const CaptchaBindingSpec&);
  CaptchaBindingSpec& operator=(const CaptchaBindingSpec&);
  CaptchaBindingSpec(CaptchaBindingSpec&&);
  CaptchaBindingSpec& operator=(CaptchaBindingSpec&&);
  ~CaptchaBindingSpec();
  std::string root;
  std::string background;
  std::string piece;
  std::string handle;
  std::string track;
  std::string instruction;
  std::vector<CaptchaRoleBinding> roles;
};

// One role's picture. `source` records where it came from:
// "img" | "canvas" | "background" | "screenshot".
struct CaptchaImage {
  CaptchaImage();
  CaptchaImage(const CaptchaImage&);
  CaptchaImage& operator=(const CaptchaImage&);
  CaptchaImage(CaptchaImage&&);
  CaptchaImage& operator=(CaptchaImage&&);
  ~CaptchaImage();
  std::string mime;
  std::string b64;
  int width = 0;
  int height = 0;
  std::string source;
};

// One role's box, CSS px in the frame's viewport at capture time.
struct CaptchaBox {
  double x = 0;
  double y = 0;
  double width = 0;
  double height = 0;
};

// Everything one collect read out of the page. `digest` is a hex sha256 over
// the per-role {image bytes digest, rounded geometry} ingredients, computed
// exactly like Manager collector.js digestRoles() (with `src` pinned to null,
// see captcha_collector.cc; the value is INTERNAL ONLY and never leaves
// Shuttle on the wire).
struct CollectedChallenge {
  CollectedChallenge();
  CollectedChallenge(const CollectedChallenge&);
  CollectedChallenge& operator=(const CollectedChallenge&);
  CollectedChallenge(CollectedChallenge&&);
  CollectedChallenge& operator=(CollectedChallenge&&);
  ~CollectedChallenge();
  std::map<std::string, CaptchaImage> images;
  std::map<std::string, CaptchaBox> geometry;
  std::optional<std::string> instruction;
  std::string digest;
  // The frame viewport at capture (CSS px): the root-sanity check re-runs at
  // every challenge tool call with these, without a new page read.
  int viewport_width = 0;
  int viewport_height = 0;
};

enum class CollectError {
  kCaptureFailed,  // required role missing/hidden/unreadable, or no layout
  kBadSelector,    // a selector threw in querySelector (not valid CSS)
  kFrameGone,      // the frame or its tab died mid-capture
  // read-captcha-elements / capture-captcha-elements caps (ITEM 4/5)
  kTooManyElements,  // more matches than the caller may capture at once
  kElementTooLarge,  // a box or the call exceeds the size cap
};

using CollectCallback =
    base::OnceCallback<void(base::expected<CollectedChallenge, CollectError>)>;

// Reads the challenge from `frame` (a live, committed frame; UI thread). One
// scrollIntoView pass, then all role boxes measured at that single scroll
// position. `callback` always runs exactly once, asynchronously on the UI
// task runner (never inline, so a frame-death teardown cannot be re-entered),
// and the session has an overall 10 s deadline that answers kCaptureFailed
// when the page or Viz stops replying (a hidden/occluded tab commonly times
// out in CopyFromSurface - that path is also kCaptureFailed; there is no
// detail channel in the enum, see .cc).
void CollectChallenge(content::RenderFrameHost* frame,
                      const CaptchaBindingSpec& binding,
                      CollectCallback callback);

struct RecheckResult {
  bool fresh = false;
  // "" when fresh; otherwise the first failing reason, in the fixed order
  // bad-selector -> missing -> hidden -> moved -> image-changed
  // ("frame-gone" when the frame or tab dies mid-recheck).
  std::string reason;
  // Metadata only, populated exclusively by diagnostic mode. No image data,
  // hashes, selectors or page-provided strings are exposed.
  base::DictValue diagnostic;
};

// Is the challenge still what the page shows? Cheap re-read: no scroll, the
// geometry compared with a 1 CSS px tolerance, each captured PUZZLE role's
// picture re-read and hashed like the collector does: a role stored as
// "screenshot" is re-shot through CopyFromSurface, every other source is
// re-read in-page only (the two capture paths are never compared against
// each other). The control affordances (handle, track) animate on their own,
// so they are checked by selector/presence/visibility/geometry only - their
// encoded bytes are never compared, in production or diagnostic mode.
// On any difference the first failing reason wins, in the fixed
// order bad-selector -> missing -> hidden -> moved -> image-changed; a dead
// frame reports "frame-gone". A session that stops replying hits an overall
// 10 s deadline and answers "image-changed" while the frame is alive
// (Manager: "a plan is never trusted on doubt"), "frame-gone" when it is
// not. `callback` always runs exactly once, asynchronously on the UI task
// runner (never inline, so a frame-death teardown cannot be re-entered).
// `diagnostic` retains metadata for every captured role instead of stopping
// at the first mismatch. It uses the same reads/deadline, without collection,
// input or scrolling. Encoded-byte equality is null for the control roles
// (they were not compared); decoded-pixel comparison is deliberately
// unavailable.
void RecheckChallenge(content::RenderFrameHost* frame,
                      const CaptchaBindingSpec& binding,
                      const CollectedChallenge& collected,
                      base::OnceCallback<void(RecheckResult)> callback,
                      bool diagnostic = false);

// --- Element reads and captures (ITEM 4 / ITEM 5) ---------------------------

// One matched element of one selector, NUMBERS ONLY (no text, attributes, src
// or HTML ever crosses this boundary): `selector_index`/`index` locate the
// match, `count` is how many the selector matched, `canvas_hash` is a short
// bounded canvas signature (empty for non-canvases) and `img_src_len` the
// image source length (0 for non-images).
struct CaptchaElementRef {
  CaptchaElementRef();
  CaptchaElementRef(const CaptchaElementRef&);
  CaptchaElementRef& operator=(const CaptchaElementRef&);
  CaptchaElementRef(CaptchaElementRef&&);
  CaptchaElementRef& operator=(CaptchaElementRef&&);
  ~CaptchaElementRef();
  int selector_index = 0;
  int index = 0;
  int count = 0;
  CaptchaBox box;
  double angle_deg = 0.0;  // from the computed transform matrix
  bool visible = false;
  std::string canvas_hash;
  int img_src_len = 0;
};

// Root-scoped element read: `root_selector`'s matches only (root.querySelector-
// All inside the frame, never document). `all` enumerates every match, else only
// index 0 of each selector. Answers kBadSelector when a selector throws and
// kFrameGone when the frame dies.
using ReadElementsCallback = base::OnceCallback<void(
    base::expected<std::vector<CaptchaElementRef>, CollectError>)>;
void ReadCaptchaElements(content::RenderFrameHost* frame,
                         const std::string& root_selector,
                         const std::vector<std::string>& selectors,
                         bool all,
                         ReadElementsCallback callback);

// One captured element picture (the only place element bytes leave the
// browser, like get-captcha-challenge).
struct CaptchaElementImage {
  CaptchaElementImage();
  CaptchaElementImage(const CaptchaElementImage&);
  CaptchaElementImage& operator=(const CaptchaElementImage&);
  CaptchaElementImage(CaptchaElementImage&&);
  CaptchaElementImage& operator=(CaptchaElementImage&&);
  ~CaptchaElementImage();
  int selector_index = 0;
  int index = 0;
  std::string mime;
  std::string b64;
  int width = 0;
  int height = 0;
  std::string source;  // "img" | "canvas" | "screenshot"
};

// Captures at most kMaxCaptchaCaptureElements matched elements of `selectors`
// (root-scoped), rendered (CopyFromSurface of the box) or from their own source
// bytes (canvas/img), validating every decoded PNG against the 2 MB per-image
// and 8 MB per-call caps. Refuses kTooManyElements above the element cap and
// kElementTooLarge for a box over 1024x1024 CSS px (or dpr > 2).
inline constexpr int kMaxCaptchaCaptureElements = 8;
inline constexpr int kMaxCaptchaCapturePx = 1024;
inline constexpr size_t kMaxCaptchaCaptureImageBytes = 2 * 1024 * 1024;
inline constexpr size_t kMaxCaptchaCaptureCallBytes = 8 * 1024 * 1024;
using CaptureElementsCallback = base::OnceCallback<void(
    base::expected<std::vector<CaptchaElementImage>, CollectError>)>;
void CaptureCaptchaElements(content::RenderFrameHost* frame,
                            const std::string& root_selector,
                            const std::vector<std::string>& selectors,
                            const std::string& mode,
                            CaptureElementsCallback callback);

// Read-only widget discovery (discover-captcha-widget): runs a reconnaissance
// script in the tab's main frame and every live child frame it can reach, and
// answers the JSON array of frames `[{origin, candidates:[{index, selector,
// box:{x,y,w,h}, score, elements:[{role, selector, tag, kind, box, cursor?,
// draggable?}]}]}]` - numbers, selectors and short tokens only (never text,
// HTML, src, attributes or URLs beyond the origin). No input, no events, no
// status change. `callback` always runs exactly once, posted, with a 10 s
// overall deadline.
using DiscoverCallback = base::OnceCallback<void(base::ListValue frames)>;
void DiscoverCaptchaWidgets(content::WebContents* contents,
                            int max_candidates,
                            DiscoverCallback callback);

}  // namespace shuttle

#endif  // CHROME_BROWSER_SHUTTLE_CAPTCHA_COLLECTOR_H_
