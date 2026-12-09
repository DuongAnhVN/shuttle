// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/shuttle/captcha_registry.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <ranges>
#include <utility>

#include "base/check_op.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/logging.h"
#include "base/no_destructor.h"
#include "base/rand_util.h"
#include "base/strings/strcat.h"
#include "base/strings/string_number_conversions.h"
#include "base/task/sequenced_task_runner.h"
#include "base/types/expected.h"
#include "chrome/browser/shuttle/captcha_detector.h"
#include "chrome/browser/shuttle/session_manager.h"
#include "chrome/browser/shuttle/shuttle_service.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/web_contents.h"

namespace shuttle {

namespace {

constexpr size_t kRingSize = 256;              // contract: 256 events
constexpr size_t kMaxWaiters = 64;
constexpr size_t kMaxChallenges = 128;
constexpr int kMissBeforeGone = 2;             // absent reads before "gone"
constexpr int kDefaultVerifyTimeoutMs = 6000;  // contract §2
constexpr int kMaxVerifyTimeoutMs = 20000;
constexpr int kDefaultDeadlineMs = 15000;
constexpr int kMaxDeadlineMs = 120000;

// Crawl session (sample-captcha-trajectory / finish-captcha-crawl): the
// settle after the press, the settle before every per-step piece read, the
// bounds the tools clamp to, and the abandoned-press release (the caller
// decides when to finish, so a parked press is released after this long).
constexpr int kCrawlHoldMs = 150;
constexpr int kCrawlStepDelayMs = 20;
constexpr int kMaxCrawlLimitPx = 1200;
constexpr int kMaxCrawlStepPx = 50;
constexpr int kCrawlSafetyMs = 30000;

// reset-captcha-challenge: the wait bounds, its poll cadence and the click's
// own hard stop (a click is a ~100 ms gesture; 5 s is generous).
constexpr int kDefaultResetWaitMs = 8000;
constexpr int kMinResetWaitMs = 500;
constexpr int kMaxResetWaitMs = 15000;
constexpr int kResetPollMs = 200;
constexpr int kResetClickCapMs = 5000;

bool IsBusyState(const std::string& state) {
  return state == "solving" || state == "executing" ||
         state == "verifying";
}

bool IsLiveState(const std::string& state) {
  return state != "gone" && state != "finished";
}

bool RuleStillApplied(const std::vector<CaptchaRule>& rules,
                      const CaptchaRule& rule) {
  const std::string mine = CanonicalRuleJson(rule);
  return std::ranges::any_of(rules, [&](const CaptchaRule& candidate) {
    return candidate.enabled && candidate.id == rule.id &&
           CanonicalRuleJson(candidate) == mine;
  });
}

bool GetDouble(const base::DictValue& dict,
               std::string_view key,
               double* out) {
  const base::Value* value = dict.Find(key);
  if (!value) {
    return false;
  }
  if (value->is_double()) {
    *out = value->GetDouble();
    return true;
  }
  if (value->is_int()) {
    *out = static_cast<double>(value->GetInt());
    return true;
  }
  return false;
}

// The contract's Outcome object. `verified` is true only for "verified".
// `rule_hash` is the challenge's rule identity (ITEM 3); empty when the
// challenge could not be resolved.
base::DictValue MakeOutcome(const std::string& outcome,
                            bool acted,
                            const std::string& reason,
                            int capture_ms,
                            int64_t execute_ms,
                            int64_t total_ms,
                            const std::string& detail,
                            const std::string& rule_hash = std::string()) {
  base::DictValue value;
  value.Set("outcome", outcome);
  value.Set("acted", acted);
  value.Set("verified", outcome == "verified");
  if (!reason.empty()) {
    value.Set("reason", reason);
  }
  if (!rule_hash.empty()) {
    value.Set("ruleHash", rule_hash);
  }
  base::DictValue timings;
  if (capture_ms > 0) {
    timings.Set("captureMs", capture_ms);
  }
  if (execute_ms > 0) {
    timings.Set("executeMs", static_cast<int>(execute_ms));
  }
  timings.Set("totalMs", static_cast<int>(total_ms));
  value.Set("timings", std::move(timings));
  if (!detail.empty()) {
    value.Set("detail", detail);
  }
  return value;
}

CaptchaBindingSpec ToBindingSpec(const CaptchaRule& rule) {
  CaptchaBindingSpec spec;
  spec.root = rule.detect.root;
  spec.background = rule.binding.background;
  spec.piece = rule.binding.piece;
  spec.handle = rule.binding.handle;
  spec.track = rule.binding.track;
  spec.instruction = rule.binding.instruction;
  // The role pipeline is authoritative (ITEM 3): puzzle-slide's expansion and
  // a generic rule's own map both arrive here.
  spec.roles.clear();
  for (const CaptchaRoleSpec& role : rule.roles) {
    CaptchaRoleBinding binding;
    binding.name = role.name;
    binding.selector = role.selector;
    binding.required = role.required;
    binding.control = role.control;
    binding.all = role.all;
    spec.roles.push_back(std::move(binding));
  }
  return spec;
}

// The rule's `success`/`failure` markers as verdict predicates (ITEM 2: the
// wire keys stay the aliases; selector -> appear, text -> textAppears, url ->
// urlContains). A condition already true at the press is inert in the executor.
CaptchaVerifySpec ToVerifySpec(const CaptchaRule& rule) {
  CaptchaVerifySpec spec;
  if (!rule.success.selector.empty()) {
    spec.success.push_back(
        {CaptchaPredicateKind::kAppear, rule.success.selector});
  }
  if (!rule.success.text.empty()) {
    spec.success.push_back(
        {CaptchaPredicateKind::kTextAppears, rule.success.text});
  }
  if (!rule.success.url.empty()) {
    spec.success.push_back(
        {CaptchaPredicateKind::kUrlContains, rule.success.url});
  }
  if (!rule.failure.selector.empty()) {
    spec.failure.push_back(
        {CaptchaPredicateKind::kAppear, rule.failure.selector});
  }
  if (!rule.failure.text.empty()) {
    spec.failure.push_back(
        {CaptchaPredicateKind::kTextAppears, rule.failure.text});
  }
  // contentChanged predicates carry a ROLE NAME (ITEM 3 point 5); the executor
  // resolves it against this map when it builds the page script.
  for (const CaptchaRoleSpec& role : rule.roles) {
    spec.role_selectors.emplace(role.name, role.selector);
  }
  return spec;
}

// ITEM 3 root sanity: the stored capture's root box against the capture's own
// viewport. Empty when sane; the refusal slug otherwise. Evaluated again at
// every challenge tool call (detection already gated it before any input).
std::string RootSanityProblem(const CaptchaRule& rule,
                              const CollectedChallenge& collected) {
  const auto root = collected.geometry.find("root");
  if (root == collected.geometry.end()) {
    return "root-sanity";  // no measured root: the capture cannot be trusted
  }
  if (!CaptchaRootSanityOk(rule.detect.root, root->second.x, root->second.y,
                           root->second.width, root->second.height,
                           collected.viewport_width,
                           collected.viewport_height)) {
    return "root-sanity";
  }
  return std::string();
}

}  // namespace

// static
CaptchaRegistry& CaptchaRegistry::Get() {
  static base::NoDestructor<CaptchaRegistry> instance;
  return *instance;
}

CaptchaRegistry::CaptchaRegistry()
    : boot_id_(base::HexEncodeLower(base::RandBytesAsVector(16))) {}

CaptchaRegistry::~CaptchaRegistry() = default;

CaptchaRegistry::SetOutcome::SetOutcome() = default;
CaptchaRegistry::SetOutcome::SetOutcome(SetOutcome&&) = default;
CaptchaRegistry::SetOutcome& CaptchaRegistry::SetOutcome::operator=(SetOutcome&&) = default;
CaptchaRegistry::SetOutcome::~SetOutcome() = default;

CaptchaRegistry::Waiter::Waiter(int64_t at_cursor) : cursor(at_cursor) {}

CaptchaRegistry::Waiter::~Waiter() = default;

CaptchaRegistry::Challenge::Challenge(content::WebContents* contents)
    : target_id(SessionManager::TargetIdOf(contents)), contents(contents) {}

CaptchaRegistry::Challenge::~Challenge() = default;

// --- Rule snapshot -------------------------------------------------------------

CaptchaRegistry::SetOutcome CaptchaRegistry::SetRules(
    const base::DictValue& args) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  SetOutcome outcome;
  int revision = 0;
  std::vector<CaptchaRule> rules;
  std::vector<CaptchaRulesError> errors;
  if (!ParseCaptchaRules(args, &revision, &rules, &errors)) {
    outcome.error = "invalid-rules";
    for (const CaptchaRulesError& error : errors) {
      base::DictValue detail;
      if (!error.rule_id.empty()) {
        detail.Set("ruleId", error.rule_id);
      }
      detail.Set("error", error.error);
      outcome.details.Append(std::move(detail));
    }
    last_error = errors.empty() ? "invalid rules" : errors.front().error;
    return outcome;
  }
  const std::string canonical = SerializeCaptchaRules(rules);
  if (revision <= revision_ && canonical != rules_canonical) {
    outcome.error = "stale-revision";
    outcome.revision = revision_;
    last_error = "stale-revision";
    return outcome;
  }
  if (canonical == rules_canonical && revision_ != 0) {
    revision_ = std::max(revision_, revision);
    last_error.clear();
    outcome.ok = true;
    outcome.revision = revision_;
    outcome.applied = static_cast<int>(rules_.size());
    return outcome;
  }
  const bool identical = canonical == rules_canonical;
  if (!identical || revision_ == 0) {
    rules_ = std::move(rules);
    rules_canonical = std::move(canonical);
  }
  revision_ = std::max(revision_, revision);
  enabled_count_ = static_cast<int>(std::ranges::count_if(
      rules_, [](const CaptchaRule& rule) { return rule.enabled; }));
  last_error.clear();
  outcome.ok = true;
  outcome.revision = revision_;
  outcome.applied = static_cast<int>(rules_.size());

  // The snapshot replaced: challenges whose rule went away retire (solvers in
  // flight finish on their own), detectors forget their frames.
  std::vector<Challenge*> doomed;
  for (auto& [id, challenge] : challenges_) {
    if (IsBusyState(challenge->state)) {
      continue;
    }
    const bool kept = std::ranges::any_of(rules_, [&](const CaptchaRule& rule) {
      return rule.enabled && rule.id == challenge->rule_id &&
             SerializeCaptchaRules(std::vector<CaptchaRule>{rule}) ==
                 SerializeCaptchaRules(std::vector<CaptchaRule>{challenge->rule});
    });
    if (!kept || !IsLiveState(challenge->state)) {
      doomed.push_back(challenge.get());
    }
  }
  for (Challenge* challenge : doomed) {
    RetireChallenge(challenge, "rule-changed");
  }
  std::vector<CaptchaDetector*> detectors;
  detectors.reserve(detectors_.size());
  for (auto& entry : detectors_) detectors.push_back(entry.second.get());
  for (CaptchaDetector* detector : detectors) {
    detector->ResetWatches();
    detector->CheckNow();
  }
  return outcome;
}

base::DictValue CaptchaRegistry::RulesStatusValue() const {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  base::DictValue value;
  value.Set("revision", revision_);
  value.Set("applied", static_cast<int>(rules_.size()));
  value.Set("enabledCount", enabled_count_);
  if (!last_error.empty()) {
    value.Set("lastError", last_error);
  }
  return value;
}

// --- Tab observation -----------------------------------------------------------

void CaptchaRegistry::ObserveProfile(ShuttleService* service) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (!HasEnabledRules() || !service) {
    return;
  }
  for (const Session* session : service->sessions().List()) {
    for (content::WebContents* contents :
         service->sessions().TabsOf(session->id)) {
      EnsureTabObserved(contents);
    }
  }
}

bool CaptchaRegistry::EnsureTabObserved(content::WebContents* contents) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (!HasEnabledRules() || !contents) {
    return false;
  }
  if (detectors_.contains(contents)) {
    return true;
  }
  CaptchaDetector* detector =
      detectors_.emplace(contents, std::make_unique<CaptchaDetector>(
                                       contents, this))
          .first->second.get();
  detector->CheckNow();
  return true;
}

void CaptchaRegistry::ForgetTab(content::WebContents* contents) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (!contents) return;
  std::vector<std::string> ids;
  for (const auto& [id, challenge] : challenges_) {
    if (challenge->contents == contents) ids.push_back(id);
  }
  for (const auto& id : ids) {
    auto it = challenges_.find(id);
    if (it == challenges_.end()) continue;
    Challenge* ch = it->second.get();
    const bool live = IsLiveState(ch->state);
    AbortSolve(ch, "tab-closed", "gone");
    RetireExecutor(&ch->executor);
    ch->state = "gone";
    if (live) EmitEvent("challenge-gone", *ch, std::string(), "tab-closed");
    challenges_.erase(it);
  }
  if (auto detector = detectors_.find(contents); detector != detectors_.end()) {
    detector->second->ResetWatches();
    detector->second->CheckNow();
  }
}

