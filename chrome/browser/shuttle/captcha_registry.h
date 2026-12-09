// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_SHUTTLE_CAPTCHA_REGISTRY_H_
#define CHROME_BROWSER_SHUTTLE_CAPTCHA_REGISTRY_H_

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "base/functional/callback.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "base/values.h"
#include "chrome/browser/shuttle/captcha_collector.h"
#include "chrome/browser/shuttle/captcha_executor.h"
#include "chrome/browser/shuttle/captcha_rules.h"
#include "chrome/browser/shuttle/mcp_tools.h"

namespace content {
class RenderFrameHost;
class WebContents;
}  // namespace content

namespace shuttle {

class CaptchaDetector;
class ShuttleService;

// Browser-process singleton of the native CAPTCHA detection (the wire format
// is captcha-contract.md; the design and tool list live in
// tools/shuttle/docs/MCP.md). Owns:
//  - the applied rule snapshot and its revision (set-captcha-rules);
//  - one CaptchaDetector per observed tab (attached while MCP calls run for
//    the profile, dropped with the tab);
//  - the live challenges: {challengeId ch_<hex>, targetId, frame key, rule,
//    stateRevision, state, the collected data cache and its internal digest}
//    (the digest and the images never travel anywhere except out through
//    get-captcha-challenge);
//  - the event ring (256 entries, seq/cursor/dropped) and the waiters of
//    wait-captcha-events;
//  - the tab lock: while a challenge of a tab is in state solving, executing
//    or verifying, mutating page tools and session CDP input/navigation on
//    that tab answer captcha-in-progress (released on finish, cancel, tab
//    close and deadline).
// Everything here runs on the UI thread (the MCP server, the WebContents
// observers and the executor all do). Not yet compiled (written on a machine
// without a Chromium build).
class CaptchaRegistry {
 public:
  CaptchaRegistry(const CaptchaRegistry&) = delete;
  CaptchaRegistry& operator=(const CaptchaRegistry&) = delete;

  // The process-wide instance (lives to the end of the process; nothing binds
  // to it except deferred tasks through `weak_factory_`).
  static CaptchaRegistry& Get();

  CaptchaRegistry();
  ~CaptchaRegistry();

  // --- Rule snapshot (contract sections 1 and 2) -----------------------------

  struct SetOutcome {
    SetOutcome();
    SetOutcome(SetOutcome&&);
    SetOutcome& operator=(SetOutcome&&);
    ~SetOutcome();
    bool ok = false;
    int revision = 0;
    int applied = 0;                     // rules stored (enabled or not)
    std::string error;                   // "stale-revision" | "invalid-rules"
    base::ListValue details;             // [{ruleId?, error}, ...]
  };

  // Validates atomically; a rejected snapshot leaves the previous one in
  // place. Replacing a snapshot retires every live challenge that is not in
  // the middle of a solve (events say challenge-gone) and re-arms detectors.
  SetOutcome SetRules(const base::DictValue& args);

  // {revision, applied, enabledCount, lastError?}
  base::DictValue RulesStatusValue() const;

  // The applied snapshot (all rules, enabled flagged); pointers into it are
  // stable within one UI-thread task. Detectors run the URL gate themselves.
  const std::vector<CaptchaRule>& rules() const { return rules_; }
  bool HasEnabledRules() const { return enabled_count_ > 0; }

  // --- Tab observation ----------------------------------------------------

  // Attaches detectors to every leased tab of every session of `service`
  // (no-op without enabled rules). Called from ShuttleService for each MCP
  // request: the tabs an agent can use are its tabs.
  void ObserveProfile(ShuttleService* service);
  // Attaches the detector of `contents` if rules are enabled and runs a
  // first pass. False if there is nothing to observe.
  bool EnsureTabObserved(content::WebContents* contents);
  void ForgetTab(content::WebContents* contents);
  // probe-captcha: runs one detection pass through the tab's detector.
  // `done` is the detector's ProbeCallback (base::OnceCallback<void
  // (base::ListValue)>). Answers at once (frames: []) when rules are off.
  // Returns false without consuming `done` when no probe could start
  // (tab gone, over capacity): the caller answers "busy" then.
  bool ProbeTab(content::WebContents* contents,
                base::OnceCallback<void(base::ListValue)> done);

