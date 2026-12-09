// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_SHUTTLE_CAPTCHA_EXECUTOR_H_
#define CHROME_BROWSER_SHUTTLE_CAPTCHA_EXECUTOR_H_

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "base/functional/callback.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "base/values.h"
#include "chrome/browser/shuttle/captcha_collector.h"
#include "chrome/browser/shuttle/captcha_rules.h"
#include "base/types/expected.h"
#include "content/public/browser/frame_tree_node_id.h"
#include "content/public/browser/web_contents_observer.h"

namespace content {
class RenderFrameHost;
class WebContents;
}  // namespace content

namespace shuttle {

// Drives one puzzle-slide drag with TRUSTED input and no DevTools: the mouse
// events are blink::WebMouseEvent objects delivered through
// content::RenderWidgetHost::ForwardMouseEvent on the frame's widget host
// (the same mechanism content/browser/devtools/protocol/input_handler.cc
// uses, minus the CDP plumbing and minus the kFromDebugger modifier). The
// verdict is read by synchronous page scripts through
// RenderFrameHost::ExecuteJavaScriptInIsolatedWorld. Behaviour mirrors
// shuttle-manager captcha/executor.js; outcomes and reason slugs follow
// captcha-contract.md §2.
//
// The caller owns the object (UI thread). The Run() callback runs at most
// once and is posted to the UI task runner (never run inline), so a
// frame-deletion teardown cannot be re-entered through it; the destructor
// never runs it. The mouse button is ALWAYS released before the result is
// reported and on every early exit (error, Cancel(), deadline, frame death);
// in the destructor a still-open press is released best-effort if the widget
// is still reachable.
//
// Release events MUST carry button = kLeft: blink suppresses a mouse release
// whose button is kNoButton outright (EventHandler::HandleMouseReleaseEvent,
// third_party/blink/renderer/core/input/event_handler.cc:1269-1270, returns
// kHandledSuppressed), so no mouseup/pointerup would ever reach the page.
// The DOM `buttons` state is the modifier bit instead: kLeftButtonDown on the
// press and on dragged moves, cleared on the release (matching
// content/browser/devtools/protocol/input_handler.cc, which sets
// mouse_event->button = event_button for every CDP mouse event including
// mouseReleased with button "left", input_handler.cc:506/2040).
//
// Caveat: ForwardMouseEvent is a fire-and-forget IPC. If the widget drops an
// event (suspended/hidden renderer, discarded frame), the executor cannot
// detect it: `events` in `detail` counts sends, not deliveries, and a
// "verified" verdict can only be true when the page itself reported it.
//
// Crawl mode (sample-captcha-trajectory / finish-captcha-crawl). Run() cannot
// express "press, sample, keep the button down, decide later": one slide plan
// moves straight to one target and releases. Crawl mode reuses the same
// trusted-input path (widget offset/zoom mapping, press bookkeeping, frame
// survival, the release guarantee) and splits the gesture in two calls:
//   1. RunCrawl() presses at the handle centre, settles, reads the piece, then
//      moves in step_px increments up to limit_px, reading the piece after
//      every step, and reports outcome "parked" with the button STILL DOWN;
//   2. FinishCrawl() (or Cancel()) ends the run: two shrinking swing passes
//      around the target, a +3 px overshoot back to it, a 900..1600 ms pause,
//      then the release and the ordinary verdict wait of Run().
// While parked no caller is waiting (the sampling result was already
// delivered), so a run that ends without a FinishCrawl caller reports nothing:
// the registry owns the abandoned-press timeout and drives Cancel().
//
// Click mode (reset-captcha-challenge) is the third gesture: one move, press
// and release on a selector's element centre (no drag, no verdict), with the
// same mapping and release guarantee as the others.
//
// Program mode (run-captcha-gesture / continue-captcha-gesture, ITEM 6) plays a
// whole trusted-input program: the anchor and root rects are read first, every
// point is anchor-centre + (x, y) and must fall inside the root + 16 px (a point
// outside is refused with no input, never clamped), then the steps run through
// the same Tick schedule with kWait/kRead/kPark actions. `park` leaves the
// button down and reports "parked" with the numeric read steps; ContinueProgram
// plays the remaining steps, takes a fresh verify baseline immediately before
// the resume, releases and runs the ordinary verdict wait.

// One verdict predicate. Values are data (selectors/text/URL substrings reach
// the page only as JSON string literals):
//   kAppear          a selector's element is visible;
//   kDisappear       a selector's element is gone or invisible;
//   kTextAppears     the page text contains it (case/space-insensitive);
//   kUrlContains     the current URL contains it;
//   kUrlChanged      the URL differs from the baseline;
//   kContentChanged  the content signature of the selector's element differs
//                    from the baseline (canvas/img/other: see the .cc).
enum class CaptchaPredicateKind {
  kAppear,
  kDisappear,
  kTextAppears,
  kUrlContains,
  kUrlChanged,
  kContentChanged
};

struct CaptchaVerifyPredicate {
  CaptchaPredicateKind kind = CaptchaPredicateKind::kAppear;
  std::string value;
};

// A verdict predicate spec: the two predicate lists plus the rule's role map
// (role name -> selector), which resolves a kContentChanged predicate's value
// (ITEM 3 point 5: the predicate names a role, the map finds its selector).
//
// TRANSITION semantics (ITEM 2): the baseline is read just before the
// gesture's first press; a predicate already true at the baseline is INERT for
// that attempt (reported as "baseline-true", it can never produce a verdict).
// A spec whose predicates are all inert answers unconfirmed/verify-ambiguous,
// never rejected. An empty spec means "no verify": unconfirmed/no-verify, as
// before. The wire's `success`/`failure` markers stay the aliases (selector ->
// appear, text -> textAppears, url -> urlContains).
struct CaptchaVerifySpec {
  CaptchaVerifySpec();
  CaptchaVerifySpec(const CaptchaVerifySpec&);
  CaptchaVerifySpec& operator=(const CaptchaVerifySpec&);
  CaptchaVerifySpec(CaptchaVerifySpec&&);
  CaptchaVerifySpec& operator=(CaptchaVerifySpec&&);
  ~CaptchaVerifySpec();
  std::vector<CaptchaVerifyPredicate> success;
  std::vector<CaptchaVerifyPredicate> failure;
  std::map<std::string, std::string> role_selectors;
  bool empty() const { return success.empty() && failure.empty(); }
};

// One slide gesture, CSS px in the FRAME's viewport (the coordinate space of
// CollectedChallenge geometry; the executor maps it to the widget's space).
struct CaptchaSlidePlan {
  double from_x = 0;
  double from_y = 0;
  double to_x = 0;
  double to_y = 0;
  int moves = 14;    // mouseMoved events between press and release
  int hold_ms = 120;  // held-down pause after the press, before the motion
};

// One crawl sample: the piece read after a step while the button is held
// (sample-captcha-trajectory).
struct CaptchaCrawlSample {
  double px = 0;            // slider travel from the press point, CSS px
  double center_x = 0;      // piece centre, frame viewport CSS px
  double center_y = 0;
  double rotation_deg = 0;  // inline rotate(), 0 when the style has none
};

// The crawl plan: press at the handle centre, then step the slider right in
// `step_px` increments up to `limit_px`, reading the piece after every step.
// The button stays DOWN at the end ("parked"): the caller decides where to
// release it (FinishCrawl) or abandons the session (Cancel / deadline / tab
// death, all of which release it).
struct CaptchaCrawlPlan {
  double from_x = 0;
  double from_y = 0;
  double limit_px = 0;      // last slider displacement, CSS px
  double step_px = 3;
  int hold_ms = 150;        // settle after the press, before the origin read
  int step_delay_ms = 20;   // settle after each step, before the piece read
  std::string piece_selector;  // data: reaches the page as a JSON literal
  // Optional early stop (sample-captcha-trajectory stopProportion), the vendor
  // flow: -1 sweeps to limit_px; 0..1 parks 15 px past the first sample whose
  // piece proportionX reaches it. The proportion needs the background box
  // (frame viewport CSS px); width <= 0 disables the early stop.
  double stop_proportion = -1;
  double background_x = 0;
  double background_width = 0;
};

// The hard bound of one crawl session: `limit_px / step_px + 1` reads must fit
// it (a plan that would need more is refused before any input), and the
// sample tool's reply never carries more entries than this.
inline constexpr int kMaxCaptchaCrawlSamples = 1024;

// One trusted-input program (ITEM 6): the anchor whose rect centre the step
// coordinates are relative to, the challenge root that bounds every point, and
// the steps themselves (captcha_rules).
struct CaptchaGestureProgram {
  CaptchaGestureProgram();
  CaptchaGestureProgram(const CaptchaGestureProgram&);
  CaptchaGestureProgram& operator=(const CaptchaGestureProgram&);
  CaptchaGestureProgram(CaptchaGestureProgram&&);
  CaptchaGestureProgram& operator=(CaptchaGestureProgram&&);
  ~CaptchaGestureProgram();
  std::string anchor_selector;
  std::string root_selector;
  std::vector<CaptchaProgramStep> steps;
};

struct CaptchaExecResult {
  CaptchaExecResult();
  CaptchaExecResult(const CaptchaExecResult&);
  CaptchaExecResult& operator=(const CaptchaExecResult&);
  CaptchaExecResult(CaptchaExecResult&&);
  CaptchaExecResult& operator=(CaptchaExecResult&&);
  ~CaptchaExecResult();
  // "verified" | "rejected" | "stale" | "expired" | "unconfirmed" |
  // "unsupported" | "error" (contract §2; the executor itself emits
  // verified/rejected/stale/unconfirmed/error), plus the internal "parked"
  // that RunCrawl reports when the press is still held and "clicked" that
  // RunClick reports when the press and release were delivered.
  std::string outcome;
  bool acted = false;     // a mouseDown reached the widget
  bool verified = false;  // true ONLY for outcome "verified"
  std::string reason;     // contract §2 slug ("" for verified)
  int64_t execute_ms = 0;  // gesture time, press..release, not the verdict wait
  std::string detail;      // human-readable notes (events, polls, href, errors)
  // Crawl mode only: the trajectory read while pressed, the last slider
  // displacement, and whether this result is the "parked" report (press
  // still down, the run continues through FinishCrawl) instead of a verdict.
  // `parked` and outcome "parked" are always set together; the registry treats
  // either as the park report and answers {challengeId, pressed:true, samples,
  // lastPx, limitPx} for it, never the Outcome envelope.
  std::vector<CaptchaCrawlSample> samples;
  double last_px = 0;
  bool parked = false;
  // Crawl mode only: why the crawl parked, "limit" (swept to limitPx) or
  // "stopProportion" (the early stop). Empty for every other result.
  std::string stop_reason;
  // Program mode only (ITEM 6): the park report, the read steps' numeric
  // entries (the same shape as read-captcha-elements) and the bounding box of
  // the gesture points (frame viewport CSS px). A read entry is stored as its
  // compact JSON object string - base::DictValue is move-only, and keeping the
  // raw dicts here would make this result's copy constructor ill-formed.
  bool program_parked = false;
  int program_last_index = -1;
  int program_steps = 0;
  std::vector<std::string> program_reads;
  // type-captcha-text / fill-captcha-token: characters typed and whether a
  // submit selector was clicked afterwards.
  int typed_chars = 0;
  bool submitted = false;
  double program_box_min_x = 0;
  double program_box_min_y = 0;
  double program_box_max_x = 0;
  double program_box_max_y = 0;
};

class CaptchaExecutor final : public content::WebContentsObserver {
 public:
  // Both pointers may be null: Run() then answers outcome "error" without
  // touching anything. UI thread.
  CaptchaExecutor(content::WebContents* contents,
                  content::RenderFrameHost* frame);
  CaptchaExecutor(const CaptchaExecutor&) = delete;
  CaptchaExecutor& operator=(const CaptchaExecutor&) = delete;
  ~CaptchaExecutor() override;