bool CaptchaRegistry::ProbeTab(content::WebContents* contents,
                               CaptchaDetector::ProbeCallback done) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (!contents) {
    return false;  // `done` untouched: the tool answers the failure itself
  }
  if (!HasEnabledRules() || !EnsureTabObserved(contents)) {
    std::move(done).Run(base::ListValue());
    return true;
  }
  auto it = detectors_.find(contents);
  if (it == detectors_.end() || !it->second->CanProbe()) {
    return false;  // `done` untouched (over capacity)
  }
  return it->second->RunProbe(std::move(done));
}

// --- Tab lock --------------------------------------------------------------------

std::string CaptchaRegistry::LockStatusOf(
    content::WebContents* contents) const {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (!contents) {
    return std::string();
  }
  for (const auto& [id, challenge] : challenges_) {
    if (challenge->contents == contents && IsBusyState(challenge->state)) {
      return challenge->state;
    }
  }
  return std::string();
}

bool CaptchaRegistry::IsTabLocked(content::WebContents* contents) const {
  return !LockStatusOf(contents).empty();
}

// --- From the detector ------------------------------------------------------------

CaptchaRegistry::Challenge* CaptchaRegistry::FindLiveChallenge(
    content::WebContents* contents,
    const std::string& frame_key,
    const std::string& rule_id) {
  for (auto& [id, challenge] : challenges_) {
    if (challenge->contents == contents &&
        challenge->frame_key == frame_key && challenge->rule_id == rule_id &&
        IsLiveState(challenge->state)) {
      return challenge.get();
    }
  }
  return nullptr;
}

void CaptchaRegistry::OnWidgetState(content::WebContents* contents,
                                    const std::string& frame_key,
                                    const std::string& rule_id,
                                    const std::string& state,
                                    const std::string& widget_key,
                                    const base::ListValue* missing) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (!contents) {
    return;
  }
  Challenge* challenge = FindLiveChallenge(contents, frame_key, rule_id);
  if (state == "ready") {
    const CaptchaRule* rule = nullptr;
    for (const CaptchaRule& candidate : rules_) {
      if (candidate.enabled && candidate.id == rule_id) {
        rule = &candidate;
        break;
      }
    }
    if (!rule) {
      return;  // disabled or gone from the snapshot: nothing to open
    }
    if (!challenge) {
      content::RenderFrameHost* frame = FindFrame(contents, frame_key);
      if (!frame) {
        return;
      }
      auto fresh = std::make_unique<Challenge>(contents);
      fresh->id = base::StrCat(
          {"ch_", base::HexEncodeLower(base::RandBytesAsVector(8))});
      fresh->frame_key = frame_key;
      fresh->rule_id = rule->id;
      fresh->rule = *rule;
      fresh->rule_hash = CaptchaRuleHash(*rule);
      fresh->frame_url = frame->GetLastCommittedURL().spec();
      Challenge* raw = fresh.get();
      challenges_.emplace(raw->id, std::move(fresh));
      TrimChallenges();
      challenge = raw;
    }
    challenge->miss_streak = 0;
    if (IsBusyState(challenge->state) || challenge->collect_in_flight) {
      return;  // the check after the solve/collect finishes re-enters this
    }
    const bool key_changed =
        !widget_key.empty() && widget_key != challenge->widget_key;
    if (!widget_key.empty()) {
      challenge->widget_key = widget_key;
    }
    if (!challenge->collected || key_changed) {
      StartCollect(challenge);
    }
    return;
  }
  // none / candidate / excluded: absent reads. `candidate` keeps a challenge
  // alive (its widget is still there, not solvable yet).
  if (!challenge || IsBusyState(challenge->state) ||
      challenge->collect_in_flight || state == "candidate") {
    if (challenge && state == "candidate") {
      challenge->miss_streak = 0;
    }
    return;
  }
  if (++challenge->miss_streak >= kMissBeforeGone) {
    RetireChallenge(challenge, state == "excluded" ? "expired" : "gone");
  }
}

void CaptchaRegistry::StartCollect(Challenge* challenge) {
  if (!RuleStillApplied(rules_, challenge->rule)) {
    RetireChallenge(challenge, "rule-changed");
    return;
  }
  content::RenderFrameHost* frame =
      FindFrame(challenge->contents, challenge->frame_key);
  if (!frame) {
    return;  // OnFrameGone retires it
  }
  challenge->collect_in_flight = true;
  challenge->frame_url = frame->GetLastCommittedURL().spec();
  CollectChallenge(frame, ToBindingSpec(challenge->rule),
                   base::BindOnce(&CaptchaRegistry::OnCollected,
                                  weak_factory_.GetWeakPtr(),
                                  challenge->weak_factory.GetWeakPtr(),
                                  base::TimeTicks::Now()));
}

void CaptchaRegistry::OnCollected(
    base::WeakPtr<Challenge> challenge,
    base::TimeTicks started,
    base::expected<CollectedChallenge, CollectError> result) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  Challenge* ch = challenge.get();
  if (!ch) {
    return;  // retired mid-flight; nothing waits on this
  }
  ch->collect_in_flight = false;
  if (!IsLiveState(ch->state)) {
    return;  // retired while the read was in flight
  }
  if (!result.has_value()) {
    // A solve awaiting this read (started while the collect was in flight)
    // fails with the collector's reason and no input sent.
    return;  // the next pass retries; no event for a failed read
  }
  if (IsBusyState(ch->state)) {
    return;  // a solve is using the stored snapshot: the next pass re-collects
  }
  CollectedChallenge collected = std::move(*result);
  // ITEM 3 root sanity at detection: a root that is the page itself or that
  // covers most of the viewport is not a widget, so the challenge is refused
  // before any capture is stored (no challenge-ready event).
  if (!RootSanityProblem(ch->rule, collected).empty()) {
    RetireChallenge(ch, "root-sanity");
    return;
  }
  const bool same = ch->collected && ch->digest == collected.digest;
  ch->capture_ms =
      static_cast<int>((base::TimeTicks::Now() - started).InMilliseconds());
  ch->captured_at_ms = base::Time::Now().InMillisecondsSinceUnixEpoch();
  ch->collected = std::move(collected);
  if (same) {
    if (ch->state == "detected") {
      ch->state = "captured";
    }
    return;  // re-fire for the same live instance is suppressed
  }
  ch->digest = ch->collected->digest;
  ch->state_revision += 1;
  ch->state = "captured";
  EmitEvent("challenge-ready", *ch, std::string(), std::string());
}

void CaptchaRegistry::OnFrameGone(content::WebContents* contents,
                                  const std::string& frame_key) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  std::vector<Challenge*> doomed;
  for (auto& [id, challenge] : challenges_) {
    if (challenge->contents == contents &&
        challenge->frame_key == frame_key &&
        IsLiveState(challenge->state)) {
      doomed.push_back(challenge.get());
    }
  }
  for (Challenge* challenge : doomed) {
    RetireChallenge(challenge, "frame-gone");
  }
}

void CaptchaRegistry::OnPageReset(content::WebContents* contents) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  std::vector<Challenge*> doomed;
  for (auto& [id, challenge] : challenges_) {
    if (challenge->contents == contents && IsLiveState(challenge->state)) {
      doomed.push_back(challenge.get());
    }
  }
  for (Challenge* challenge : doomed) {
    RetireChallenge(challenge, "frame-gone");
  }
}

void CaptchaRegistry::OnTabGone(content::WebContents* contents,
                                CaptchaDetector* detector) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  std::vector<std::string> doomed;
  for (auto& [id, challenge] : challenges_) {
    if (challenge->contents == contents) {
      doomed.push_back(id);
    }
  }
  for (const std::string& id : doomed) {
    auto it = challenges_.find(id);
    if (it == challenges_.end()) {
      continue;
    }
    Challenge* challenge = it->second.get();
    const bool live = IsLiveState(challenge->state);
    AbortSolve(challenge, "tab-closed", "gone");
    // Never destroy an executor with its challenge while it may still be on
    // the stack: retire it and let the list clear on the next task.
    RetireExecutor(&challenge->executor);
    challenge->state = "gone";
    if (live) {
      EmitEvent("challenge-gone", *challenge, std::string(), "tab-closed");
    }
    challenges_.erase(it);  // the tab pointer must not outlive the tab
  }
  DetachLater(contents, detector);
}

// --- Challenges: retire -----------------------------------------------------------

void CaptchaRegistry::RetireChallenge(Challenge* challenge,
                                      const std::string& reason) {
  if (!challenge || !IsLiveState(challenge->state)) {
    return;
  }
  if (IsBusyState(challenge->state)) {
    // A slide run (or a crawl's finish) answers its own verdict shortly, so a
    // retirement waits for it; a crawl that only holds the press has nothing
    // to wait for and is aborted (and released) now.
    const bool crawl_holds_press = challenge->crawl_sampling ||
                                   challenge->crawl_parked ||
                                   challenge->program_parked;
    if (challenge->executor && challenge->state == "executing" &&
        !crawl_holds_press && reason != "tab-closed") {
      challenge->retire_after_solve = true;
      challenge->retire_reason = reason;
      return;
    }
    AbortSolve(challenge, reason, "gone");
  }
  challenge->state = "gone";
  challenge->collected.reset();
  challenge->digest.clear();
  EmitEvent("challenge-gone", *challenge, std::string(), reason);
}

void CaptchaRegistry::TrimChallenges() {
  while (challenges_.size() > kMaxChallenges) {
    auto doomed = challenges_.end();
    for (auto it = challenges_.begin(); it != challenges_.end(); ++it) {
      const Challenge& challenge = *it->second;
      if (!IsBusyState(challenge.state) && !challenge.executor &&
          !challenge.solve_callback && !IsLiveState(challenge.state)) {
        doomed = it;
        break;
      }
    }
    if (doomed == challenges_.end()) {
      return;  // everything is live or in flight
    }
    challenges_.erase(doomed);
  }
}

// --- Solve / cancel --------------------------------------------------------------

void CaptchaRegistry::DiagnoseRecheck(const std::string& challenge_id,
                                    ToolCallback callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  const auto it = challenges_.find(challenge_id);
  if (it == challenges_.end() || !IsLiveState(it->second->state)) {
    std::move(callback).Run(ToolResult::Error("challenge-gone"));
    return;
  }
  const Challenge& challenge = *it->second;
  if (diagnostics_in_flight_ >= 2 || IsBusyState(challenge.state) ||
      challenge.collect_in_flight) {
    std::move(callback).Run(ToolResult::Error("busy"));
    return;
  }
  if (!challenge.collected) {
    std::move(callback).Run(ToolResult::Error("capture-unavailable"));
    return;
  }
  if (!RootSanityProblem(challenge.rule, *challenge.collected).empty()) {
    std::move(callback).Run(ToolResult::Error("root-sanity"));
    return;
  }
  // Resolve the leased target again before using the saved raw tab pointer.
  content::WebContents* contents = SessionManager::FindTab(challenge.target_id);
  content::RenderFrameHost* frame =
      contents && contents == challenge.contents
          ? FindFrame(contents, challenge.frame_key)
          : nullptr;
  if (!frame || !frame->IsRenderFrameLive() || !frame->IsActive()) {
    std::move(callback).Run(ToolResult::Error("frame-gone"));
    return;
  }
  ++diagnostics_in_flight_;
  RecheckChallenge(
      frame, ToBindingSpec(challenge.rule), *challenge.collected,
      base::BindOnce(
          [](base::WeakPtr<CaptchaRegistry> registry, std::string id,
             std::string rule_hash, int64_t revision, int64_t captured_at,
             ToolCallback callback, RecheckResult result) {
            if (!registry) {
              return;
            }
            --registry->diagnostics_in_flight_;
            base::DictValue value = std::move(result.diagnostic);
            value.Set("challengeId", id);
            value.Set("ruleHash", rule_hash);
            value.Set("stateRevision", static_cast<int>(revision));
            value.Set("capturedAtMs", static_cast<double>(captured_at));
            value.Set(
                "captureAgeMs",
                std::max(0.0, base::Time::Now().InMillisecondsFSinceUnixEpoch() -
                                  captured_at));
            value.Set("fresh", result.fresh);
            value.Set("reason", result.reason);
            value.Set("acted", false);
            std::move(callback).Run(
                ToolResult::Json(base::Value(std::move(value))));
          },
          weak_factory_.GetWeakPtr(), challenge.id, challenge.rule_hash,
          challenge.state_revision, challenge.captured_at_ms,
          std::move(callback)),
      /*diagnostic=*/true);
}