  // --- Tab lock (contract section 2, "Tab lock") ----------------------------

  // While any challenge of this tab is in state solving, executing or
  // verifying. Null `contents` reads as unlocked.
  bool IsTabLocked(content::WebContents* contents) const;
  // The locking state ("solving"/"executing"/"verifying"), "" when unlocked:
  // the refusal text asks for this.
  std::string LockStatusOf(content::WebContents* contents) const;

  // --- Notifications from the detector (UI thread) ----------------------------

  // One rule's result for one frame: state is none|candidate|ready|excluded,
  // widget_key the cheap DOM identity, missing the readiness gaps (may be
  // null).
  void OnWidgetState(content::WebContents* contents,
                     const std::string& frame_key,
                     const std::string& rule_id,
                     const std::string& state,
                     const std::string& widget_key,
                     const base::ListValue* missing);
  // The frame's document was replaced or the frame died: challenges of that
  // frame are gone (an active solve is cancelled with challenge-gone).
  void OnFrameGone(content::WebContents* contents,
                   const std::string& frame_key);
  // The tab's main document changed: every challenge of the tab is gone.
  void OnPageReset(content::WebContents* contents);
  // The tab is being destroyed: same as OnPageReset with tab-closed, and the
  // detector detaches itself (deferred: called from inside a notification).
  void OnTabGone(content::WebContents* contents, CaptchaDetector* detector);

  // --- Events (wait-captcha-events) ------------------------------------------

  // Answers at once with the buffered events after `cursor` when there are
  // any, else after `wait` (with an empty list). Cursor = last seq returned.
  void WaitForEvents(int cursor, base::TimeDelta wait, ToolCallback callback);

  // --- Challenges (get / solve / cancel) -------------------------------------

  void GetChallenge(const std::string& challenge_id, ToolCallback callback);
  // Read-only snapshot comparison; never starts capture, solve or events.
  void DiagnoseRecheck(const std::string& challenge_id, ToolCallback callback);
  // Validates and answers the contract's Outcome; `args` are the tool's
  // arguments. The solve refuses (outcome stale / error, acted false) when
  // the revision is older, the frame is gone, the fresh digest differs (no
  // input is sent in those cases) or another solve already runs.
  void SolveChallenge(const base::DictValue& args, ToolCallback callback);
  // sample-captcha-trajectory: presses the handle, steps the slider while
  // reading the piece, and KEEPS the button down (a "crawl" session), so the
  // caller can post the trajectory to a solver and then release at the answer.
  // Same validation and freshness recheck as SolveChallenge; one session at a
  // time browser-wide ("busy"), 30 s abandoned-press timeout.
  void SampleCaptchaTrajectory(const base::DictValue& args,
                               ToolCallback callback);
  // finish-captcha-crawl: releases a parked crawl at targetPx (default: the
  // current position) with a short human-like swing, then verifies and answers
  // the same Outcome as SolveChallenge. "no-session" without a parked crawl.
  void FinishCaptchaCrawl(const base::DictValue& args, ToolCallback callback);
  // reset-captcha-challenge: one trusted click on a reset control (CSS
  // selector, data only), then a bounded wait for the stored background bytes
  // to change (the detector recollects on its own). Never drags, never emits
  // events, never starts a collection. Refuses gone/busy challenges.
  void ResetChallenge(const base::DictValue& args, ToolCallback callback);
  // read-captcha-elements: root-scoped numeric read of arbitrary selectors
  // (ITEM 4). No input, no status change, <=10 calls/second per challenge.
  void ReadElements(const base::DictValue& args, ToolCallback callback);
  // capture-captcha-elements: root-scoped rendered/source pictures of up to 8
  // matched elements (ITEM 5), with the public size caps and <=30 calls/min.
  void CaptureElements(const base::DictValue& args, ToolCallback callback);
  // run-captcha-gesture: plays one trusted-input program (ITEM 6); `park`
  // leaves the button down and answers parked. `caller_class` is "admin" or
  // "scoped" (the audit ring's fixed vocabulary).
  void RunGesture(const base::DictValue& args,
                  std::string_view caller_class,
                  ToolCallback callback);
  // continue-captcha-gesture: plays the remaining steps of a parked program,
  // then releases and answers the verdict.
  void ContinueGesture(const base::DictValue& args,
                       std::string_view caller_class,
                       ToolCallback callback);
  // discover-captcha-widget: read-only reconnaissance of one tab (no rule
  // needed). Answers the candidate widgets per frame; no input, no events.
  void DiscoverWidget(const base::DictValue& args, ToolCallback callback);
  // type-captcha-text: real key events into an in-root input/textarea/
  // contenteditable (or the focused element), optional trusted submit click.
  void TypeText(const base::DictValue& args, ToolCallback callback);
  // fill-captcha-token: the one allowed DOM write (a solver token is the
  // answer; no gesture exists), root-scoped and size-bounded, optional submit.
  void FillToken(const base::DictValue& args, ToolCallback callback);
  void CancelChallenge(const std::string& challenge_id,
                       ToolCallback callback);