  // Runs the drag, then polls the frame for the verdict (<=250 ms ticks,
  // failure checked before success). Hard stop = min(`deadline`, 15 s from
  // Run()); a watchdog timer enforces it even while a page-script reply is
  // outstanding. `verify_timeout` bounds the verdict wait inside that stop.
  // A deadline already passed at Run() answers stale/acted=false and sends
  // no input. Called after Cancel() before the first Run(): answers
  // error/cancelled immediately and sends no input.
  void Run(const CaptchaSlidePlan& plan,
           const CaptchaVerifySpec& verify,
           base::TimeDelta verify_timeout,
           base::TimeTicks deadline,
           base::OnceCallback<void(CaptchaExecResult)> callback);

  // Crawl mode, phase 1: press at plan.from_*, step up to plan.limit_px and
  // read the piece after every step, then park with the button still down.
  // `callback` runs once, posted, with outcome "parked" (acted, samples,
  // last_px set) or with a failure that already released the press
  // (error/execute-failed, stale/deadline-exceeded, unconfirmed/deadline-
  // exceeded). `deadline` bounds press..park; a null deadline means the 30 s
  // crawl cap. Refuses like Run(): an already-run executor, a dead frame, a
  // bad plan, a passed deadline (stale, nothing sent).
  void RunCrawl(const CaptchaCrawlPlan& plan,
                base::TimeTicks deadline,
                base::OnceCallback<void(CaptchaExecResult)> callback);