void CaptchaRegistry::SolveChallenge(const base::DictValue& args,
                                     ToolCallback callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  const std::string* id = args.FindString("challengeId");
  const std::optional<int> revision = args.FindInt("stateRevision");
  const base::DictValue* solution = args.FindDict("solution");
  double slide_x_proportion = 0.0;
  if (!id || !revision || !solution ||
      !GetDouble(*solution, "slideXProportion", &slide_x_proportion)) {
    std::move(callback).Run(ToolResult::Error(
        "solve-captcha-challenge needs {challengeId, stateRevision, "
        "solution.slideXProportion}"));
    return;
  }
  const int verify_timeout_ms =
      std::clamp(args.FindInt("verifyTimeoutMs").value_or(
                     kDefaultVerifyTimeoutMs),
                 0, kMaxVerifyTimeoutMs);
  const int deadline_ms = std::clamp(
      args.FindInt("deadlineMs").value_or(kDefaultDeadlineMs),
      500, std::min(kMaxDeadlineMs, 15000));

  auto it = challenges_.find(*id);
  if (it == challenges_.end() || !IsLiveState(it->second->state)) {
    std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
        "error", false, "challenge-gone", 0, 0, 0, std::string()))));
    return;
  }
  Challenge* challenge = it->second.get();
  content::WebContents* contents = challenge->contents;
  if (IsBusyState(challenge->state)) {
    std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
        "error", false, "captcha-in-progress", challenge->capture_ms, 0, 0,
        std::string(), challenge->rule_hash))));
    return;
  }
  if (challenge->collect_in_flight) {
    std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
        "error", false, "challenge-capturing", challenge->capture_ms, 0, 0,
        std::string(), challenge->rule_hash))));
    return;
  }
  if (revision.value() < challenge->state_revision) {
    // An older view: answer stale, send no input (contract §2).
    std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
        "stale", false, std::string(), challenge->capture_ms, 0, 0,
        "older stateRevision", challenge->rule_hash))));
    return;
  }
  if (revision.value() > challenge->state_revision) {
    std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
        "error", false, "bad-solution", challenge->capture_ms, 0, 0,
        "stateRevision is ahead of the challenge",
        challenge->rule_hash))));
    return;
  }
  if (!std::isfinite(slide_x_proportion) || slide_x_proportion < 0.0 ||
      slide_x_proportion > 1.0) {
    std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
        "error", false, "bad-solution", challenge->capture_ms, 0, 0,
        std::string(), challenge->rule_hash))));
    return;
  }
  if (!challenge->collected) {
    std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
        "error", false, "capture-failed", challenge->capture_ms, 0, 0,
        std::string(), challenge->rule_hash))));
    return;
  }
  // ITEM 3 root sanity: re-checked here so a capture taken before a layout
  // change (or a bad rule) can never drive input.
  if (const std::string root_problem =
          RootSanityProblem(challenge->rule, *challenge->collected);
      !root_problem.empty()) {
    std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
        "error", false, root_problem, challenge->capture_ms, 0, 0,
        std::string(), challenge->rule_hash))));
    return;
  }
  content::RenderFrameHost* frame =
      FindFrame(contents, challenge->frame_key);
  if (!frame) {
    RetireChallenge(challenge, "frame-gone");
    std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
        "error", false, "challenge-gone", challenge->capture_ms, 0, 0,
        std::string(), challenge->rule_hash))));
    return;
  }
  challenge->state = "solving";
  challenge->solve_finished = false;
  challenge->retire_after_solve = false;
  challenge->solve_started = base::TimeTicks::Now();
  const uint64_t attempt = ++challenge->attempt;
  challenge->solve_callback = std::move(callback);
  EmitEvent("solve-started", *challenge, std::string(), std::string());
  challenge->solve_watchdog.Start(
      FROM_HERE, base::Milliseconds(deadline_ms) + base::Seconds(5),
      base::BindOnce(&CaptchaRegistry::OnSolveDeadline,
                    weak_factory_.GetWeakPtr(),
                     challenge->weak_factory.GetWeakPtr(), attempt));
  RecheckChallenge(frame, ToBindingSpec(challenge->rule),
                   *challenge->collected,
                   base::BindOnce(
                       &CaptchaRegistry::OnRechecked,
                       weak_factory_.GetWeakPtr(),
                        challenge->weak_factory.GetWeakPtr(),
                        attempt,
                       slide_x_proportion,
                       base::Milliseconds(verify_timeout_ms),
                       base::Milliseconds(deadline_ms)));
}

void CaptchaRegistry::OnRechecked(base::WeakPtr<Challenge> challenge,
                                  uint64_t attempt,
                                  double slide_x_proportion,
                                  base::TimeDelta verify_timeout,
                                  base::TimeDelta deadline,
                                  RecheckResult rechecked) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  Challenge* ch = challenge.get();
  if (!ch || ch->attempt != attempt || !ch->solve_callback || !IsBusyState(ch->state)) {
    return;  // the solve was aborted meanwhile (its caller was answered)
  }
  if (!rechecked.fresh) {
    const std::string why =
        rechecked.reason.empty() ? "image-changed" : rechecked.reason;
    if (why == "frame-gone") {
      AbortSolve(ch, "challenge-gone", "captured");
      RetireChallenge(ch, "frame-gone");
      return;
    }
    // Contract §2: a fresh digest that differs (or the widget moved,
    // changed, hid) is answered stale with NO input sent.
    ch->solve_watchdog.Stop();
    ch->solve_finished = true;
    const int64_t total_ms =
        ch->solve_started.is_null()
            ? 0
            : (base::TimeTicks::Now() - ch->solve_started).InMilliseconds();
    ToolCallback callback = std::move(ch->solve_callback);
    EmitEvent("solve-finished", *ch, "stale", why);
    ch->state = "captured";
    if (callback) {
      std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
          "stale", false, why, ch->capture_ms, 0, total_ms, std::string(),
          ch->rule_hash))));
    }
    StartCollect(ch);
    return;
  }
  // Executor reports only its final verdict; there is no phase notification
  // for an independently observable `verifying` state, so remain executing.
  if (!ch->collected) {
    AbortSolve(ch, "capture-failed", "captured");
    return;
  }
  const auto& geometry = ch->collected->geometry;
  const auto background = geometry.find("background");
  const auto piece = geometry.find("piece");
  const auto handle = geometry.find("handle");
  const auto track = geometry.find("track");
  if (background == geometry.end() || piece == geometry.end() ||
      handle == geometry.end() || track == geometry.end()) {
    AbortSolve(ch, "geometry-missing", "captured");
    return;
  }
  const std::optional<CaptchaSlideMath> math = BuildSlidePlan(
      slide_x_proportion, background->second.width, piece->second.width,
      handle->second.width,
      handle->second.x + handle->second.width / 2.0,
      handle->second.y + handle->second.height / 2.0, track->second.width,
      ch->rule.travel_direct);
  if (!math) {
    AbortSolve(ch, "geometry-missing", "captured");
    return;
  }
  content::RenderFrameHost* frame = FindFrame(ch->contents, ch->frame_key);
  if (!frame) {
    AbortSolve(ch, "challenge-gone", "gone");
    return;
  }
  CaptchaSlidePlan plan;
  plan.from_x = math->from_x;
  plan.from_y = math->from_y;
  plan.to_x = math->to_x;
  plan.to_y = math->to_y;
  plan.moves = math->moves;
  plan.hold_ms = math->hold_ms;
  CaptchaVerifySpec verify = ToVerifySpec(ch->rule);
  ch->state = "executing";
  ch->executor = std::make_unique<CaptchaExecutor>(ch->contents, frame);
  ch->executor->Run(
       plan, verify, verify_timeout, ch->solve_started + deadline,
       base::BindOnce(&CaptchaRegistry::OnSolved, weak_factory_.GetWeakPtr(),
                      ch->weak_factory.GetWeakPtr(), attempt));
}

// --- Crawl session (sample-captcha-trajectory / finish-captcha-crawl) ----------

bool CaptchaRegistry::AnyCrawlActive() const {
  for (const auto& [id, challenge] : challenges_) {
    if (challenge->crawl_sampling || challenge->crawl_parked ||
        challenge->crawl_finishing) {
      return true;
    }
  }
  return false;
}

void CaptchaRegistry::ClearCrawl(Challenge* challenge) {
  if (!challenge) {
    return;
  }
  challenge->crawl_safety.Stop();
  challenge->crawl_sampling = false;
  challenge->crawl_parked = false;
  challenge->crawl_finishing = false;
  challenge->crawl_samples.clear();
  challenge->crawl_last_px = 0;
  challenge->crawl_limit_px = 0;
  challenge->crawl_stop_reason.clear();
}

void CaptchaRegistry::SampleCaptchaTrajectory(const base::DictValue& args,
                                              ToolCallback callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  const std::string* id = args.FindString("challengeId");
  const std::optional<int> revision = args.FindInt("stateRevision");
  const std::optional<int> limit_given = args.FindInt("limitPx");
  const std::optional<int> step_given = args.FindInt("stepPx");
  double stop_proportion = -1.0;
  if (args.Find("stopProportion")) {
    if (!GetDouble(args, "stopProportion", &stop_proportion) ||
        !std::isfinite(stop_proportion) || stop_proportion < 0.0 ||
        stop_proportion > 1.0) {
      std::move(callback).Run(
          ToolResult::Error("stopProportion must be a number in 0..1"));
      return;
    }
  }
  if (!id || id->empty() || !revision) {
    std::move(callback).Run(ToolResult::Error(
        "sample-captcha-trajectory needs {challengeId, stateRevision}"));
    return;
  }
  if ((limit_given &&
       (limit_given.value() < 1 ||
        limit_given.value() > kMaxCrawlLimitPx)) ||
      (step_given && (step_given.value() < 1 ||
                      step_given.value() > kMaxCrawlStepPx))) {
    std::move(callback).Run(
        ToolResult::Error("limitPx must be 1..1200 and stepPx 1..50"));
    return;
  }
  if (AnyCrawlActive()) {
    // Contract: one sampling session at a time, browser-wide.
    std::move(callback).Run(ToolResult::Error("busy"));
    return;
  }
  auto it = challenges_.find(*id);
  if (it == challenges_.end() || !IsLiveState(it->second->state)) {
    std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
        "error", false, "challenge-gone", 0, 0, 0, std::string()))));
    return;
  }
  Challenge* challenge = it->second.get();
  if (IsBusyState(challenge->state) || challenge->collect_in_flight) {
    std::move(callback).Run(ToolResult::Error("busy"));
    return;
  }
  if (revision.value() < challenge->state_revision) {
    std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
        "stale", false, std::string(), challenge->capture_ms, 0, 0,
        "older stateRevision", challenge->rule_hash))));
    return;
  }
  if (revision.value() > challenge->state_revision) {
    std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
        "error", false, "bad-solution", challenge->capture_ms, 0, 0,
        "stateRevision is ahead of the challenge",
        challenge->rule_hash))));
    return;
  }
  if (!challenge->collected) {
    std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
        "error", false, "capture-failed", challenge->capture_ms, 0, 0,
        std::string(), challenge->rule_hash))));
    return;
  }
  if (const std::string root_problem =
          RootSanityProblem(challenge->rule, *challenge->collected);
      !root_problem.empty()) {
    std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
        "error", false, root_problem, challenge->capture_ms, 0, 0,
        std::string(), challenge->rule_hash))));
    return;
  }
  // Press point, sampled travel and step from the collected snapshot, exactly
  // like the solve reads its sizes (CSS px in the frame viewport).
  const auto& geometry = challenge->collected->geometry;
  const auto background = geometry.find("background");
  const auto handle = geometry.find("handle");
  const auto track = geometry.find("track");
  if (background == geometry.end() || handle == geometry.end() ||
      track == geometry.end()) {
    std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
        "error", false, "geometry-missing", challenge->capture_ms, 0, 0,
        std::string(), challenge->rule_hash))));
    return;
  }
  const std::optional<CaptchaCrawlMath> plan = BuildCrawlPlan(
      background->second.width, handle->second.width,
      handle->second.x + handle->second.width / 2.0,
      handle->second.y + handle->second.height / 2.0, track->second.width,
      limit_given.value_or(0), step_given.value_or(0));
  if (!plan) {
    std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
        "error", false, "geometry-missing", challenge->capture_ms, 0, 0,
        std::string(), challenge->rule_hash))));
    return;
  }
  content::RenderFrameHost* frame =
      FindFrame(challenge->contents, challenge->frame_key);
  if (!frame) {
    RetireChallenge(challenge, "frame-gone");
    std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
        "error", false, "challenge-gone", challenge->capture_ms, 0, 0,
        std::string(), challenge->rule_hash))));
    return;
  }
  challenge->state = "solving";
  challenge->solve_finished = false;
  challenge->retire_after_solve = false;
  challenge->solve_started = base::TimeTicks::Now();
  const uint64_t attempt = ++challenge->attempt;
  challenge->solve_callback = std::move(callback);
  // The event ring keeps its four types: a crawl attempt starts like a solve
  // and ends with the finish's own `solve-finished`; `reason` marks the start.
  EmitEvent("solve-started", *challenge, std::string(), "crawl");
  challenge->solve_watchdog.Start(
      FROM_HERE, base::Milliseconds(kCrawlSafetyMs) + base::Seconds(5),
      base::BindOnce(&CaptchaRegistry::OnSolveDeadline,
                     weak_factory_.GetWeakPtr(),
                     challenge->weak_factory.GetWeakPtr(), attempt));
  // The same freshness recheck the solve runs, before anything is pressed: a
  // changed picture, moved widget or dead frame answers stale with no input.
  RecheckChallenge(frame, ToBindingSpec(challenge->rule),
                   *challenge->collected,
                   base::BindOnce(&CaptchaRegistry::OnCrawlRechecked,
                                  weak_factory_.GetWeakPtr(),
                                  challenge->weak_factory.GetWeakPtr(), attempt,
                                  *plan, stop_proportion),
                   /*diagnostic=*/false);
}