 private:
  // One challenge instance: one (tab, frame, widget) of one rule.
  struct Challenge {
    explicit Challenge(content::WebContents* contents);
    Challenge(const Challenge&) = delete;
    Challenge& operator=(const Challenge&) = delete;
    ~Challenge();

    std::string id;                    // ch_<hex>, opaque
    std::string target_id;             // SessionManager target id of the tab
    raw_ptr<content::WebContents> contents = nullptr;
    std::string frame_key;             // child_id:routing_id at discovery
    std::string rule_id;
    CaptchaRule rule;                  // snapshot copy (binding, verify)
    std::string rule_hash;             // CaptchaRuleHash(rule), ITEM 3
    std::string state = "detected";    // see the header of this file
    int64_t state_revision = 0;
    std::string widget_key;            // cheap DOM identity from the check
    std::string digest;                // internal, NEVER sent out
    int64_t captured_at_ms = 0;        // epoch ms of the last good capture
    int capture_ms = 0;
    std::string frame_url;
    std::optional<CollectedChallenge> collected;
    int miss_streak = 0;               // absent reads before "gone"
    bool collect_in_flight = false;
    uint64_t attempt = 0;
    // True once the solve attempt has been answered (verdict or abort): a
    // late executor callback is then ignored and never answers twice.
    bool solve_finished = false;
    bool retire_after_solve = false;
    std::string retire_reason;
    // Set while an abort drives the executor's Cancel(): when its callback
    // comes (sync inside Cancel() or later), OnSolved speaks the abort's
    // reason instead of the executor's verdict and ends the attempt in
    // `forced_state`.
    bool forced = false;
    std::string forced_reason;
    std::string forced_state;
    base::TimeTicks solve_started;
    base::OneShotTimer solve_watchdog;
    std::unique_ptr<CaptchaExecutor> executor;
    ToolCallback solve_callback;       // the in-flight solve's caller

    // Crawl session (sample-captcha-trajectory / finish-captcha-crawl): the
    // executor's press is held across two tool calls. At most one such
    // session exists browser-wide (AnyCrawlActive()).
    bool crawl_sampling = false;   // press + reads in flight
    bool crawl_parked = false;     // press held, waiting for a finish call
    bool crawl_finishing = false;  // swing, release and verdict in flight
    std::vector<CaptchaCrawlSample> crawl_samples;
    double crawl_last_px = 0;
    double crawl_limit_px = 0;
    std::string crawl_stop_reason;  // "limit" | "stopProportion"
    // 30 s safety release of a parked press whose finish call never came.
    base::OneShotTimer crawl_safety;
    // Element-tool rate limiters (ITEM 4: <=10 reads/second; ITEM 5: <=30
    // captures/minute, per challenge).
    std::deque<base::TimeTicks> element_reads;
    std::deque<base::TimeTicks> element_captures;
    // type-captcha-text / fill-captcha-token: <=3 calls/minute per challenge
    // (shared by both text/token tools).
    std::deque<base::TimeTicks> text_calls;
    // Gesture program (ITEM 6): the parked session, its 30 s safety, the acted
    // attempt window (<=3 per 10 minutes) and the caller class for the audit.
    bool program_running = false;
    bool program_parked = false;
    base::OneShotTimer program_safety;
    std::deque<base::TimeTicks> acted_attempts;
    std::string program_caller_class;
    std::string program_anchor;  // the anchor the parked run continues with
    // True while a type-captcha-text / fill-captcha-token call is running (the
    // same "one acting tool browser-wide" rule as a gesture program).
    bool input_active = false;