  // Crawl mode, phase 2: from the parked position, swing around the target,
  // pause, release AT the target, then verify exactly like Run() (same plan
  // fields for verify, same verdict window and hard stop). `target_px` is
  // clamped into [0, plan.limit_px]. Answers error/execute-failed when the
  // executor is not parked (no RunCrawl, a failed one, an already finished
  // one, or a second FinishCrawl).
  void FinishCrawl(double target_px,
                   const CaptchaVerifySpec& verify,
                   base::TimeDelta verify_timeout,
                   base::TimeTicks deadline,
                   base::OnceCallback<void(CaptchaExecResult)> callback);

  // One trusted click at a selector's element centre
  // (reset-captcha-challenge): the selector is resolved in the frame (data:
  // one JSON literal), then a move/press/release lands on the centre with the
  // same offset/zoom mapping as Run(). NEVER drags and never verifies: the
  // callback runs once, posted, with outcome "clicked" (acted), or with
  // error/<reason> from {bad-selector, missing, hidden, offscreen,
  // execute-failed, cancelled, tab-closed} or stale/deadline-exceeded. A
  // passed deadline sends no input.
  void RunClick(std::string_view selector,
                base::TimeTicks deadline,
                base::OnceCallback<void(CaptchaExecResult)> callback);

  // Program mode (ITEM 6): reads the anchor/root rects, refuses
  // error/outside-root before any input when a point falls outside the root +
  // 16 px, then plays the steps. A program that ends with `park` answers
  // outcome "parked" (press still down, program_reads set); a program that ends
  // with `release` runs the ordinary verdict wait (baseline taken just before
  // the first press). `deadline` bounds this active stretch.
  void RunProgram(const CaptchaGestureProgram& program,
                  const CaptchaVerifySpec& verify,
                  base::TimeTicks deadline,
                  base::OnceCallback<void(CaptchaExecResult)> callback);