void CaptchaRegistry::OnCrawlRechecked(base::WeakPtr<Challenge> challenge,
                                       uint64_t attempt,
                                       const CaptchaCrawlMath& plan,
                                       double stop_proportion,
                                       RecheckResult rechecked) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  Challenge* ch = challenge.get();
  if (!ch || ch->attempt != attempt || !ch->solve_callback ||
      !IsBusyState(ch->state)) {
    return;  // aborted meanwhile (its caller was answered)
  }
  if (!rechecked.fresh) {
    const std::string why =
        rechecked.reason.empty() ? "image-changed" : rechecked.reason;
    if (why == "frame-gone") {
      AbortSolve(ch, "challenge-gone", "captured");
      RetireChallenge(ch, "frame-gone");
      return;
    }
    // Contract §2: a fresh digest that differs (or a widget that moved,
    // changed or hid) is answered stale with NO input sent.
    ch->solve_watchdog.Stop();
    ch->solve_finished = true;
    const int64_t total_ms =
        ch->solve_started.is_null()
            ? 0
            : (base::TimeTicks::Now() - ch->solve_started).InMilliseconds();
    ToolCallback callback = std::move(ch->solve_callback);
    EmitEvent("solve-finished", *ch, "stale", why);
    ch->state = "captured";
    if (callback) {
      std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
          "stale", false, why, ch->capture_ms, 0, total_ms, std::string(),
          ch->rule_hash))));
    }
    StartCollect(ch);
    return;
  }
  if (!ch->collected) {
    AbortSolve(ch, "capture-failed", "captured");
    return;
  }
  content::RenderFrameHost* frame = FindFrame(ch->contents, ch->frame_key);
  if (!frame) {
    AbortSolve(ch, "challenge-gone", "gone");
    return;
  }
  CaptchaCrawlPlan crawl;
  crawl.from_x = plan.from_x;
  crawl.from_y = plan.from_y;
  crawl.limit_px = plan.limit_px;
  crawl.step_px = plan.step_px;
  crawl.hold_ms = kCrawlHoldMs;
  crawl.step_delay_ms = kCrawlStepDelayMs;
  crawl.piece_selector = ch->rule.binding.piece;
  crawl.stop_proportion = stop_proportion;
  // The background box the early stop compares against (the same capture the
  // reply's proportions come from).
  const auto bg = ch->collected->geometry.find("background");
  if (bg != ch->collected->geometry.end()) {
    crawl.background_x = bg->second.x;
    crawl.background_width = bg->second.width;
  }
  ch->state = "executing";
  ch->crawl_sampling = true;
  ch->crawl_limit_px = plan.limit_px;
  ch->executor = std::make_unique<CaptchaExecutor>(ch->contents, frame);
  ch->executor->RunCrawl(
      crawl, ch->solve_started + base::Milliseconds(kCrawlSafetyMs),
      base::BindOnce(&CaptchaRegistry::OnCrawlStarted,
                     weak_factory_.GetWeakPtr(),
                     ch->weak_factory.GetWeakPtr(), attempt));
}

void CaptchaRegistry::OnCrawlStarted(base::WeakPtr<Challenge> challenge,
                                     uint64_t attempt,
                                     CaptchaExecResult result) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  Challenge* ch = challenge.get();
  if (!ch) {
    return;
  }
  // The park report is the internal "parked" outcome AND the flag; treat
  // either as parked so a divergence can never send the samples into the
  // verdict path (which answers the Outcome envelope and releases the press).
  DCHECK_EQ(result.parked, result.outcome == "parked");
  if (!result.parked && result.outcome != "parked") {
    // The press was never parked (the crawl failed first): the ordinary
    // outcome path answers the sample caller and restores the challenge.
    OnSolved(challenge, attempt, std::move(result));
    return;
  }
  if (ch->attempt != attempt || !IsBusyState(ch->state) ||
      !ch->crawl_sampling) {
    return;  // aborted meanwhile (its caller was already answered)
  }
  ch->crawl_sampling = false;
  ch->crawl_parked = true;
  ch->crawl_samples = std::move(result.samples);
  ch->crawl_last_px = result.last_px;
  ch->crawl_stop_reason = result.stop_reason;
  // The sampling attempt's deadline no longer applies: the press stays down
  // until finish-captcha-crawl or the safety release below.
  ch->solve_watchdog.Stop();
  ch->crawl_safety.Start(
      FROM_HERE, base::Milliseconds(kCrawlSafetyMs),
      base::BindOnce(&CaptchaRegistry::OnCrawlSafetyTimeout,
                     weak_factory_.GetWeakPtr(),
                     ch->weak_factory.GetWeakPtr(), attempt));
  ToolCallback callback = std::move(ch->solve_callback);
  ch->solve_callback = ToolCallback();
  // Proportions are relative to the background box of the stored capture (the
  // frame the recheck just confirmed). No image, digest or selector leaves
  // the browser.
  const CaptchaBox* background = nullptr;
  if (ch->collected) {
    const auto it = ch->collected->geometry.find("background");
    if (it != ch->collected->geometry.end()) {
      background = &it->second;
    }
  }
  base::ListValue samples;
  // The reply is bounded by construction: the executor refuses a plan that
  // needs more than kMaxCaptchaCrawlSamples entries and stops at the bound,
  // and the loop below never serializes more (the DCHECK guards the contract).
  DCHECK_LE(ch->crawl_samples.size(),
            static_cast<size_t>(kMaxCaptchaCrawlSamples));
  const size_t reported =
      std::min(ch->crawl_samples.size(),
               static_cast<size_t>(kMaxCaptchaCrawlSamples));
  for (size_t i = 0; i < reported; ++i) {
    const CaptchaCrawlSample& sample = ch->crawl_samples[i];
    double proportion_x = 0.0;
    double proportion_y = 0.0;
    if (background) {
      proportion_x =
          CrawlProportion(sample.center_x, background->x, background->width);
      proportion_y =
          CrawlProportion(sample.center_y, background->y, background->height);
    }
    samples.Append(
        base::DictValue()
            .Set("px", sample.px)
            .Set("pieceCenter",
                 base::DictValue()
                     .Set("proportionX", proportion_x)
                     .Set("proportionY", proportion_y))
            .Set("rotationDeg", sample.rotation_deg));
  }
  if (!callback) {
    return;
  }
  base::DictValue value;
  value.Set("challengeId", ch->id);
  value.Set("pressed", true);
  value.Set("samples", std::move(samples));
  value.Set("lastPx", ch->crawl_last_px);
  value.Set("limitPx", ch->crawl_limit_px);
  value.Set("ruleHash", ch->rule_hash);
  // Why sampling stopped: "limit" (swept to limitPx) or "stopProportion"
  // (the early stop). The documented keys above keep their meaning.
  value.Set("stoppedBy", ch->crawl_stop_reason.empty()
                             ? "limit"
                             : ch->crawl_stop_reason);
  std::move(callback).Run(ToolResult::Json(base::Value(std::move(value))));
}

void CaptchaRegistry::OnCrawlSafetyTimeout(
    base::WeakPtr<Challenge> challenge,
    uint64_t attempt) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  Challenge* ch = challenge.get();
  if (!ch || ch->attempt != attempt || !ch->crawl_parked ||
      !IsBusyState(ch->state)) {
    return;
  }
  // Released and reported like a cancel: the abandoned press must never stay
  // down, and the challenge becomes solvable again.
  AbortSolve(ch, "crawl-timeout", "captured");
}

void CaptchaRegistry::FinishCaptchaCrawl(const base::DictValue& args,
                                         ToolCallback callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  const std::string* id = args.FindString("challengeId");
  if (!id || id->empty()) {
    std::move(callback).Run(
        ToolResult::Error("finish-captcha-crawl needs {challengeId}"));
    return;
  }
  auto it = challenges_.find(*id);
  if (it == challenges_.end() || !IsLiveState(it->second->state)) {
    std::move(callback).Run(ToolResult::Error("no-session"));
    return;
  }
  Challenge* ch = it->second.get();
  if (!ch->crawl_parked || !ch->executor) {
    std::move(callback).Run(ToolResult::Error("no-session"));
    return;
  }
  if (!ch->collected) {
    std::move(callback).Run(ToolResult::Error("capture-unavailable"));
    return;
  }
  if (!RootSanityProblem(ch->rule, *ch->collected).empty()) {
    std::move(callback).Run(ToolResult::Error("root-sanity"));
    return;
  }
  double target = ch->crawl_last_px;  // omitted: release where we are
  double given = 0.0;
  if (GetDouble(args, "targetPx", &given)) {
    if (!std::isfinite(given)) {
      std::move(callback).Run(
          ToolResult::Error("targetPx must be a finite number"));
      return;
    }
    target = std::clamp(given, 0.0, ch->crawl_limit_px);
  }
  const int verify_timeout_ms =
      std::clamp(args.FindInt("verifyTimeoutMs").value_or(
                     kDefaultVerifyTimeoutMs),
                 0, kMaxVerifyTimeoutMs);
  const int deadline_ms = std::clamp(
      args.FindInt("deadlineMs").value_or(kDefaultDeadlineMs), 500,
      std::min(kMaxDeadlineMs, 15000));

  ch->crawl_safety.Stop();
  ch->crawl_parked = false;
  ch->crawl_finishing = true;
  ch->crawl_samples.clear();
  // totalMs covers this call (the swing, the pause and the verdict);
  // executeMs covers press..release, i.e. the whole held gesture including the
  // sampling, which is what the truthful timing is.
  ch->solve_started = base::TimeTicks::Now();
  ch->solve_finished = false;
  const uint64_t attempt = ++ch->attempt;
  ch->solve_callback = std::move(callback);
  const CaptchaVerifySpec verify = ToVerifySpec(ch->rule);
  ch->solve_watchdog.Start(
      FROM_HERE, base::Milliseconds(deadline_ms) + base::Seconds(5),
      base::BindOnce(&CaptchaRegistry::OnSolveDeadline,
                     weak_factory_.GetWeakPtr(),
                     ch->weak_factory.GetWeakPtr(), attempt));
  ch->state = "executing";
  ch->executor->FinishCrawl(
      target, verify, base::Milliseconds(verify_timeout_ms),
      ch->solve_started + base::Milliseconds(deadline_ms),
      base::BindOnce(&CaptchaRegistry::OnSolved, weak_factory_.GetWeakPtr(),
                     ch->weak_factory.GetWeakPtr(), attempt));
}

// --- Reset (reset-captcha-challenge) -------------------------------------------

struct CaptchaRegistry::ResetWait {
  std::string id;              // the challenge the click was aimed at
  std::string rule_hash;       // its rule identity (ITEM 3)
  std::string background_b64;  // encoded background bytes at click time
  std::string digest;          // internal digest fallback (never returned)
  base::WeakPtr<Challenge> challenge;
  base::TimeTicks started;
  base::TimeTicks deadline;
  ToolCallback callback;
};