    base::WeakPtrFactory<Challenge> weak_factory{this};  // must stay last
  };

  // Applies the digest/state bookkeeping and emits challenge-ready after a
  // collection answered.
  void OnCollected(base::WeakPtr<Challenge> challenge,
                   base::TimeTicks started,
                   base::expected<CollectedChallenge, CollectError> result);
  void OnRechecked(base::WeakPtr<Challenge> challenge,
                   uint64_t attempt,
                   double slide_x_proportion,
                   base::TimeDelta verify_timeout,
                   base::TimeDelta deadline,
                   RecheckResult rechecked);
  void OnSolved(base::WeakPtr<Challenge> challenge,
                uint64_t attempt,
                CaptchaExecResult result);
  void OnSolveDeadline(base::WeakPtr<Challenge> challenge, uint64_t attempt);
  void OnWaiterExpired(int64_t waiter_id);

  // --- Crawl session (sample / finish) ---------------------------------------
  void OnCrawlRechecked(base::WeakPtr<Challenge> challenge,
                        uint64_t attempt,
                        const CaptchaCrawlMath& plan,
                        double stop_proportion,
                        RecheckResult rechecked);
  void OnCrawlStarted(base::WeakPtr<Challenge> challenge,
                      uint64_t attempt,
                      CaptchaExecResult result);
  void OnCrawlSafetyTimeout(base::WeakPtr<Challenge> challenge,
                            uint64_t attempt);
  // True while any challenge holds a crawl session (sampling, parked or
  // finishing): the tools admit one session at a time.
  bool AnyCrawlActive() const;
  // Drops the crawl bookkeeping of `challenge` (timer stopped, flags and
  // samples cleared). Never releases the press: Cancel()/Finish() do that.
  void ClearCrawl(Challenge* challenge);

  // --- Reset (reset-captcha-challenge) ---------------------------------------
  // One reset's post-click wait: the baseline bytes of the stored capture and
  // the caller to answer once they change (or the wait runs out).
  struct ResetWait;
  void OnResetClicked(std::unique_ptr<CaptchaExecutor> executor,
                      std::shared_ptr<ResetWait> wait,
                      int wait_ms,
                      CaptchaExecResult result);
  void PollResetWait(std::shared_ptr<ResetWait> wait);

  // The element tools' shared gate (ITEM 4/5): "" when usable, else the refusal
  // slug; fills `frame` on success. Nothing page-provided is exposed.
  std::string ElementToolProblem(Challenge* challenge,
                                 content::RenderFrameHost** frame);

  // --- Gesture programs (ITEM 6) ---------------------------------------------
  // One audit entry (VLOG only, never images): the fixed caller class, the
  // challenge/rule identity, the tool, the step count, the bounding box of the
  // gesture points and the outcome.
  struct GestureAudit {
    std::string caller_class;
    std::string challenge_id;
    std::string rule_id;
    std::string rule_hash;
    std::string tool;
    size_t steps = 0;
    double min_x = 0;
    double min_y = 0;
    double max_x = 0;
    double max_y = 0;
    std::string outcome;
  };
  void LogGestureAudit(GestureAudit audit);
  void OnProgramResult(base::WeakPtr<Challenge> challenge,
                       uint64_t attempt,
                       std::string caller_class,
                       std::string tool,
                       CaptchaExecResult result);
  void OnProgramSafetyTimeout(base::WeakPtr<Challenge> challenge,
                              uint64_t attempt);
  void ClearProgram(Challenge* challenge);
  bool AnyProgramActive() const;
  // True while a type/fill call is acting on any challenge (one acting tool
  // browser-wide, like a gesture program).
  bool AnyInputActive() const;