  // Continues a parked program: plays the remaining steps, takes a FRESH
  // verify baseline immediately before the resume, then releases (required by
  // the parser) and runs the verdict wait.
  void ContinueProgram(const CaptchaGestureProgram& program,
                       const CaptchaVerifySpec& verify,
                       base::TimeTicks deadline,
                       base::OnceCallback<void(CaptchaExecResult)> callback);

  // type-captcha-text: types `text` as real key events through the frame's
  // RenderWidgetHost (blink synthesizes keydown + keypress + textInput from a
  // kKeyDown carrying the character; the keyup follows), 8..25 ms apart. With a
  // selector the element is resolved inside `root_selector`, checked to be an
  // input/textarea/contenteditable (`bad-target` otherwise) and clicked to
  // focus first; without one the frame's focused element is used and
  // error/not-focused is answered when the frame is not focused. An optional
  // submit selector is clicked (trusted) after the last character. Outcome
  // "typed" with typed_chars/submitted, or error/<reason>.
  void RunTyping(std::string_view root_selector,
                 std::string_view selector,
                 const std::string& text,
                 std::string_view submit_selector,
                 base::TimeTicks deadline,
                 base::OnceCallback<void(CaptchaExecResult)> callback);

  // fill-captcha-token: the ONE allowed DOM write. A token captcha has no
  // gesture - the solver token IS the answer - so a root-scoped isolated-world
  // script sets the element's value (input/textarea) or textContent and
  // dispatches input/change (bubbles) so frameworks notice; the caller's
  // selector is explicit, the write is root-scoped and size-bounded, and the
  // outcome is "filled" (never echoing the token). An optional submit selector
  // is clicked afterwards.
  void RunTokenFill(std::string_view root_selector,
                    std::string_view selector,
                    const std::string& token,
                    std::string_view submit_selector,
                    base::TimeTicks deadline,
                    base::OnceCallback<void(CaptchaExecResult)> callback);

  // Aborts a run in flight: releases an open press, then answers
  // unconfirmed/cancelled when input was sent, error/cancelled otherwise.
  // No-op once finished. Called before Run() it marks the executor, and the
  // next Run() answers error/cancelled without touching the page.
  void Cancel(const std::string& reason);