void CaptchaRegistry::ResetChallenge(const base::DictValue& args,
                                     ToolCallback callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  const std::string* id = args.FindString("challengeId");
  const std::string* selector = args.FindString("selector");
  if (!id || id->empty()) {
    std::move(callback).Run(
        ToolResult::Error("reset-captcha-challenge needs {challengeId, "
                          "selector}"));
    return;
  }
  if (!selector || !IsValidCaptchaActionSelector(*selector)) {
    std::move(callback).Run(ToolResult::Error(
        "selector must be 1..512 characters of selector data (no control "
        "characters)"));
    return;
  }
  const int wait_ms =
      std::clamp(args.FindInt("waitMs").value_or(kDefaultResetWaitMs),
                 kMinResetWaitMs, kMaxResetWaitMs);
  auto it = challenges_.find(*id);
  if (it == challenges_.end()) {
    std::move(callback).Run(
        ToolResult::Error("challenge-not-found: " + *id));
    return;
  }
  Challenge* challenge = it->second.get();
  if (!IsLiveState(challenge->state)) {
    std::move(callback).Run(ToolResult::Error("challenge-gone: " + *id));
    return;
  }
  // Never steal a session: a solve, a crawl (sampling, parked or finishing) or
  // a capture in flight owns the input (and the tab lock) of this tab.
  if (IsBusyState(challenge->state) || challenge->collect_in_flight ||
      !LockStatusOf(challenge->contents).empty() ||
      diagnostics_in_flight_ > 0) {
    std::move(callback).Run(ToolResult::Error("busy"));
    return;
  }
  if (!challenge->collected) {
    std::move(callback).Run(ToolResult::Error("capture-unavailable"));
    return;
  }
  if (!RootSanityProblem(challenge->rule, *challenge->collected).empty()) {
    std::move(callback).Run(ToolResult::Error("root-sanity"));
    return;
  }
  content::RenderFrameHost* frame =
      FindFrame(challenge->contents, challenge->frame_key);
  if (!frame) {
    std::move(callback).Run(ToolResult::Error("frame-gone"));
    return;
  }
  // Baseline before the click: the stored background's encoded bytes (the same
  // bytes the recheck compares). The digest is the fallback when the role has
  // no encoded image.
  auto wait = std::make_shared<ResetWait>();
  wait->id = challenge->id;
  wait->rule_hash = challenge->rule_hash;
  const auto background = challenge->collected->images.find("background");
  if (background != challenge->collected->images.end()) {
    wait->background_b64 = background->second.b64;
  }
  wait->digest = challenge->digest;
  wait->challenge = challenge->weak_factory.GetWeakPtr();
  wait->callback = std::move(callback);
  // The click runs in its own executor (never the challenge's solve/crawl
  // slot, which a concurrent solve could overwrite); the callback owns it and
  // retires it on the next task.
  auto executor =
      std::make_unique<CaptchaExecutor>(challenge->contents, frame);
  CaptchaExecutor* click = executor.get();
  click->RunClick(
      *selector,
      base::TimeTicks::Now() + base::Milliseconds(kResetClickCapMs),
      base::BindOnce(&CaptchaRegistry::OnResetClicked,
                     weak_factory_.GetWeakPtr(), std::move(executor),
                     std::move(wait), wait_ms));
}

void CaptchaRegistry::OnResetClicked(std::unique_ptr<CaptchaExecutor> executor,
                                     std::shared_ptr<ResetWait> wait,
                                     int wait_ms,
                                     CaptchaExecResult result) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  // Never destroy an executor from inside its own callback.
  RetireExecutor(&executor);
  if (!wait || !wait->callback) {
    return;  // the caller went away
  }
  if (result.outcome != "clicked") {
    ToolCallback callback = std::move(wait->callback);
    wait->callback = ToolCallback();
    std::string reason =
        result.reason.empty() ? result.outcome : result.reason;
    std::move(callback).Run(ToolResult::Error(
        result.detail.empty()
            ? base::StrCat({"click-failed: ", reason})
            : base::StrCat({"click-failed: ", reason, " (", result.detail,
                            ")"})));
    return;
  }
  const base::TimeTicks now = base::TimeTicks::Now();
  wait->started = now;
  wait->deadline = now + base::Milliseconds(wait_ms);
  PollResetWait(wait);  // the bytes may already differ (fast recollect)
}

void CaptchaRegistry::PollResetWait(std::shared_ptr<ResetWait> wait) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (!wait || !wait->callback) {
    return;
  }
  const base::TimeTicks now = base::TimeTicks::Now();
  Challenge* ch = wait->challenge.get();
  bool changed = false;
  // A challenge that retired (or went gone) during the wait no longer
  // describes the live widget: its capture is stale by definition.
  if (!ch || !IsLiveState(ch->state)) {
    changed = true;
  } else if (ch->collected) {
    const auto background = ch->collected->images.find("background");
    const std::string* current =
        background != ch->collected->images.end() ? &background->second.b64
                                                  : nullptr;
    if (!wait->background_b64.empty() && current && !current->empty()) {
      changed = *current != wait->background_b64;
    } else {
      changed = ch->digest != wait->digest;
    }
  }
  if (!changed && now < wait->deadline) {
    base::SequencedTaskRunner::GetCurrentDefault()->PostDelayedTask(
        FROM_HERE,
        base::BindOnce(&CaptchaRegistry::PollResetWait,
                       weak_factory_.GetWeakPtr(), wait),
        base::Milliseconds(kResetPollMs));
    return;
  }
  ToolCallback callback = std::move(wait->callback);
  wait->callback = ToolCallback();
  base::DictValue value;
  value.Set("challengeId", wait->id);
  value.Set("ruleHash", wait->rule_hash);
  value.Set("clicked", true);
  value.Set("changed", changed);
  value.Set("waitedMs",
            static_cast<int>((now - wait->started).InMilliseconds()));
  std::move(callback).Run(ToolResult::Json(base::Value(std::move(value))));
}

// --- Element reads and captures (ITEM 4 / ITEM 5) -------------------------------

namespace {

// How a collection error surfaces in the element tools (the existing slugs).
const char* ElementErrorSlug(CollectError error) {
  switch (error) {
    case CollectError::kFrameGone:
      return "frame-gone";
    case CollectError::kBadSelector:
      return "bad-selector";
    case CollectError::kTooManyElements:
      return "too-many-elements";
    case CollectError::kElementTooLarge:
      return "element-too-large";
    case CollectError::kCaptureFailed:
      return "capture-failed";
  }
  return "capture-failed";
}

// Parses {challengeId, selectors[1..8]} and validates every selector as data
// (the same rules as the action selectors, <= 512 chars).
bool ParseElementArgs(const base::DictValue& args,
                      std::string* id,
                      std::vector<std::string>* selectors,
                      ToolResult* error) {
  const std::string* found_id = args.FindString("challengeId");
  const base::ListValue* list = args.FindList("selectors");
  if (!found_id || found_id->empty() || !list || list->empty() ||
      list->size() > 8) {
    *error = ToolResult::Error(
        "needs {challengeId, selectors[1..8]}");
    return false;
  }
  std::vector<std::string> parsed;
  for (const base::Value& item : *list) {
    const std::string* selector = item.GetIfString();
    if (!selector || !IsValidCaptchaActionSelector(*selector)) {
      *error = ToolResult::Error(
          "selectors must be 1..512 characters of selector data");
      return false;
    }
    parsed.push_back(*selector);
  }
  *id = *found_id;
  *selectors = std::move(parsed);
  return true;
}

}  // namespace

std::string CaptchaRegistry::ElementToolProblem(
    Challenge* challenge,
    content::RenderFrameHost** frame) {
  if (!challenge->collected) {
    return "capture-unavailable";
  }
  if (!RootSanityProblem(challenge->rule, *challenge->collected).empty()) {
    return "root-sanity";
  }
  content::RenderFrameHost* found =
      FindFrame(challenge->contents, challenge->frame_key);
  if (!found || !found->IsRenderFrameLive() || !found->IsActive()) {
    return "frame-gone";
  }
  *frame = found;
  return std::string();
}

void CaptchaRegistry::ReadElements(const base::DictValue& args,
                                   ToolCallback callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  std::string id;
  std::vector<std::string> selectors;
  ToolResult error;
  if (!ParseElementArgs(args, &id, &selectors, &error)) {
    std::move(callback).Run(std::move(error));
    return;
  }
  const bool all = args.FindBool("all").value_or(false);
  auto it = challenges_.find(id);
  if (it == challenges_.end()) {
    std::move(callback).Run(ToolResult::Error("challenge-not-found: " + id));
    return;
  }
  Challenge* challenge = it->second.get();
  if (!IsLiveState(challenge->state)) {
    std::move(callback).Run(ToolResult::Error("challenge-gone: " + id));
    return;
  }
  content::RenderFrameHost* frame = nullptr;
  const std::string problem = ElementToolProblem(challenge, &frame);
  if (!problem.empty()) {
    std::move(callback).Run(ToolResult::Error(problem));
    return;
  }
  // ITEM 4: at most ten reads per second per challenge.
  if (!CaptchaRateAllow(&challenge->element_reads, base::TimeTicks::Now(),
                        base::Seconds(1), 10)) {
    std::move(callback).Run(ToolResult::Error("rate-limited"));
    return;
  }
  const std::string challenge_id = challenge->id;
  const std::string rule_hash = challenge->rule_hash;
  ReadCaptchaElements(
      frame, challenge->rule.detect.root, selectors, all,
      base::BindOnce(
          [](std::string challenge_id, std::string rule_hash,
             ToolCallback callback,
             base::expected<std::vector<CaptchaElementRef>, CollectError>
                 result) {
            if (!result.has_value()) {
              std::move(callback).Run(
                  ToolResult::Error(ElementErrorSlug(result.error())));
              return;
            }
            base::ListValue elements;
            for (const CaptchaElementRef& ref : *result) {
              elements.Append(
                  base::DictValue()
                      .Set("selectorIndex", ref.selector_index)
                      .Set("index", ref.index)
                      .Set("count", ref.count)
                      .Set("rect",
                           base::DictValue()
                               .Set("x", ref.box.x)
                               .Set("y", ref.box.y)
                               .Set("w", ref.box.width)
                               .Set("h", ref.box.height))
                      .Set("angleDeg", ref.angle_deg)
                      .Set("visible", ref.visible)
                      .Set("canvasHash", ref.canvas_hash)
                      .Set("imgSrcLen", ref.img_src_len));
            }
            base::DictValue value;
            value.Set("challengeId", challenge_id);
            value.Set("ruleHash", rule_hash);
            value.Set("elements", std::move(elements));
            std::move(callback).Run(
                ToolResult::Json(base::Value(std::move(value))));
          },
          challenge_id, rule_hash, std::move(callback)));
}

void CaptchaRegistry::CaptureElements(const base::DictValue& args,
                                      ToolCallback callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  std::string id;
  std::vector<std::string> selectors;
  ToolResult error;
  if (!ParseElementArgs(args, &id, &selectors, &error)) {
    std::move(callback).Run(std::move(error));
    return;
  }
  std::string mode = "rendered";
  if (const std::string* given = args.FindString("mode")) {
    if (*given != "rendered" && *given != "source") {
      std::move(callback).Run(
          ToolResult::Error("mode is \"rendered\" or \"source\""));
      return;
    }
    mode = *given;
  }
  auto it = challenges_.find(id);
  if (it == challenges_.end()) {
    std::move(callback).Run(ToolResult::Error("challenge-not-found: " + id));
    return;
  }
  Challenge* challenge = it->second.get();
  if (!IsLiveState(challenge->state)) {
    std::move(callback).Run(ToolResult::Error("challenge-gone: " + id));
    return;
  }
  content::RenderFrameHost* frame = nullptr;
  const std::string problem = ElementToolProblem(challenge, &frame);
  if (!problem.empty()) {
    std::move(callback).Run(ToolResult::Error(problem));
    return;
  }
  // ITEM 5: at most thirty captures per minute per challenge.
  if (!CaptchaRateAllow(&challenge->element_captures, base::TimeTicks::Now(),
                        base::Minutes(1), 30)) {
    std::move(callback).Run(ToolResult::Error("rate-limited"));
    return;
  }
  const std::string challenge_id = challenge->id;
  const std::string rule_hash = challenge->rule_hash;
  CaptureCaptchaElements(
      frame, challenge->rule.detect.root, selectors, mode,
      base::BindOnce(
          [](std::string challenge_id, std::string rule_hash,
             ToolCallback callback,
             base::expected<std::vector<CaptchaElementImage>, CollectError>
                 result) {
            if (!result.has_value()) {
              std::move(callback).Run(
                  ToolResult::Error(ElementErrorSlug(result.error())));
              return;
            }
            base::ListValue images;
            for (const CaptchaElementImage& image : *result) {
              images.Append(base::DictValue()
                                 .Set("index", image.index)
                                 .Set("selectorIndex", image.selector_index)
                                 .Set("mime", image.mime)
                                 .Set("b64", image.b64)
                                 .Set("width", image.width)
                                 .Set("height", image.height)
                                 .Set("source", image.source));
            }
            base::DictValue value;
            value.Set("challengeId", challenge_id);
            value.Set("ruleHash", rule_hash);
            value.Set("images", std::move(images));
            std::move(callback).Run(
                ToolResult::Json(base::Value(std::move(value))));
          },
          challenge_id, rule_hash, std::move(callback)));
}