  Challenge* FindLiveChallenge(content::WebContents* contents,
                               const std::string& frame_key,
                               const std::string& rule_id);
  // Reads the challenge picture through the collector (event order: the
  // challenge-ready event fires when the digest actually changed).
  void StartCollect(Challenge* challenge);
  // Marks gone (event included); a running solve is aborted with `reason`.
  void RetireChallenge(Challenge* challenge, const std::string& reason);
  void TrimChallenges();
  // Cancels a running executor (if any) and answers the solve caller with
  // `reason`; the challenge ends in `final_state` ("captured" to allow a
  // later attempt, "gone" to retire). Safe against executor reentrancy.
  void AbortSolve(Challenge* challenge,
                  const std::string& reason,
                  const std::string& final_state);
  // Moves the executor of `slot` to the retire list (never freed inside its
  // own callback) and schedules the clear.
  void RetireExecutor(std::unique_ptr<CaptchaExecutor>* slot);
  void ClearRetiredExecutors();

  // Builds and stores one ring event (and wakes waiters).
  void EmitEvent(const std::string& type,
                 const Challenge& challenge,
                 const std::string& outcome,
                 const std::string& reason);
  void FlushWaiters();
  void DeliverWaiter(int64_t waiter_id);
  void DeliverWaiterPosted(int64_t waiter_id);

  // Detaches a detector whose tab died (deferred out of the observer
  // callback; the detector pointer is the token so an address reuse cannot
  // remove a fresh entry).
  void DetachLater(content::WebContents* contents, CaptchaDetector* detector);
  void DetachPending();

  static content::RenderFrameHost* FindFrame(content::WebContents* contents,
                                             const std::string& frame_key);

  struct Waiter {
    explicit Waiter(int64_t at_cursor);
    ~Waiter();
    int64_t cursor;
    ToolCallback callback;
    base::OneShotTimer timer;
  };

  std::vector<CaptchaRule> rules_;
  std::string rules_canonical;         // identity for the revision check
  int revision_ = 0;
  int enabled_count_ = 0;
  std::string last_error;
  std::string boot_id_;

  std::map<content::WebContents*, std::unique_ptr<CaptchaDetector>> detectors_;
  std::vector<std::pair<content::WebContents*, CaptchaDetector*>>
      pending_detach_;

  std::map<std::string, std::unique_ptr<Challenge>> challenges_;
  // UI-thread admission cap, independent of challenge state/locks.
  int diagnostics_in_flight_ = 0;

  std::deque<base::DictValue> events_;  // oldest first, <= kRingSize
  int64_t next_event_seq_ = 1;
  int64_t dropped_events_ = 0;
  std::map<int64_t, std::unique_ptr<Waiter>> waiters_;
  int64_t next_waiter_id_ = 1;

  // Executors whose callback ran inside their own method: destroyed on the
  // next task.
  std::vector<std::unique_ptr<CaptchaExecutor>> retired_executors_;

  // Gesture audit ring (ITEM 6): the last 64 programs' metadata, VLOG only.
  std::deque<GestureAudit> gesture_audit_;

  // discover-captcha-widget: <=5 calls/minute per tab and the in-flight set
  // (a second discovery of the same tab answers busy).
  std::map<std::string, std::deque<base::TimeTicks>> discover_calls_;
  std::set<std::string> discover_in_flight_;

  // --- Text/token input (ITEM: type/fill answers) ----------------------------
  void OnInputResult(base::WeakPtr<Challenge> challenge,
                     uint64_t attempt,
                     std::string tool,
                     CaptchaExecResult result);

  // Must stay last.
  base::WeakPtrFactory<CaptchaRegistry> weak_factory_{this};
};

}  // namespace shuttle

#endif  // CHROME_BROWSER_SHUTTLE_CAPTCHA_REGISTRY_H_