 private:
  // One step of the gesture schedule.
  struct GestureAction {
    enum class Kind { kMove, kDown, kUp, kWait, kRead, kPark, kKey, kType };
    Kind kind = Kind::kMove;
    double css_x = 0;
    double css_y = 0;
    base::TimeDelta delay;  // pause BEFORE this action is delivered
    size_t step = 0;        // program step index (kWait/kRead/kPark/kKey/kType)
  };

  void StartGesture();
  void OnFrameOffset(base::Value value);
  void ReadVerifyBaseline(base::OnceClosure then);
  void OnVerifyBaseline(base::Value value);
  void Tick();
  void DeadlineExceeded();
  void OnWatchdog();
  void OnVerifyDeadline();
  void StartVerify();
  void PollVerify();
  void ScheduleNextPoll();
  void OnVerifyResult(base::Value value);
  bool SendMouseEvent(GestureAction::Kind kind, bool button_down, double css_x,
                      double css_y, int click_count);
  void ReleasePressed();

  // Crawl mode (see the file note): the shared mapping lookup, then press,
  // step + read, park; FinishCrawl builds its swing schedule into actions_ and
  // reuses Tick()/StartVerify().
  void BeginMapping();  // maps the frame space, then StartMappedGesture()
  void StartMappedGesture();
  void StartCrawl();
  void PlayCrawlFinishSwing();
  void CrawlNext();       // send the next step's move (none for the origin)
  void CrawlRead();       // read the piece after the step settles
  void OnCrawlSample(base::Value value);
  void ParkCrawl(const std::string& stop_reason);  // press still held
  // Click mode (reset-captcha-challenge): resolve the selector, then the
  // press/release schedule through Tick().
  void StartClick();
  void OnClickTarget(base::Value value);
  // Program mode (ITEM 6): the frame read, the schedule build and the park
  // report; the ordinary Tick()/StartVerify() path plays and judges it.
  void ReadProgramFrame();
  void OnProgramFrame(base::Value value);
  void ProgramPark(size_t step_index);
  void OnProgramRead(size_t step_index,
                     base::expected<std::vector<CaptchaElementRef>,
                                    CollectError> result);
  void FinishProgramEnd();
  void StartProgramSchedule();
  void ScheduleNextAction();
  // Typing / token fill (type-captcha-text, fill-captcha-token and the
  // program's key/type steps).
  enum class TypePhase { kNone, kFocusClick, kSubmitClick, kFillSubmit };
  void StartTypingTarget();
  void OnTypingTarget(base::Value value);
  void BeginTyping();
  void StartTypingText(const std::string& text, base::OnceClosure done);
  void TypeNextChar();
  void StartSubmitClick(const std::string& selector, TypePhase phase);
  void OnSubmitTarget(base::Value value);
  void FinishTyped();
  void AfterTyping();
  void AfterProgramType();
  void OnTokenFillResult(base::Value value);
  bool SendKeyPress(int windows_key_code, char16_t text, int dom_key);
  void PostPendingResult();

  void Finish(const std::string& outcome, const std::string& reason,
              const std::string& detail);
  void DeliverResult();  // runs the posted result callback, if any

  // content::WebContentsObserver
  void RenderFrameDeleted(content::RenderFrameHost* render_frame_host) override;
  void RenderFrameHostChanged(content::RenderFrameHost* old_host,
                              content::RenderFrameHost* new_host) override;
  void WebContentsDestroyed() override;

  CaptchaSlidePlan plan_;
  CaptchaVerifySpec verify_;

  raw_ptr<content::RenderFrameHost> frame_;
  // Survives an RFH swap: the FrameTreeNode outlives its RenderFrameHost
  // (content/public/browser/frame_tree_node_id.h:13-33), so after acted_ the
  // verdict poll re-finds the frame's current RFH after a cross-process
  // navigation (WebContents::UnsafeFindFrameByFrameTreeNodeId,
  // content/public/browser/web_contents.h:586-594).
  content::FrameTreeNodeId frame_node_id_;
  int frame_misses_ = 0;
  // Cumulative iframe offset (CSS px, frame viewport -> the widget's local
  // root viewport); 0 for the main frame and for out-of-process frames, whose
  // guest widget origin IS the frame viewport origin.
  double offset_x_ = 0;
  double offset_y_ = 0;
  // True until the in-process iframe offset is known (main frame / OOPIF skip
  // that lookup).
  bool offset_ready_ = false;
  // Scale applied to CSS px to reach widget coordinates (page zoom; pinch and
  // CSS zoom are treated as 1 - see the .cc note).
  double widget_scale_ = 1.0;