// --- Gesture programs (ITEM 6) --------------------------------------------------

namespace {

// Builds the verify spec of a gesture call: the `verify` object's aliases (the
// same shape the rule takes), or the rule's own markers when absent.
bool BuildGestureVerify(const base::DictValue& args,
                        const CaptchaRule& rule,
                        CaptchaVerifySpec* spec,
                        std::string* error) {
  const base::DictValue* verify = args.FindDict("verify");
  if (!verify) {
    *spec = ToVerifySpec(rule);
    return true;
  }
  CaptchaMarkerRule success;
  CaptchaMarkerRule failure;
  if (!ParseCaptchaVerifyOverride(*verify, &success, &failure, error)) {
    return false;
  }
  CaptchaRule copy = rule;
  copy.success = success;
  copy.failure = failure;
  copy.has_success = !success.empty();
  copy.has_failure = !failure.empty();
  *spec = ToVerifySpec(copy);
  return true;
}

}  // namespace

bool CaptchaRegistry::AnyProgramActive() const {
  for (const auto& [id, challenge] : challenges_) {
    if (challenge->program_running || challenge->program_parked) {
      return true;
    }
  }
  return false;
}

bool CaptchaRegistry::AnyInputActive() const {
  for (const auto& [id, challenge] : challenges_) {
    if (challenge->input_active) {
      return true;
    }
  }
  return false;
}

void CaptchaRegistry::ClearProgram(Challenge* challenge) {
  if (!challenge) {
    return;
  }
  challenge->program_safety.Stop();
  challenge->program_running = false;
  challenge->program_parked = false;
  challenge->program_caller_class.clear();
  challenge->input_active = false;
}

void CaptchaRegistry::LogGestureAudit(GestureAudit audit) {
  // Metadata only, VLOG: no image, hash or page-provided string is logged.
  VLOG(1) << "captcha-gesture caller=" << audit.caller_class
          << " challenge=" << audit.challenge_id << " rule=" << audit.rule_id
          << " ruleHash=" << audit.rule_hash << " tool=" << audit.tool
          << " steps=" << audit.steps << " box=" << audit.min_x << ","
          << audit.min_y << ".." << audit.max_x << "," << audit.max_y
          << " outcome=" << audit.outcome;
  gesture_audit_.push_back(std::move(audit));
  while (gesture_audit_.size() > 64) {
    gesture_audit_.pop_front();
  }
}

void CaptchaRegistry::RunGesture(const base::DictValue& args,
                                 std::string_view caller_class,
                                 ToolCallback callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  const std::string* id = args.FindString("challengeId");
  const std::string* anchor = args.FindString("anchor");
  const base::ListValue* steps_value = args.FindList("steps");
  if (!id || id->empty() || !anchor ||
      !IsValidCaptchaActionSelector(*anchor) || !steps_value) {
    std::move(callback).Run(ToolResult::Error(
        "run-captcha-gesture needs {challengeId, anchor, steps}"));
    return;
  }
  std::vector<CaptchaProgramStep> steps;
  std::string error;
  if (!ParseCaptchaProgramSteps(*steps_value, &steps, &error) ||
      !CaptchaProgramWellFormed(steps, /*is_continue=*/false, &error)) {
    std::move(callback).Run(
        ToolResult::Error(base::StrCat({"bad-program: ", error})));
    return;
  }
  base::TimeDelta waits;
  if (!CaptchaProgramWaitsFit(steps, &waits)) {
    std::move(callback).Run(
        ToolResult::Error("bad-program: the waits exceed 15s of active time"));
    return;
  }
  auto it = challenges_.find(*id);
  if (it == challenges_.end()) {
    std::move(callback).Run(ToolResult::Error("challenge-not-found: " + *id));
    return;
  }
  Challenge* challenge = it->second.get();
  if (!IsLiveState(challenge->state)) {
    std::move(callback).Run(ToolResult::Error("challenge-gone: " + *id));
    return;
  }
  // One active gesture browser-wide; a live solve/crawl/capture also owns the
  // input of this tab.
  if (IsBusyState(challenge->state) || challenge->collect_in_flight ||
      AnyCrawlActive() || AnyProgramActive() || AnyInputActive() ||
      diagnostics_in_flight_ > 0) {
    std::move(callback).Run(ToolResult::Error("busy"));
    return;
  }
  content::RenderFrameHost* frame = nullptr;
  const std::string problem = ElementToolProblem(challenge, &frame);
  if (!problem.empty()) {
    std::move(callback).Run(ToolResult::Error(problem));
    return;
  }
  // <=3 acted attempts per challenge per 10 minutes. An admitted program counts
  // as an attempt (it may press): fail closed.
  if (!CaptchaRateAllow(&challenge->acted_attempts, base::TimeTicks::Now(),
                        base::Minutes(10), 3)) {
    std::move(callback).Run(ToolResult::Error("attempt-cap"));
    return;
  }
  CaptchaVerifySpec verify;
  if (!BuildGestureVerify(args, challenge->rule, &verify, &error)) {
    std::move(callback).Run(
        ToolResult::Error(base::StrCat({"bad-verify: ", error})));
    return;
  }
  CaptchaGestureProgram program;
  program.anchor_selector = *anchor;
  program.root_selector = challenge->rule.detect.root;
  program.steps = std::move(steps);
  challenge->state = "executing";
  challenge->solve_finished = false;
  challenge->retire_after_solve = false;
  challenge->solve_started = base::TimeTicks::Now();
  const uint64_t attempt = ++challenge->attempt;
  challenge->solve_callback = std::move(callback);
  challenge->program_running = true;
  challenge->program_parked = false;
  challenge->program_anchor = *anchor;
  challenge->program_caller_class = std::string(caller_class);
  challenge->solve_watchdog.Start(
      FROM_HERE, kCaptchaActiveGestureLimit + base::Seconds(5),
      base::BindOnce(&CaptchaRegistry::OnSolveDeadline,
                     weak_factory_.GetWeakPtr(),
                     challenge->weak_factory.GetWeakPtr(), attempt));
  challenge->executor =
      std::make_unique<CaptchaExecutor>(challenge->contents, frame);
  challenge->executor->RunProgram(
      program, verify, base::TimeTicks::Now() + kCaptchaActiveGestureLimit,
      base::BindOnce(&CaptchaRegistry::OnProgramResult,
                     weak_factory_.GetWeakPtr(),
                     challenge->weak_factory.GetWeakPtr(), attempt,
                     std::string(caller_class),
                     std::string("run-captcha-gesture")));
}

void CaptchaRegistry::ContinueGesture(const base::DictValue& args,
                                      std::string_view caller_class,
                                      ToolCallback callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  const std::string* id = args.FindString("challengeId");
  const base::ListValue* steps_value = args.FindList("steps");
  if (!id || id->empty() || !steps_value) {
    std::move(callback).Run(ToolResult::Error(
        "continue-captcha-gesture needs {challengeId, steps}"));
    return;
  }
  auto it = challenges_.find(*id);
  if (it == challenges_.end() || !IsLiveState(it->second->state)) {
    std::move(callback).Run(ToolResult::Error("no-session"));
    return;
  }
  Challenge* challenge = it->second.get();
  if (!challenge->program_parked || !challenge->executor) {
    std::move(callback).Run(ToolResult::Error("no-session"));
    return;
  }
  std::vector<CaptchaProgramStep> steps;
  std::string error;
  if (!ParseCaptchaProgramSteps(*steps_value, &steps, &error) ||
      !CaptchaProgramWellFormed(steps, /*is_continue=*/true, &error)) {
    std::move(callback).Run(
        ToolResult::Error(base::StrCat({"bad-program: ", error})));
    return;
  }
  base::TimeDelta waits;
  if (!CaptchaProgramWaitsFit(steps, &waits)) {
    std::move(callback).Run(
        ToolResult::Error("bad-program: the waits exceed 15s of active time"));
    return;
  }
  if (!challenge->collected ||
      !RootSanityProblem(challenge->rule, *challenge->collected).empty()) {
    std::move(callback).Run(ToolResult::Error("root-sanity"));
    return;
  }
  CaptchaVerifySpec verify;
  if (!BuildGestureVerify(args, challenge->rule, &verify, &error)) {
    std::move(callback).Run(
        ToolResult::Error(base::StrCat({"bad-verify: ", error})));
    return;
  }
  CaptchaGestureProgram program;
  program.anchor_selector = challenge->program_anchor;
  program.root_selector = challenge->rule.detect.root;
  program.steps = std::move(steps);
  challenge->program_safety.Stop();
  challenge->program_parked = false;
  challenge->program_running = true;
  challenge->solve_started = base::TimeTicks::Now();
  challenge->solve_finished = false;
  const uint64_t attempt = ++challenge->attempt;
  challenge->solve_callback = std::move(callback);
  challenge->program_caller_class = std::string(caller_class);
  challenge->solve_watchdog.Start(
      FROM_HERE, kCaptchaActiveGestureLimit + base::Seconds(5),
      base::BindOnce(&CaptchaRegistry::OnSolveDeadline,
                     weak_factory_.GetWeakPtr(),
                     challenge->weak_factory.GetWeakPtr(), attempt));
  challenge->state = "executing";
  challenge->executor->ContinueProgram(
      program, verify, base::TimeTicks::Now() + kCaptchaActiveGestureLimit,
      base::BindOnce(&CaptchaRegistry::OnProgramResult,
                     weak_factory_.GetWeakPtr(),
                     challenge->weak_factory.GetWeakPtr(), attempt,
                     std::string(caller_class),
                     std::string("continue-captcha-gesture")));
}

void CaptchaRegistry::OnProgramResult(base::WeakPtr<Challenge> challenge,
                                      uint64_t attempt,
                                      std::string caller_class,
                                      std::string tool,
                                      CaptchaExecResult result) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  Challenge* ch = challenge.get();
  if (!ch) {
    return;
  }
  GestureAudit audit;
  audit.caller_class = caller_class;
  audit.challenge_id = ch->id;
  audit.rule_id = ch->rule_id;
  audit.rule_hash = ch->rule_hash;
  audit.tool = std::move(tool);
  audit.steps = static_cast<size_t>(result.program_steps);
  audit.min_x = result.program_box_min_x;
  audit.min_y = result.program_box_min_y;
  audit.max_x = result.program_box_max_x;
  audit.max_y = result.program_box_max_y;
  audit.outcome = result.outcome;
  LogGestureAudit(std::move(audit));
  if (result.program_parked) {
    if (ch->attempt != attempt || !IsBusyState(ch->state)) {
      return;
    }
    ch->program_running = false;
    ch->program_parked = true;
    ch->solve_watchdog.Stop();
    // The parked budget (30 s) replaces the active one.
    ch->program_safety.Start(
        FROM_HERE, kCaptchaParkedGestureLimit,
        base::BindOnce(&CaptchaRegistry::OnProgramSafetyTimeout,
                       weak_factory_.GetWeakPtr(),
                       ch->weak_factory.GetWeakPtr(), attempt));
    ToolCallback callback = std::move(ch->solve_callback);
    ch->solve_callback = ToolCallback();
    if (!callback) {
      return;
    }
    base::ListValue reads;
    for (const std::string& entry_json : result.program_reads) {
      // Each entry is the compact JSON object the executor serialized (the
      // numeric read shape); parse it once for the reply array.
      std::optional<base::Value> entry =
          base::JSONReader::Read(entry_json, base::JSON_PARSE_RFC);
      if (entry) {
        reads.Append(std::move(*entry));
      }
    }
    base::DictValue value;
    value.Set("challengeId", ch->id);
    value.Set("ruleHash", ch->rule_hash);
    value.Set("parked", true);
    value.Set("lastIndex", result.program_last_index);
    value.Set("reads", std::move(reads));
    std::move(callback).Run(ToolResult::Json(base::Value(std::move(value))));
    return;
  }
  // A released program's verdict (or an error) takes the ordinary Outcome
  // path: OnSolved answers it, unlocks the tab and retires the executor.
  OnSolved(challenge, attempt, std::move(result));
}