  bool started_ = false;
  bool finished_ = false;
  bool verify_phase_ = false;
  bool cancel_before_run_ = false;
  std::string pre_cancel_reason_;
  bool acted_ = false;
  bool press_open_ = false;

  // Verdict baseline (ITEM 2 transition semantics): the predicate answers read
  // just before the gesture's first press. A predicate whose baseline answer
  // already satisfies it is inert for the attempt. The values are "1"/"0" for
  // boolean predicates and "s<signature>" for urlChanged/contentChanged.
  std::vector<std::string> verify_baseline_success_;
  std::vector<std::string> verify_baseline_failure_;
  bool verify_baseline_taken_ = false;
  bool verify_baseline_failed_ = false;
  size_t verify_inert_ = 0;  // predicates inert at the baseline (detail only)
  base::OnceClosure after_baseline_;

  std::vector<GestureAction> actions_;
  size_t action_index_ = 0;

  // Crawl and click mode state (unused by Run()).
  enum class Mode { kSlide, kCrawl, kClick, kProgram, kType, kFill };
  Mode mode_ = Mode::kSlide;
  CaptchaCrawlPlan crawl_;
  std::vector<CaptchaCrawlSample> crawl_samples_;
  double crawl_px_ = 0;         // slider displacement reached so far
  double crawl_read_px_ = 0;    // position of the read in flight
  int crawl_step_index_ = 0;    // 0 = origin read, 1.. = stepped reads
  bool crawl_parked_ = false;   // press held, FinishCrawl not called yet
  double crawl_target_px_ = 0;  // FinishCrawl's clamped target
  // Early stop state (stopProportion): the first px whose proportion reached
  // the prediction (< 0 = not crossed yet; CrawlStopAfterSample carries it).
  double crawl_crossing_px_ = -1;
  // The reset control's selector (click mode; data only).
  std::string click_selector_;
  // Program mode state (ITEM 6).
  CaptchaGestureProgram program_;
  bool program_parked_ = false;
  bool program_resume_ = false;
  int program_last_index_ = -1;
  // One compact JSON object per read element (see CaptchaExecResult).
  std::vector<std::string> program_reads_;
  // Typing and token-fill state (type-captcha-text / fill-captcha-token).
  std::string type_root_;
  std::string type_selector_;
  std::string type_submit_selector_;
  std::string type_text_;
  size_t type_index_ = 0;
  int typed_count_ = 0;
  bool submitted_ = false;
  TypePhase type_phase_ = TypePhase::kNone;
  std::string fill_token_;
  // The paced character queue shared by the typing tool and the program's
  // type step.
  std::string typing_text_;
  size_t typing_index_ = 0;
  base::OnceClosure typing_done_;
  base::OneShotTimer typing_timer_;
  double program_box_min_x_ = 0;
  double program_box_min_y_ = 0;
  double program_box_max_x_ = 0;
  double program_box_max_y_ = 0;

  // Coordinates of the last delivered event (widget space inputs, kept in
  // frame CSS px so a release lands where the drag stopped).
  double last_x_ = 0;
  double last_y_ = 0;

  base::TimeTicks t0_;
  base::TimeTicks hard_stop_;
  base::TimeTicks verify_end_;
  base::TimeDelta verify_timeout_;
  base::TimeTicks press_at_;  // when the first mouseDown was delivered
  int64_t execute_ms_ = 0;
  bool execute_measured_ = false;
  int events_sent_ = 0;
  int verify_polls_ = 0;
  int verify_errors_ = 0;
  bool verify_first_poll_done_ = false;

  bool have_verify_ = false;

  CaptchaExecResult pending_result_;
  bool has_pending_result_ = false;

  base::OnceCallback<void(CaptchaExecResult)> callback_;

  // The step/poll scheduler and the two independent enforcement timers: the
  // hard-stop watchdog covers the window where a page-script reply is
  // outstanding (no other timer runs then), verify_deadline_ ends the verdict
  // wait on time even while a poll is in flight.
  base::OneShotTimer timer_;
  base::OneShotTimer watchdog_;
  base::OneShotTimer verify_deadline_;
  base::WeakPtrFactory<CaptchaExecutor> weak_factory_{this};
};

}  // namespace shuttle

#endif  // CHROME_BROWSER_SHUTTLE_CAPTCHA_EXECUTOR_H_