void CaptchaRegistry::OnProgramSafetyTimeout(
    base::WeakPtr<Challenge> challenge,
    uint64_t attempt) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  Challenge* ch = challenge.get();
  if (!ch || ch->attempt != attempt || !ch->program_parked) {
    return;
  }
  // The abandoned parked program is released and the challenge unlocked.
  AbortSolve(ch, "gesture-timeout", "captured");
}

void CaptchaRegistry::DiscoverWidget(const base::DictValue& args,
                                     ToolCallback callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  const std::string* target = args.FindString("targetId");
  if (!target || target->empty()) {
    std::move(callback).Run(
        ToolResult::Error("discover-captcha-widget needs {targetId}"));
    return;
  }
  const int max_candidates =
      std::clamp(args.FindInt("maxCandidates").value_or(3), 1, 8);
  content::WebContents* contents = SessionManager::FindTab(*target);
  if (!contents) {
    std::move(callback).Run(
        ToolResult::Error("tab-not-found: " + *target));
    return;
  }
  content::RenderFrameHost* main = contents->GetPrimaryMainFrame();
  if (!main || !main->IsRenderFrameLive()) {
    std::move(callback).Run(ToolResult::Error("frame-gone"));
    return;
  }
  // Read-only, but never in the middle of a solve/crawl/program (the tab lock)
  // or while another discovery of the same tab is still running.
  if (!LockStatusOf(contents).empty() || discover_in_flight_.contains(*target)) {
    std::move(callback).Run(ToolResult::Error("busy"));
    return;
  }
  // <=5 calls/minute per tab.
  if (!CaptchaRateAllow(&discover_calls_[*target], base::TimeTicks::Now(),
                        base::Minutes(1), 5)) {
    std::move(callback).Run(ToolResult::Error("rate-limited"));
    return;
  }
  if (discover_calls_.size() > 64) {
    for (auto it = discover_calls_.begin(); it != discover_calls_.end();) {
      if (it->second.empty()) {
        it = discover_calls_.erase(it);
      } else {
        ++it;
      }
    }
    while (discover_calls_.size() > 64) {
      discover_calls_.erase(discover_calls_.begin());
    }
  }
  discover_in_flight_.insert(*target);
  DiscoverCaptchaWidgets(
      contents, max_candidates,
      base::BindOnce(
          [](base::WeakPtr<CaptchaRegistry> registry, std::string target_id,
             ToolCallback callback, base::ListValue frames) {
            if (!registry) {
              return;
            }
            registry->discover_in_flight_.erase(target_id);
            base::DictValue value;
            value.Set("targetId", target_id);
            value.Set("frames", std::move(frames));
            std::move(callback).Run(
                ToolResult::Json(base::Value(std::move(value))));
          },
          weak_factory_.GetWeakPtr(), *target, std::move(callback)));
}

void CaptchaRegistry::TypeText(const base::DictValue& args,
                               ToolCallback callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  const std::string* id = args.FindString("challengeId");
  const std::string* text = args.FindString("text");
  const std::string* selector = args.FindString("selector");
  const std::string* submit = args.FindString("submit");
  if (!id || id->empty()) {
    std::move(callback).Run(
        ToolResult::Error("type-captcha-text needs {challengeId, text}"));
    return;
  }
  if (!text || !IsValidCaptchaTypedText(*text)) {
    std::move(callback).Run(ToolResult::Error(
        "bad-text: text is 1..512 printable characters"));
    return;
  }
  if (selector && !selector->empty() &&
      !IsValidCaptchaActionSelector(*selector)) {
    std::move(callback).Run(ToolResult::Error("bad-selector"));
    return;
  }
  if (submit && !submit->empty() && !IsValidCaptchaActionSelector(*submit)) {
    std::move(callback).Run(ToolResult::Error("bad-selector"));
    return;
  }
  auto it = challenges_.find(*id);
  if (it == challenges_.end()) {
    std::move(callback).Run(ToolResult::Error("challenge-not-found: " + *id));
    return;
  }
  Challenge* challenge = it->second.get();
  if (!IsLiveState(challenge->state)) {
    std::move(callback).Run(ToolResult::Error("challenge-gone: " + *id));
    return;
  }
  if (IsBusyState(challenge->state) || challenge->collect_in_flight ||
      AnyCrawlActive() || AnyProgramActive() || AnyInputActive() ||
      diagnostics_in_flight_ > 0) {
    std::move(callback).Run(ToolResult::Error("busy"));
    return;
  }
  content::RenderFrameHost* frame = nullptr;
  const std::string problem = ElementToolProblem(challenge, &frame);
  if (!problem.empty()) {
    std::move(callback).Run(ToolResult::Error(problem));
    return;
  }
  // Acting tools share the 3-per-10-minute acted-attempt window, plus the
  // <=3 calls/minute admission of the text/token tools.
  if (!CaptchaRateAllow(&challenge->acted_attempts, base::TimeTicks::Now(),
                        base::Minutes(10), 3)) {
    std::move(callback).Run(ToolResult::Error("attempt-cap"));
    return;
  }
  if (!CaptchaRateAllow(&challenge->text_calls, base::TimeTicks::Now(),
                        base::Minutes(1), 3)) {
    std::move(callback).Run(ToolResult::Error("rate-limited"));
    return;
  }
  challenge->state = "executing";
  challenge->solve_finished = false;
  challenge->retire_after_solve = false;
  challenge->solve_started = base::TimeTicks::Now();
  challenge->input_active = true;
  const uint64_t attempt = ++challenge->attempt;
  challenge->solve_callback = std::move(callback);
  challenge->solve_watchdog.Start(
      FROM_HERE, kCaptchaActiveGestureLimit + base::Seconds(5),
      base::BindOnce(&CaptchaRegistry::OnSolveDeadline,
                     weak_factory_.GetWeakPtr(),
                     challenge->weak_factory.GetWeakPtr(), attempt));
  challenge->executor =
      std::make_unique<CaptchaExecutor>(challenge->contents, frame);
  challenge->executor->RunTyping(
      challenge->rule.detect.root, selector ? *selector : std::string(), *text,
      submit ? *submit : std::string(),
      base::TimeTicks::Now() + kCaptchaActiveGestureLimit,
      base::BindOnce(&CaptchaRegistry::OnInputResult,
                     weak_factory_.GetWeakPtr(),
                     challenge->weak_factory.GetWeakPtr(), attempt,
                     std::string("type")));
}

void CaptchaRegistry::FillToken(const base::DictValue& args,
                                ToolCallback callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  const std::string* id = args.FindString("challengeId");
  const std::string* selector = args.FindString("selector");
  const std::string* token = args.FindString("token");
  const std::string* submit = args.FindString("submit");
  if (!id || id->empty() || !selector || selector->empty()) {
    std::move(callback).Run(ToolResult::Error(
        "fill-captcha-token needs {challengeId, selector, token}"));
    return;
  }
  if (!token || !IsValidCaptchaToken(*token)) {
    std::move(callback).Run(
        ToolResult::Error("bad-token: token is 8..8192 characters, no NUL"));
    return;
  }
  if (!IsValidCaptchaActionSelector(*selector) ||
      (submit && !submit->empty() && !IsValidCaptchaActionSelector(*submit))) {
    std::move(callback).Run(ToolResult::Error("bad-selector"));
    return;
  }
  auto it = challenges_.find(*id);
  if (it == challenges_.end()) {
    std::move(callback).Run(ToolResult::Error("challenge-not-found: " + *id));
    return;
  }
  Challenge* challenge = it->second.get();
  if (!IsLiveState(challenge->state)) {
    std::move(callback).Run(ToolResult::Error("challenge-gone: " + *id));
    return;
  }
  if (IsBusyState(challenge->state) || challenge->collect_in_flight ||
      AnyCrawlActive() || AnyProgramActive() || AnyInputActive() ||
      diagnostics_in_flight_ > 0) {
    std::move(callback).Run(ToolResult::Error("busy"));
    return;
  }
  content::RenderFrameHost* frame = nullptr;
  const std::string problem = ElementToolProblem(challenge, &frame);
  if (!problem.empty()) {
    std::move(callback).Run(ToolResult::Error(problem));
    return;
  }
  if (!CaptchaRateAllow(&challenge->acted_attempts, base::TimeTicks::Now(),
                        base::Minutes(10), 3)) {
    std::move(callback).Run(ToolResult::Error("attempt-cap"));
    return;
  }
  if (!CaptchaRateAllow(&challenge->text_calls, base::TimeTicks::Now(),
                        base::Minutes(1), 3)) {
    std::move(callback).Run(ToolResult::Error("rate-limited"));
    return;
  }
  challenge->state = "executing";
  challenge->solve_finished = false;
  challenge->retire_after_solve = false;
  challenge->solve_started = base::TimeTicks::Now();
  challenge->input_active = true;
  const uint64_t attempt = ++challenge->attempt;
  challenge->solve_callback = std::move(callback);
  challenge->solve_watchdog.Start(
      FROM_HERE, kCaptchaActiveGestureLimit + base::Seconds(5),
      base::BindOnce(&CaptchaRegistry::OnSolveDeadline,
                     weak_factory_.GetWeakPtr(),
                     challenge->weak_factory.GetWeakPtr(), attempt));
  challenge->executor =
      std::make_unique<CaptchaExecutor>(challenge->contents, frame);
  challenge->executor->RunTokenFill(
      challenge->rule.detect.root, *selector, *token,
      submit ? *submit : std::string(),
      base::TimeTicks::Now() + kCaptchaActiveGestureLimit,
      base::BindOnce(&CaptchaRegistry::OnInputResult,
                     weak_factory_.GetWeakPtr(),
                     challenge->weak_factory.GetWeakPtr(), attempt,
                     std::string("fill")));
}

void CaptchaRegistry::OnInputResult(base::WeakPtr<Challenge> challenge,
                                    uint64_t attempt,
                                    std::string tool,
                                    CaptchaExecResult result) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  Challenge* ch = challenge.get();
  if (!ch) {
    return;
  }
  if (ch->attempt != attempt || ch->solve_finished) {
    return;  // an abort already answered this attempt
  }
  RetireExecutor(&ch->executor);
  ch->solve_finished = true;
  ch->solve_watchdog.Stop();
  ch->input_active = false;
  if (ch->state == "executing") {
    ch->state = "captured";
  }
  ToolCallback callback = std::move(ch->solve_callback);
  if (!callback) {
    return;
  }
  const bool typed = tool == "type";
  const bool ok = typed ? result.outcome == "typed" : result.outcome == "filled";
  if (!ok) {
    std::move(callback).Run(ToolResult::Error(
        result.reason.empty() ? result.outcome : result.reason));
    return;
  }
  base::DictValue value;
  value.Set("challengeId", ch->id);
  value.Set("ruleHash", ch->rule_hash);
  if (typed) {
    value.Set("typed", result.typed_chars);
  } else {
    value.Set("filled", true);
  }
  value.Set("submitted", result.submitted);
  std::move(callback).Run(ToolResult::Json(base::Value(std::move(value))));
}

void CaptchaRegistry::OnSolved(base::WeakPtr<Challenge> challenge,
                               uint64_t attempt,
                               CaptchaExecResult result) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  Challenge* ch = challenge.get();
  RetireExecutor(ch ? &ch->executor : nullptr);
  if (!ch || ch->attempt != attempt || ch->solve_finished) {
    return;  // gone with the tab, or an abort already answered this attempt
  }
  ClearCrawl(ch);
  ClearProgram(ch);
  ch->solve_watchdog.Stop();
  const int64_t total_ms =
      ch->solve_started.is_null()
          ? 0
          : (base::TimeTicks::Now() - ch->solve_started).InMilliseconds();
  std::string outcome = result.outcome;
  std::string reason = result.reason;
  if (reason == "canceled" || reason == "frame-gone" || reason == "gone" ||
      reason == "rule-changed" || reason == "verify-failure") {
    reason = reason == "canceled" ? "cancelled" :
             reason == "verify-failure" ? "rejected" : "challenge-gone";
  }
  if (ch->forced) {
    // An abort (tab/frame death, cancel, deadline) speaks its own reason;
    // the executor's result still carries the true `acted` and timings.
    outcome = "error";
    reason = ch->forced_reason;
    ch->forced = false;
    ch->forced_reason.clear();
    ch->solve_finished = true;
    ch->state = ch->forced_state;
    ch->forced_state.clear();
    EmitEvent("solve-finished", *ch, outcome, reason);
    if (ch->solve_callback) {
      ToolCallback callback = std::move(ch->solve_callback);
      std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
          outcome, result.acted, reason, ch->capture_ms, result.execute_ms,
          total_ms, result.detail, ch->rule_hash))));
    }
    if (ch->retire_after_solve) {
      ch->retire_after_solve = false;
      RetireChallenge(ch, ch->retire_reason);
    }
    return;
  }
  ch->solve_finished = true;
  if (outcome == "verified" || outcome == "rejected") {
    // The widget answered: retire it. The checks will see the same through
    // the excluded marker; the Manager treats a gone challenge on get.
    ch->collected.reset();
    ch->digest.clear();
    ch->state = "gone";
    EmitEvent("solve-finished", *ch, outcome, reason);
    EmitEvent("challenge-gone", *ch, std::string(),
              outcome == "verified" ? "solved" : "rejected");
  } else {
    // stale / expired / unconfirmed / error / unsupported: the picture may
    // still be live; the next check pass re-arms it.
    ch->state = "captured";
    EmitEvent("solve-finished", *ch, outcome, reason);
  }
  if (ch->solve_callback) {
    ToolCallback callback = std::move(ch->solve_callback);
    std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
        outcome, result.acted, reason, ch->capture_ms, result.execute_ms,
        total_ms, result.detail, ch->rule_hash))));
  }
  if (ch->retire_after_solve) {
    ch->retire_after_solve = false;
    RetireChallenge(ch, ch->retire_reason);
  }
  if (ch->state == "captured") {
    StartCollect(ch);
  }
}

void CaptchaRegistry::OnSolveDeadline(base::WeakPtr<Challenge> challenge,
                                      uint64_t attempt) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  Challenge* ch = challenge.get();
  if (!ch || ch->attempt != attempt || !IsBusyState(ch->state)) {
    return;
  }
  AbortSolve(ch, "deadline-exceeded", "captured");
}

void CaptchaRegistry::AbortSolve(Challenge* challenge,
                                 const std::string& reason,
                                 const std::string& final_state) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  ClearCrawl(challenge);
  ClearProgram(challenge);
  if (!IsBusyState(challenge->state)) {
    if (IsLiveState(challenge->state)) {
      challenge->state = final_state;
    }
    return;
  }
  challenge->solve_watchdog.Stop();
  const bool maybe_acted = challenge->executor != nullptr;
  if (challenge->executor) {
    // Cancel() releases a held press and answers the Run() callback (at most
    // once); OnSolved then speaks this abort (forced) with the executor's
    // real acted/timings. The executor stays owned until OnSolved retires
    // it, so it never dies inside its own stack.
    challenge->forced = true;
    challenge->forced_reason = reason;
    challenge->forced_state = final_state;
    challenge->executor->Cancel(reason);
    if (!challenge->forced) {
      return;  // OnSolved ran inside Cancel() and answered
    }
    // The run had already finished without an answer reaching us (or Cancel
    // stayed silent): take the executor out and answer here.
    challenge->forced = false;
    challenge->forced_reason.clear();
    challenge->forced_state.clear();
    RetireExecutor(&challenge->executor);
  }
  challenge->solve_finished = true;
  const int64_t total_ms =
      challenge->solve_started.is_null()
          ? 0
          : (base::TimeTicks::Now() -
             challenge->solve_started)
                  .InMilliseconds();
  ToolCallback callback = std::move(challenge->solve_callback);
  EmitEvent("solve-finished", *challenge, "error", reason);
  challenge->state = final_state;
  if (callback) {
    std::move(callback).Run(ToolResult::Json(base::Value(MakeOutcome(
        "error", maybe_acted, reason, challenge->capture_ms, 0, total_ms,
        std::string(), challenge->rule_hash))));
  }
  if (IsLiveState(challenge->state)) StartCollect(challenge);
}

void CaptchaRegistry::RetireExecutor(
    std::unique_ptr<CaptchaExecutor>* slot) {
  if (!slot || !*slot) {
    return;
  }
  // Never destroy an executor from inside its own callback: retire it and
  // clear the list on the next task.
  retired_executors_.push_back(std::move(*slot));
  base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(&CaptchaRegistry::ClearRetiredExecutors,
                                weak_factory_.GetWeakPtr()));
}

void CaptchaRegistry::ClearRetiredExecutors() {
  retired_executors_.clear();
}

void CaptchaRegistry::CancelChallenge(const std::string& challenge_id,
                                      ToolCallback callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  auto it = challenges_.find(challenge_id);
  if (it == challenges_.end()) {
    std::move(callback).Run(ToolResult::Error("challenge-not-found: " + challenge_id));
    return;
  }
  Challenge* challenge = it->second.get();
  if (IsBusyState(challenge->state)) {
    AbortSolve(challenge, "cancelled", "captured");
  }
  base::DictValue value;
  value.Set("ok", true);
  value.Set("state", challenge->state);
  value.Set("ruleHash", challenge->rule_hash);
  std::move(callback).Run(ToolResult::Json(base::Value(std::move(value))));
}

void CaptchaRegistry::GetChallenge(const std::string& challenge_id,
                                   ToolCallback callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  auto it = challenges_.find(challenge_id);
  if (it == challenges_.end()) {
    std::move(callback).Run(ToolResult::Error("challenge-not-found: " + challenge_id));
    return;
  }
  Challenge& challenge = *it->second;
  if (!IsLiveState(challenge.state)) {
    std::move(callback).Run(ToolResult::Error("challenge-gone: " + challenge_id));
    return;
  }
  if (!challenge.collected || challenge.collect_in_flight) {
    std::move(callback).Run(ToolResult::Error("challenge-capturing: " + challenge_id));
    return;
  }
  base::DictValue images;
  for (const auto& [role, image] : challenge.collected->images) {
    images.Set(role,
               base::DictValue()
                   .Set("mime", image.mime)
                   .Set("b64", image.b64)
                   .Set("width", image.width)
                   .Set("height", image.height)
                   .Set("source", image.source));
  }
  base::DictValue geometry;
  for (const auto& [role, box] : challenge.collected->geometry) {
    geometry.Set(role, base::DictValue()
                           .Set("x", box.x)
                           .Set("y", box.y)
                           .Set("width", box.width)
                           .Set("height", box.height));
  }
  base::DictValue value;
  value.Set("challengeId", challenge.id);
  value.Set("targetId", challenge.target_id);
  value.Set("ruleId", challenge.rule_id);
  value.Set("ruleHash", challenge.rule_hash);
  value.Set("type", challenge.rule.generic ? "generic" : "puzzle-slide");
  value.Set("stateRevision", static_cast<int>(challenge.state_revision));
  value.Set("capturedAt",
            static_cast<double>(challenge.captured_at_ms));
  value.Set("images", std::move(images));
  if (challenge.collected->instruction.has_value()) {
    value.Set("instruction", *challenge.collected->instruction);
  } else {
    value.Set("instruction", base::Value());
  }
  value.Set("geometry", std::move(geometry));
  value.Set("frameUrl", challenge.frame_url);
  std::move(callback).Run(ToolResult::Json(base::Value(std::move(value))));
}

// --- Events -----------------------------------------------------------------------

void CaptchaRegistry::EmitEvent(const std::string& type,
                                const Challenge& challenge,
                                const std::string& outcome,
                                const std::string& reason) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  base::DictValue event;
  event.Set("seq", static_cast<int>(next_event_seq_++));
  event.Set("at", static_cast<double>(
                      base::Time::Now().InMillisecondsSinceUnixEpoch()));
  event.Set("type", type);
  event.Set("challengeId", challenge.id);
  event.Set("targetId", challenge.target_id);
  event.Set("ruleId", challenge.rule_id);
  event.Set("ruleHash", challenge.rule_hash);
  event.Set("kind", challenge.rule.generic ? "generic" : "puzzle-slide");
  if (!outcome.empty()) {
    event.Set("outcome", outcome);
  }
  if (!reason.empty()) {
    event.Set("reason", reason);
  }
  events_.push_back(std::move(event));
  while (events_.size() > kRingSize) {
    events_.pop_front();
    ++dropped_events_;
  }
  FlushWaiters();
}

void CaptchaRegistry::WaitForEvents(int cursor,
                                    base::TimeDelta wait,
                                    ToolCallback callback) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (cursor >= next_event_seq_) cursor = 0;
  const bool has_events = std::any_of(
      events_.begin(), events_.end(), [cursor](const base::DictValue& event) {
        return event.FindInt("seq").value_or(0) > cursor;
      });
  if (has_events || wait.is_zero() || waiters_.size() >= kMaxWaiters) {
    base::ListValue events;
    int64_t last = cursor;
    for (const base::DictValue& event : events_) {
      const int seq = event.FindInt("seq").value_or(0);
      if (seq > cursor) {
        events.Append(event.Clone());
        last = seq;
      }
    }
    base::DictValue value;
    value.Set("events", std::move(events));
    value.Set("cursor", static_cast<int>(last));
    const int oldest = events_.empty() ? static_cast<int>(next_event_seq_) :
        events_.front().FindInt("seq").value_or(0);
    const int dropped = static_cast<int>(std::max<int64_t>(0, oldest - cursor - 1));
    if (dropped) value.Set("dropped", dropped);
    value.Set("bootId", boot_id_);
    std::move(callback).Run(ToolResult::Json(base::Value(std::move(value))));
    return;
  }
  const int64_t waiter_id = next_waiter_id_++;
  auto waiter = std::make_unique<Waiter>(cursor);
  Waiter* raw = waiter.get();
  raw->callback = std::move(callback);
  waiters_.emplace(waiter_id, std::move(waiter));
  raw->timer.Start(FROM_HERE, wait,
                   base::BindOnce(&CaptchaRegistry::OnWaiterExpired,
                                  weak_factory_.GetWeakPtr(), waiter_id));
}

void CaptchaRegistry::FlushWaiters() {
  std::vector<int64_t> due;
  for (const auto& [id, waiter] : waiters_) {
    for (const base::DictValue& event : events_) {
      if (event.FindInt("seq").value_or(0) > waiter->cursor) {
        due.push_back(id);
        break;
      }
    }
  }
  for (const int64_t id : due) {
    base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&CaptchaRegistry::DeliverWaiterPosted,
                                  weak_factory_.GetWeakPtr(), id));
  }
}

void CaptchaRegistry::DeliverWaiterPosted(int64_t waiter_id) {
  DeliverWaiter(waiter_id);
}

void CaptchaRegistry::DeliverWaiter(int64_t waiter_id) {
  auto it = waiters_.find(waiter_id);
  if (it == waiters_.end()) {
    return;
  }
  Waiter* waiter = it->second.get();
  if (waiter->cursor >= next_event_seq_) waiter->cursor = 0;
  waiter->timer.Stop();
  ToolCallback callback = std::move(waiter->callback);
  const int cursor = static_cast<int>(waiter->cursor);
  waiters_.erase(it);
  base::ListValue events;
  int64_t last = cursor;
  for (const base::DictValue& event : events_) {
    const int seq = event.FindInt("seq").value_or(0);
    if (seq > cursor) {
      events.Append(event.Clone());
      last = seq;
    }
  }
  base::DictValue value;
  value.Set("events", std::move(events));
  value.Set("cursor", static_cast<int>(last));
  value.Set("bootId", boot_id_);
  const int oldest = events_.empty() ? static_cast<int>(next_event_seq_)
                                     : events_.front().FindInt("seq").value_or(0);
  const int dropped = static_cast<int>(std::max<int64_t>(0, oldest - cursor - 1));
  if (dropped) value.Set("dropped", dropped);
  std::move(callback).Run(ToolResult::Json(base::Value(std::move(value))));
}

void CaptchaRegistry::OnWaiterExpired(int64_t waiter_id) {
  DeliverWaiter(waiter_id);
}

// --- Detach ------------------------------------------------------------------------

void CaptchaRegistry::DetachLater(content::WebContents* contents,
                                  CaptchaDetector* detector) {
  pending_detach_.emplace_back(contents, detector);
  base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE,
      base::BindOnce(&CaptchaRegistry::DetachPending,
                     weak_factory_.GetWeakPtr()));
}

void CaptchaRegistry::DetachPending() {
  for (const auto& [contents, detector] : pending_detach_) {
    auto it = detectors_.find(contents);
    // The detector pointer is the token: an address reused by a fresh tab
    // keeps its (different) detector.
    if (it != detectors_.end() && it->second.get() == detector) {
      detectors_.erase(it);
    }
  }
  pending_detach_.clear();
}

// static
content::RenderFrameHost* CaptchaRegistry::FindFrame(
    content::WebContents* contents,
    const std::string& frame_key) {
  if (!contents) {
    return nullptr;
  }
  content::RenderFrameHost* found = nullptr;
  contents->GetPrimaryMainFrame()->ForEachRenderFrameHost(
      [&frame_key, &found](content::RenderFrameHost* frame) {
        if (!found && frame->IsRenderFrameLive() &&
            CaptchaDetector::FrameKey(frame) == frame_key) {
          found = frame;
        }
      });
  return found;
}

}  // namespace shuttle
