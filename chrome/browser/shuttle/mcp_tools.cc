// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/shuttle/mcp_tools.h"

#include <algorithm>
#include <initializer_list>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

#include "base/base64.h"
#include "base/functional/bind.h"
#include "base/functional/callback.h"
#include "base/json/json_writer.h"
#include "base/i18n/time_formatting.h"
#include "base/rand_util.h"
#include "base/strings/strcat.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversions.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "base/types/expected.h"
#include "base/uuid.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/shuttle/agent_proxy.h"
#include "chrome/browser/shuttle/browser_profile_registry.h"
#include "chrome/browser/shuttle/browser_profile_router.h"
#include "chrome/browser/shuttle/captcha_tools.h"
#include "chrome/browser/shuttle/fingerprint_persona.h"
#include "chrome/browser/shuttle/managed_profile_bootstrap.h"
#include "chrome/browser/shuttle/network_access.h"
#include "chrome/browser/shuttle/persona_runtime.h"
#include "chrome/browser/shuttle/profile_persona_service.h"
#include "chrome/browser/shuttle/profile_persona_service_factory.h"
#include "chrome/browser/shuttle/profile_proxy_service.h"
#include "chrome/browser/shuttle/profile_proxy_service_factory.h"
#include "chrome/browser/shuttle/profile_registry.h"
#include "chrome/browser/shuttle/proxy_check.h"
#include "chrome/browser/shuttle/scope_auth.h"
#include "chrome/browser/shuttle/session_manager.h"
#include "chrome/browser/shuttle/shuttle_service.h"
#include "components/viz/common/frame_sinks/copy_output_result.h"
#include "content/public/browser/navigation_controller.h"
#include "content/public/browser/navigation_handle.h"
#include "content/public/browser/render_widget_host_view.h"
#include "content/public/browser/storage_partition.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/web_contents_observer.h"
#include "net/base/net_errors.h"
#include "third_party/skia/include/core/SkBitmap.h"
#include "ui/gfx/codec/jpeg_codec.h"
#include "ui/gfx/codec/png_codec.h"
#include "ui/gfx/geometry/rect.h"
#include "ui/gfx/geometry/size.h"
#include "url/gurl.h"

namespace shuttle {

namespace {

constexpr int kMaxThrowawayIdleMinutes = 24 * 60;

constexpr base::TimeDelta kNavigationTimeout = base::Seconds(30);
constexpr base::TimeDelta kCaptureTimeout = base::Seconds(10);
constexpr int kJpegQuality = 80;

std::string HostOrDefault(const ToolContext& context) {
  return context.host.empty() ? std::string("127.0.0.1:9222") : context.host;
}

// "?grant=<g>" for a scoped endpoint of `session_id` (isolated Profiles on), or
// "". The grant is the per-session bearer credential, never the admin token.
std::string GrantQuery(const std::string& session_id) {
  std::string grant = SessionGrants::Get().GrantFor(session_id);
  return grant.empty() ? std::string() : "?grant=" + grant;
}

std::string PageWebSocketUrl(const ToolContext& context,
                             const std::string& target_id) {
  std::string query;
  if (content::WebContents* contents = SessionManager::FindTab(target_id)) {
    query = GrantQuery(SessionManager::SessionOf(contents));
  }
  return WithAccessToken(base::StrCat({"ws://", HostOrDefault(context),
                                       "/devtools/page/", target_id, query}));
}

const std::string* GetString(const base::DictValue& args,
                             std::string_view key) {
  const std::string* value = args.FindString(key);
  return value && !value->empty() ? value : nullptr;
}

std::string MissingArgument(std::string_view key) {
  return base::StrCat({"Missing argument: ", key});
}

base::DictValue DescribeTab(const ToolContext& context,
                            content::WebContents* contents) {
  std::string target_id = SessionManager::TargetIdOf(contents);
  return base::DictValue()
      .Set("targetId", target_id)
      .Set("url", contents->GetVisibleURL().spec())
      .Set("title", base::UTF16ToUTF8(contents->GetTitle()))
      .Set("cdpUrl", PageWebSocketUrl(context, target_id));
}

// Whole minutes as an integer; a seconds timeout (probes) as a fraction, so
// it never reads as 0 = never.
base::Value IdleTimeoutMinutes(base::TimeDelta timeout) {
  if (timeout % base::Minutes(1) == base::TimeDelta()) {
    return base::Value(static_cast<int>(timeout.InMinutes()));
  }
  return base::Value(timeout.InSecondsF() / 60);
}

base::DictValue DescribeSession(const ToolContext& context,
                                const Session& session) {
  base::ListValue tabs;
  for (content::WebContents* contents :
       context.service->sessions().TabsOf(session.id)) {
    tabs.Append(DescribeTab(context, contents));
  }
  return base::DictValue()
      .Set("sessionId", session.id)
      .Set("agent", session.agent)
      .Set("openedAt", base::TimeFormatAsIso8601(session.opened))
      .Set("lastActivityAt", base::TimeFormatAsIso8601(session.last_activity))
      .Set("idleTimeoutMinutes", IdleTimeoutMinutes(session.idle_timeout))
      .Set("tabs", std::move(tabs));
}

// `idleTimeoutMinutes`: 0 = never; at most a week. Returns nullopt (and sets
// `error`) when present but invalid, and `fallback` when absent.
std::optional<base::TimeDelta> GetIdleTimeout(const base::DictValue& args,
                                              base::TimeDelta fallback,
                                              std::string* error) {
  const base::Value* value = args.Find("idleTimeoutMinutes");
  if (!value) {
    return fallback;
  }
  std::optional<int> minutes = value->GetIfInt();
  if (!minutes || *minutes < 0 || *minutes > 7 * 24 * 60) {
    *error = "idleTimeoutMinutes must be an integer from 0 (never) to 10080";
    return std::nullopt;
  }
  return base::Minutes(*minutes);
}

// An optional boolean argument `key`: `*value` is false when absent. Returns
// false, with `error` set, when present but not a boolean.
bool GetBoolArg(const base::DictValue& args,
                std::string_view key,
                bool* value,
                std::string* error) {
  *value = false;
  const base::Value* arg = args.Find(key);
  if (!arg) {
    return true;
  }
  if (!arg->is_bool()) {
    *error = base::StrCat({key, " must be a boolean"});
    return false;
  }
  *value = arg->GetBool();
  return true;
}

// Resolves `targetId` to a tab leased to a session of THIS service (target ids
// are browser-wide: a tab of another Profile's session is not found).
content::WebContents* GetLeasedTab(const ToolContext& context,
                                   const base::DictValue& args,
                                   std::string* error) {
  const std::string* target_id = GetString(args, "targetId");
  if (!target_id) {
    *error = MissingArgument("targetId");
    return nullptr;
  }
  content::WebContents* contents = SessionManager::FindTab(*target_id);
  if (!contents || SessionManager::SessionOf(contents).empty() ||
      !context.service->sessions().Get(SessionManager::SessionOf(contents))) {
    *error = "Unknown or unleased tab: " + *target_id;
    return nullptr;
  }
  return contents;
}

std::optional<gfx::Size> GetViewport(const base::DictValue& args,
                                     std::string* error) {
  std::optional<int> width = args.FindInt("width");
  std::optional<int> height = args.FindInt("height");
  if (!width && !height) {
    return std::nullopt;
  }
  if (!width || !height || *width <= 0 || *height <= 0) {
    *error = "width and height must both be positive integers";
    return std::nullopt;
  }
  return gfx::Size(*width, *height);
}

// Agents --------------------------------------------------------------------

constexpr char kNoProxyService[] = "Per-agent proxies are not available here";

// Null if the profile has no agents.
ProfileProxyService* ProxyServiceOf(const ToolContext& context) {
  return ProfileProxyServiceFactory::GetForProfile(context.service->profile());
}

// null (no proxy), the redacted proxy, or {unreadable: true} when the stored
// proxy can't be read. Never the password.
base::Value DescribeProxy(const ToolContext& context, const std::string& id) {
  ProfileProxyService* service = ProxyServiceOf(context);
  if (!service) {
    return base::Value();
  }
  StoredProxy stored = service->Lookup(id);
  switch (stored.state) {
    case StoredProxy::State::kProxy:
      return base::Value(ProxyToRedactedValue(*stored.spec));
    case StoredProxy::State::kCorrupt:
      return base::Value(base::DictValue().Set("unreadable", true));
    case StoredProxy::State::kNone:
      return base::Value();
  }
  return base::Value();
}

// The optional `proxy` argument of create-agent and update-agent.
struct ProxyChange {
  // False when the argument is absent: the agent's proxy is left alone.
  bool present = false;
  // Unset when the argument is null: the proxy is cleared.
  std::optional<ProxySpec> proxy;
};

// Reads `proxy` from `args`. Errors are prefixed with "proxy: ".
bool GetProxyChange(const base::DictValue& args,
                    ProxyChange* change,
                    std::string* error) {
  *change = ProxyChange();
  const base::Value* value = args.Find("proxy");
  if (!value) {
    return true;
  }
  change->present = true;
  if (value->is_none()) {
    return true;
  }
  ProxySpec spec;
  *error = ParseProxyValue(*value, &spec);
  if (!error->empty()) {
    *error = "proxy: " + *error;
    return false;
  }
  change->proxy = std::move(spec);
  return true;
}

// "" if `change` can be applied: a proxy needs the proxy service.
std::string CheckProxyChange(const ToolContext& context,
                             const ProxyChange& change) {
  if (change.present && !ProxyServiceOf(context)) {
    return kNoProxyService;
  }
  return std::string();
}

constexpr char kPasswordNotReady[] =
    "Cannot store the proxy password right now (OS encryption is not ready); "
    "try again, or use a proxy without a password";

// Whether storing `proxy` for agent `id` needs the OS encryptor: a password of
// a persistent agent (a throwaway agent's proxy stays in memory).
bool NeedsEncryption(const ToolContext& context,
                     const std::string& id,
                     const std::optional<ProxySpec>& proxy) {
  return proxy && !proxy->password.empty() &&
         !context.service->profiles().IsThrowaway(id);
}

// "" if a change that needs encryption (`needed`) can be stored now. Checked
// before any write.
std::string CheckPasswordStorage(const ToolContext& context, bool needed) {
  ProfileProxyService* service = ProxyServiceOf(context);
  if (needed && (!service || !service->PasswordStorageReady())) {
    return kPasswordNotReady;
  }
  return std::string();
}

// Applies `change` to agent `id`. Returns false (nothing written) if the
// service refuses it. Nothing to do, and true, if absent. Checked first with
// CheckProxyChange and CheckPasswordStorage.
bool ApplyProxyChange(const ToolContext& context,
                      const std::string& id,
                      const ProxyChange& change) {
  if (!change.present) {
    return true;
  }
  return ProxyServiceOf(context)->Set(id, change.proxy);
}

// Fingerprint ---------------------------------------------------------------
//
// One persona per Chromium profile, shared by every tab and agent: the tools
// below read and write the profile's, never an agent's.

constexpr char kNoPersonaService[] =
    "The fingerprint persona is not available here";
constexpr char kFingerprintIsProfileLevel[] =
    "fingerprint is profile-level, not per agent: use set-fingerprint (it "
    "applies to every tab and agent of the browser profile)";

ProfilePersonaService* PersonaServiceOf(const ToolContext& context) {
  return ProfilePersonaServiceFactory::GetForProfile(context.service->profile());
}

// null (no persona), the persona without its seed, or {unreadable: true} when
// the stored persona can't be read. Never the seed.
base::Value DescribeFingerprint(const ToolContext& context) {
  ProfilePersonaService* service = PersonaServiceOf(context);
  if (!service) {
    return base::Value();
  }
  StoredFingerprintPersona stored = service->Lookup();
  switch (stored.state) {
    case StoredFingerprintPersona::State::kPersona:
      return base::Value(FingerprintPersonaToMcpValue(*stored.persona));
    case StoredFingerprintPersona::State::kCorrupt:
      return base::Value(base::DictValue().Set("unreadable", true));
    case StoredFingerprintPersona::State::kNone:
      return base::Value();
  }
  return base::Value();
}

void GetFingerprint(const ToolContext& context,
                    const base::DictValue& args,
                    ToolCallback callback) {
  ProfilePersonaService* service = PersonaServiceOf(context);
  if (!service) {
    std::move(callback).Run(ToolResult::Error(kNoPersonaService));
    return;
  }
  base::Value active;
  if (const auto& persona = service->RunPersona()) {
    active = base::Value(FingerprintPersonaToMcpValue(*persona));
  } else if (service->RunPersonaUnreadable()) {
    active = base::Value(base::DictValue().Set("unreadable", true));
  }
  std::move(callback).Run(ToolResult::Json(base::Value(
      base::DictValue().Set("fingerprint", std::move(active))
                       .Set("pendingRestart", service->PendingRestart()))));
}

void SetFingerprint(const ToolContext& context,
                    const base::DictValue& args,
                    ToolCallback callback) {
  ProfilePersonaService* service = PersonaServiceOf(context);
  if (!service) {
    std::move(callback).Run(ToolResult::Error(kNoPersonaService));
    return;
  }
  const base::Value* value = args.Find("fingerprint");
  if (!value) {
    std::move(callback).Run(ToolResult::Error(MissingArgument("fingerprint")));
    return;
  }
  if (service->IsManaged()) {
    // A ready managed (isolated) Profile's persona never changes live: it is
    // replaced only while the Profile is `stopped` (PROFILES.md section 7), by
    // ShuttleService::HandleHttpMcpRequest -> BrowserProfileRouter::
    // ReplacePersona, the only path that reaches a stopped Profile. This is
    // the defensive end of any other route: never cleared (no stock
    // fallback), never changed while ready.
    std::move(callback).Run(ToolResult::ProfileFailure(BrowserProfileFailure(
        value->is_none() ? BrowserProfileError::kPersonaInvalid
                         : BrowserProfileError::kProfileBusy)));
    return;
  }
  if (value->is_none()) {
    service->Clear();
    std::move(callback).Run(ToolResult::Json(base::Value(
        base::DictValue().Set("fingerprint", base::Value())
            .Set("applied", !service->PendingRestart())
            .Set("pendingRestart", service->PendingRestart()))));
    return;
  }
  // Setting keeps the profile's readable persona's seed (a stable identity;
  // clear it first for a new one) and draws a new one otherwise.
  StoredFingerprintPersona stored = service->Lookup();
  if (stored.state == StoredFingerprintPersona::State::kCorrupt &&
      !(value->is_dict() && value->GetDict().contains("preset"))) {
    std::move(callback).Run(ToolResult::Error(
        "fingerprint: the stored fingerprint is unreadable: give a preset to "
        "replace it, or null to clear it"));
    return;
  }
  const FingerprintPersona* base_persona =
      stored.state == StoredFingerprintPersona::State::kPersona
          ? &*stored.persona
          : nullptr;
  FingerprintPersona persona;
  std::string error = ParseFingerprintPersonaInput(
      *value, base_persona,
      base_persona ? base_persona->seed : base::RandUint64(), &persona);
  if (!error.empty()) {
    std::move(callback).Run(ToolResult::Error("fingerprint: " + error));
    return;
  }
  // The schema only checks the syntax of the time zone; the renderer applies
  // it as its ICU default time zone and would silently ignore an unknown one.
  if (!IsKnownTimezoneId(persona.timezone)) {
    std::move(callback).Run(ToolResult::Error(
        "fingerprint: timezone is not a known IANA time zone: " +
        persona.timezone));
    return;
  }
  if (!service->Set(persona)) {
    std::move(callback).Run(
        ToolResult::Error("fingerprint: the persona could not be stored"));
    return;
  }
  std::move(callback).Run(ToolResult::Json(base::Value(
      base::DictValue().Set("fingerprint", DescribeFingerprint(context))
            .Set("applied", !service->PendingRestart())
            .Set("pendingRestart", service->PendingRestart()))));
}

// Persistent agents (not throwaway), oldest first, then by id.
std::vector<std::string> PersistentAgentIds(ProfileRegistry& profiles) {
  std::vector<ProfileRegistry::Entry> entries = profiles.List();
  std::erase_if(entries, [](const ProfileRegistry::Entry& entry) {
    return entry.throwaway;
  });
  std::sort(entries.begin(), entries.end(),
            [](const ProfileRegistry::Entry& a,
               const ProfileRegistry::Entry& b) {
              return a.created != b.created ? a.created < b.created
                                            : a.id < b.id;
            });
  std::vector<std::string> ids;
  for (const ProfileRegistry::Entry& entry : entries) {
    ids.push_back(entry.id);
  }
  return ids;
}

// The `agentIds` argument: existing agents, no duplicates. `defaults` when
// absent. Returns false with `error` set if invalid.
bool GetAgentIds(const base::DictValue& args,
                 ProfileRegistry& profiles,
                 std::vector<std::string> defaults,
                 std::vector<std::string>* ids,
                 std::string* error) {
  const base::Value* value = args.Find("agentIds");
  if (!value) {
    *ids = std::move(defaults);
    return true;
  }
  const base::ListValue* list = value->GetIfList();
  if (!list) {
    *error = "agentIds must be a list of agent ids";
    return false;
  }
  std::set<std::string> seen;
  for (const base::Value& item : *list) {
    const std::string* id = item.GetIfString();
    if (!id || id->empty()) {
      *error = "agentIds must be a list of agent ids";
      return false;
    }
    if (!profiles.Exists(*id)) {
      *error = "Unknown agent: " + *id + " (nothing was changed)";
      return false;
    }
    if (!seen.insert(*id).second) {
      *error = "Duplicate agent id in agentIds: " + *id;
      return false;
    }
    ids->push_back(*id);
  }
  return true;
}

// `avatar_data`: inline uploaded avatars (chrome://agents shows them).
base::DictValue DescribeAgent(const ToolContext& context,
                              const ProfileRegistry::Entry& entry,
                              bool avatar_data) {
  base::DictValue dict =
      base::DictValue()
          .Set("id", entry.id)
          .Set("name", entry.name)
          .Set("color", ProfileRegistry::ColorName(entry.color))
          .Set("persistSessionCookies", entry.persist_session_cookies)
          .Set("createdAt", base::TimeFormatAsIso8601(entry.created))
          .Set("proxy", DescribeProxy(context, entry.id));
  if (entry.throwaway) {
    dict.Set("throwaway", true);
    dict.Set("idleMinutes", static_cast<int>(entry.idle_timeout.InMinutes()));
    if (std::optional<base::Time> expiry =
            context.service->ThrowawayExpiry(entry.id)) {
      dict.Set("expiresAt", base::TimeFormatAsIso8601(*expiry));
    }
  }
  if (!avatar_data && base::StartsWith(entry.avatar, "data:")) {
    // Uploaded images run to 256 KB: name the kind and size, not the bytes
    // (an agent listing three agents shouldn't read a megabyte).
    size_t comma = entry.avatar.find(',');
    dict.Set("avatar",
             base::StrCat({entry.avatar.substr(0, std::min(comma,
                                                           entry.avatar.find(';'))),
                           " (", base::NumberToString(entry.avatar.size() / 1024 + 1),
                           " KB, set; content omitted)"}));
  } else if (!entry.avatar.empty()) {
    dict.Set("avatar", entry.avatar);
  }
  return dict;
}

// Reads name/color/avatar/persistSessionCookies from `args`. Returns false
// with `error` set if one is invalid.
bool GetIdentity(const base::DictValue& args,
                 ProfileRegistry::Identity* identity,
                 std::string* error) {
  if (const std::string* name = args.FindString("name")) {
    *error = ProfileRegistry::CheckName(*name);
    if (!error->empty()) {
      return false;
    }
    identity->name = *name;
  }
  if (const std::string* color = args.FindString("color")) {
    identity->color = ProfileRegistry::ColorFromName(*color);
    if (!identity->color) {
      *error = "Unknown color: " + *color +
               " (grey, blue, red, yellow, green, pink, purple, cyan, orange)";
      return false;
    }
  }
  if (const std::string* avatar = args.FindString("avatar")) {
    *error = ProfileRegistry::CheckAvatar(*avatar);
    if (!error->empty()) {
      return false;
    }
    identity->avatar = *avatar;
  }
  if (const base::Value* persist = args.Find("persistSessionCookies")) {
    if (!persist->is_bool()) {
      *error = "persistSessionCookies must be a boolean";
      return false;
    }
    identity->persist_session_cookies = persist->GetBool();
  }
  if (const base::Value* idle = args.Find("idleMinutes")) {
    if (!idle->is_int() || idle->GetInt() < 1 ||
        idle->GetInt() > kMaxThrowawayIdleMinutes) {
      *error = "idleMinutes must be an integer from 1 to 1440";
      return false;
    }
    identity->idle_timeout = base::Minutes(idle->GetInt());
  }
  return true;
}

// Identity fields a throwaway agent can't have (or only it can). Returns an
// error message or "".
std::string CheckThrowawayIdentity(const ProfileRegistry::Identity& identity,
                                   bool throwaway) {
  if (throwaway && identity.avatar) {
    return "Throwaway agents have no avatar";
  }
  if (throwaway && identity.persist_session_cookies) {
    return "Throwaway agents keep nothing on disk: persistSessionCookies "
           "doesn't apply";
  }
  if (!throwaway && identity.idle_timeout) {
    return "idleMinutes is for throwaway agents only";
  }
  return std::string();
}

void ListAgents(const ToolContext& context,
                const base::DictValue& args,
                ToolCallback callback) {
  bool avatar_data = false;
  std::string arg_error;
  if (!GetBoolArg(args, "avatarData", &avatar_data, &arg_error)) {
    std::move(callback).Run(ToolResult::Error(arg_error));
    return;
  }
  std::map<std::string, int> sessions;
  std::map<std::string, int> tabs;
  SessionManager& manager = context.service->sessions();
  for (const Session* session : manager.List()) {
    sessions[session->agent]++;
    tabs[session->agent] += manager.TabsOf(session->id).size();
  }
  base::ListValue list;
  for (const ProfileRegistry::Entry& entry :
       context.service->profiles().List()) {
    list.Append(DescribeAgent(context, entry,
                              avatar_data)
                    .Set("sessions", sessions[entry.id])
                    .Set("tabs", tabs[entry.id]));
  }
  std::move(callback).Run(ToolResult::Json(
      base::Value(base::DictValue().Set("agents", std::move(list)))));
}

void CreateAgent(const ToolContext& context,
                 const base::DictValue& args,
                 ToolCallback callback) {
  bool avatar_data = false;
  std::string arg_error;
  if (!GetBoolArg(args, "avatarData", &avatar_data, &arg_error)) {
    std::move(callback).Run(ToolResult::Error(arg_error));
    return;
  }
  if (args.contains("fingerprint")) {
    std::move(callback).Run(ToolResult::Error(kFingerprintIsProfileLevel));
    return;
  }
  const base::Value* throwaway_arg = args.Find("throwaway");
  if (throwaway_arg && !throwaway_arg->is_bool()) {
    std::move(callback).Run(ToolResult::Error("throwaway must be a boolean"));
    return;
  }
  const bool throwaway = throwaway_arg && throwaway_arg->GetBool();
  if (throwaway) {
    if (args.Find("id")) {
      std::move(callback).Run(ToolResult::Error(
          "Throwaway agents get a generated id: leave out id"));
      return;
    }
    ProfileRegistry::Identity identity;
    ProxyChange proxy;
    std::string error;
    if (!GetIdentity(args, &identity, &error) ||
        !(error = CheckThrowawayIdentity(identity, true)).empty() ||
        !GetProxyChange(args, &proxy, &error) ||
        !(error = CheckProxyChange(context, proxy)).empty()) {
      std::move(callback).Run(ToolResult::Error(error));
      return;
    }
    base::expected<std::string, std::string> created =
        context.service->CreateThrowawayAgent(identity);
    if (!created.has_value()) {
      std::move(callback).Run(ToolResult::Error(created.error()));
      return;
    }
    if (!ApplyProxyChange(context, *created, proxy)) {
      context.service->DeleteAgent(*created, base::DoNothing());
      std::move(callback).Run(ToolResult::Error(kPasswordNotReady));
      return;
    }
    std::move(callback).Run(ToolResult::Json(base::Value(DescribeAgent(
        context, *context.service->profiles().Get(*created), false))));
    return;
  }
  const std::string* id = GetString(args, "id");
  if (!id) {
    std::move(callback).Run(ToolResult::Error(MissingArgument("id")));
    return;
  }
  if (!ProfileRegistry::IsValidId(*id)) {
    std::move(callback).Run(ToolResult::Error(
        "Invalid agent id (kebab-case, a-z 0-9 and '-', max 64): " + *id));
    return;
  }
  if (ProfileRegistry::IsThrowawayId(*id)) {
    std::move(callback).Run(ToolResult::Error(
        "Agent ids starting with \"tmp-\" are reserved for throwaway agents"));
    return;
  }
  ProfileRegistry::Identity identity;
  ProxyChange proxy;
  std::string error;
  if (!GetIdentity(args, &identity, &error) ||
      !(error = CheckThrowawayIdentity(identity, false)).empty() ||
      !GetProxyChange(args, &proxy, &error) ||
      !(error = CheckProxyChange(context, proxy)).empty() ||
      !(error = CheckPasswordStorage(
            context, NeedsEncryption(context, *id, proxy.proxy)))
           .empty()) {
    std::move(callback).Run(ToolResult::Error(error));
    return;
  }
  if (!context.service->profiles().Create(*id, identity)) {
    std::move(callback).Run(ToolResult::Error("Agent already exists: " + *id));
    return;
  }
  if (!ApplyProxyChange(context, *id, proxy)) {
    // Not reached after the check above; undo the create anyway.
    context.service->profiles().Delete(*id, base::DoNothing());
    std::move(callback).Run(ToolResult::Error(kPasswordNotReady));
    return;
  }
  std::move(callback).Run(ToolResult::Json(
      base::Value(DescribeAgent(context, *context.service->profiles().Get(*id),
                                avatar_data))));
}

void UpdateAgent(const ToolContext& context,
                 const base::DictValue& args,
                 ToolCallback callback) {
  const std::string* id = GetString(args, "id");
  if (!id) {
    std::move(callback).Run(ToolResult::Error(MissingArgument("id")));
    return;
  }
  bool avatar_data = false;
  std::string error;
  if (!GetBoolArg(args, "avatarData", &avatar_data, &error)) {
    std::move(callback).Run(ToolResult::Error(error));
    return;
  }
  if (args.contains("fingerprint")) {
    std::move(callback).Run(ToolResult::Error(kFingerprintIsProfileLevel));
    return;
  }
  ProfileRegistry::Identity identity;
  if (!GetIdentity(args, &identity, &error)) {
    std::move(callback).Run(ToolResult::Error(error));
    return;
  }
  if (!context.service->profiles().Exists(*id)) {
    std::move(callback).Run(ToolResult::Error("Unknown agent: " + *id));
    return;
  }
  error = CheckThrowawayIdentity(identity,
                                 context.service->profiles().IsThrowaway(*id));
  ProxyChange proxy;
  if (!error.empty() || !GetProxyChange(args, &proxy, &error) ||
      !(error = CheckProxyChange(context, proxy)).empty() ||
      !(error = CheckPasswordStorage(
            context, NeedsEncryption(context, *id, proxy.proxy)))
           .empty()) {
    std::move(callback).Run(ToolResult::Error(error));
    return;
  }
  // The proxy first: if the service refuses it, the identity stays unchanged.
  if (!ApplyProxyChange(context, *id, proxy)) {
    std::move(callback).Run(ToolResult::Error(kPasswordNotReady));
    return;
  }
  if (!context.service->profiles().Update(*id, identity)) {
    std::move(callback).Run(ToolResult::Error("Unknown agent: " + *id));
    return;
  }
  context.service->sessions().RefreshGroups(*id);
  std::move(callback).Run(ToolResult::Json(
      base::Value(DescribeAgent(context, *context.service->profiles().Get(*id),
                                avatar_data))));
}

void DeleteAgent(const ToolContext& context,
                 const base::DictValue& args,
                 ToolCallback callback) {
  const std::string* id = GetString(args, "id");
  if (!id) {
    std::move(callback).Run(ToolResult::Error(MissingArgument("id")));
    return;
  }
  if (!context.service->profiles().Exists(*id)) {
    std::move(callback).Run(ToolResult::Error("Unknown agent: " + *id));
    return;
  }
  context.service->DeleteAgent(
      *id, base::BindOnce(
               [](std::string id, ToolCallback callback) {
                 std::move(callback).Run(ToolResult::Json(base::Value(
                     base::DictValue().Set("id", id).Set("deleted", true))));
               },
               *id, std::move(callback)));
}

// Proxies -------------------------------------------------------------------

constexpr char kProxyTestUrl[] = "https://api.ipify.org?format=json";

void SetProxyAll(const ToolContext& context,
                 const base::DictValue& args,
                 ToolCallback callback) {
  if (!args.Find("proxy")) {
    std::move(callback).Run(ToolResult::Error(MissingArgument("proxy")));
    return;
  }
  ProxyChange change;
  std::vector<std::string> ids;
  std::string error;
  ProfileRegistry& profiles = context.service->profiles();
  if (!GetProxyChange(args, &change, &error) ||
      !(error = CheckProxyChange(context, change)).empty() ||
      !GetAgentIds(args, profiles, PersistentAgentIds(profiles), &ids,
                   &error)) {
    std::move(callback).Run(ToolResult::Error(error));
    return;
  }
  std::vector<std::pair<std::string, std::optional<ProxySpec>>> changes;
  base::ListValue updated;
  bool needs_encryption = false;
  for (const std::string& id : ids) {
    changes.emplace_back(id, change.proxy);
    updated.Append(base::Value(id));
    needs_encryption |= NeedsEncryption(context, id, change.proxy);
  }
  if (!(error = CheckPasswordStorage(context, needs_encryption)).empty()) {
    std::move(callback).Run(ToolResult::Error(error));
    return;
  }
  // All or nothing: a refusal writes nothing.
  if (!changes.empty() &&
      !ProxyServiceOf(context)->Set(std::move(changes))) {
    std::move(callback).Run(ToolResult::Error(kPasswordNotReady));
    return;
  }
  std::move(callback).Run(ToolResult::Json(base::Value(
      base::DictValue().Set("updated", std::move(updated)))));
}

void AssignProxies(const ToolContext& context,
                   const base::DictValue& args,
                   ToolCallback callback) {
  const base::Value* proxies = args.Find("proxies");
  const base::ListValue* list = proxies ? proxies->GetIfList() : nullptr;
  if (!list || list->empty()) {
    std::move(callback).Run(ToolResult::Error(
        "proxies must be a non-empty list of proxies"));
    return;
  }
  if (!ProxyServiceOf(context)) {
    std::move(callback).Run(ToolResult::Error(kNoProxyService));
    return;
  }
  // Every proxy is checked before anything is written.
  std::vector<ProxySpec> specs;
  for (const base::Value& item : *list) {
    ProxySpec spec;
    std::string error = ParseProxyValue(item, &spec);
    if (!error.empty()) {
      std::move(callback).Run(ToolResult::Error(
          "proxies[" + base::NumberToString(specs.size()) + "]: " + error));
      return;
    }
    specs.push_back(std::move(spec));
  }
  ProfileRegistry& profiles = context.service->profiles();
  std::vector<std::string> ids;
  std::string error;
  if (!GetAgentIds(args, profiles, PersistentAgentIds(profiles), &ids,
                   &error)) {
    std::move(callback).Run(ToolResult::Error(error));
    return;
  }
  // Agent i gets proxies[i]. With reuse the list repeats; without it, agents
  // past the end of the list keep their proxy.
  bool reuse = false;
  std::string arg_error;
  if (!GetBoolArg(args, "reuse", &reuse, &arg_error)) {
    std::move(callback).Run(ToolResult::Error(arg_error));
    return;
  }
  const size_t agents = ids.size();
  const size_t count = specs.size();
  std::vector<std::pair<std::string, std::optional<ProxySpec>>> changes;
  base::ListValue assigned;
  base::ListValue unchanged;
  base::ListValue unused;
  bool needs_encryption = false;
  for (size_t i = 0; i < agents; ++i) {
    if (i >= count && !reuse) {
      unchanged.Append(base::Value(ids[i]));
      continue;
    }
    const ProxySpec& spec = specs[i % count];
    changes.emplace_back(ids[i], spec);
    needs_encryption |= NeedsEncryption(context, ids[i], spec);
    assigned.Append(base::DictValue()
                        .Set("agentId", ids[i])
                        .Set("proxy", ProxyToRedactedValue(spec)));
  }
  for (size_t j = std::min(agents, count); j < count; ++j) {
    unused.Append(ProxyToRedactedValue(specs[j]));
  }
  // Checked before any write; Set is all or nothing.
  if (!(error = CheckPasswordStorage(context, needs_encryption)).empty()) {
    std::move(callback).Run(ToolResult::Error(error));
    return;
  }
  if (!changes.empty() &&
      !ProxyServiceOf(context)->Set(std::move(changes))) {
    std::move(callback).Run(ToolResult::Error(kPasswordNotReady));
    return;
  }
  std::move(callback).Run(ToolResult::Json(base::Value(
      base::DictValue()
          .Set("assigned", std::move(assigned))
          .Set("unchanged", std::move(unchanged))
          .Set("unused", std::move(unused)))));
}

void TestProxy(const ToolContext& context,
               const base::DictValue& args,
               ToolCallback callback) {
  const std::string* id = GetString(args, "agentId");
  if (!id) {
    std::move(callback).Run(ToolResult::Error(MissingArgument("agentId")));
    return;
  }
  if (!context.service->profiles().Exists(*id)) {
    std::move(callback).Run(ToolResult::Error("Unknown agent: " + *id));
    return;
  }
  GURL url(kProxyTestUrl);
  if (args.Find("url")) {
    const std::string* url_string = GetString(args, "url");
    url = url_string ? GURL(*url_string) : GURL();
  }
  if (std::string refusal = CheckProxyTestUrl(url); !refusal.empty()) {
    std::move(callback).Run(ToolResult::Error(refusal));
    return;
  }
  // The agent's own partition: the request goes through its proxy.
  Profile* profile = context.service->profile();
  content::StoragePartition* partition = profile->GetStoragePartition(
      context.service->profiles().PartitionConfig(*id), /*can_create=*/true);
  RunProxyCheck(
      partition->GetNetworkContext(), profile, *id, url,
      base::BindOnce(
          [](std::string id, base::Value proxy, ToolCallback callback,
             ProxyCheckResult result) {
            // Set() chains only on an rvalue (on an lvalue it returns the
            // inserted Value*), so build the first fields from a temporary.
            base::DictValue out =
                base::DictValue()
                    .Set("agentId", id)
                    .Set("ok", result.ok)
                    .Set("latencyMs",
                         static_cast<int>(result.latency.InMilliseconds()))
                    .Set("proxy", std::move(proxy));
            if (result.status) {
              out.Set("status", *result.status);
            }
            if (result.body) {
              out.Set("body", *result.body);
            }
            if (!result.ok) {
              std::string message =
                  result.profile_closed
                      ? std::string("The agent's profile was closed during "
                                    "the test")
                      : net::ErrorToString(result.net_error);
              out.Set("error",
                      base::DictValue()
                          .Set("code",
                               net::ErrorToShortString(result.net_error))
                          .Set("message", message)
                          .Set("proxyAuthFailed", result.proxy_auth_failed));
            }
            std::move(callback).Run(
                ToolResult::Json(base::Value(std::move(out))));
          },
          *id, DescribeProxy(context, *id), std::move(callback)));
}

// Sessions ------------------------------------------------------------------

void OpenSession(const ToolContext& context,
                 const base::DictValue& args,
                 ToolCallback callback) {
  const std::string* agent = GetString(args, "agent");
  if (!agent) {
    std::move(callback).Run(ToolResult::Error(MissingArgument("agent")));
    return;
  }
  if (!context.service->profiles().Exists(*agent)) {
    std::move(callback).Run(ToolResult::Error(
        "Unknown agent: " + *agent + " (create-agent first)"));
    return;
  }
  std::string error;
  std::optional<base::TimeDelta> idle_timeout =
      GetIdleTimeout(args, DefaultSessionIdleTimeout(), &error);
  if (!idle_timeout) {
    std::move(callback).Run(ToolResult::Error(error));
    return;
  }
  SessionManager& sessions = context.service->sessions();
  // Several sessions per agent are allowed, but usually a leak: say so.
  base::ListValue others;
  for (const Session* other : sessions.SessionsOf(*agent)) {
    others.Append(base::DictValue()
                      .Set("sessionId", other->id)
                      .Set("openedAt", base::TimeFormatAsIso8601(other->opened))
                      .Set("lastActivityAt",
                           base::TimeFormatAsIso8601(other->last_activity))
                      .Set("tabs", static_cast<int>(
                                       sessions.TabsOf(other->id).size())));
  }
  const Session* opened = sessions.Open(*agent, *idle_timeout);
  if (!opened) {
    // Isolated Profiles on and this Profile accepts no work (draining).
    std::move(callback).Run(ToolResult::ProfileFailure(
        BrowserProfileFailure(BrowserProfileError::kProfileNotReady)));
    return;
  }
  const Session& session = *opened;
  base::DictValue result = DescribeSession(context, session);
  if (!others.empty()) {
    result.Set("warning",
               base::StrCat({"Agent ", *agent, " already has ",
                             base::NumberToString(others.size()),
                             " open session(s): reuse one, or close-session "
                             "the ones you no longer need."}));
    result.Set("openSessions", std::move(others));
  }
  // A browser-level CDP connection scoped to the session.
  // With isolated Profiles on the endpoint carries the session's own bearer
  // grant (?grant=), bound to its owner tuple and revoked with the session.
  result.Set("cdpEndpoint",
             WithAccessToken(base::StrCat({"ws://", HostOrDefault(context),
                                           "/devtools/session/", session.id,
                                           GrantQuery(session.id)})));
  std::move(callback).Run(ToolResult::Json(base::Value(std::move(result))));
}

void ListSessions(const ToolContext& context,
                  const base::DictValue& args,
                  ToolCallback callback) {
  base::ListValue list;
  for (const Session* session : context.service->sessions().List()) {
    list.Append(DescribeSession(context, *session));
  }
  std::move(callback).Run(ToolResult::Json(
      base::Value(base::DictValue().Set("sessions", std::move(list)))));
}

void CloseSession(const ToolContext& context,
                  const base::DictValue& args,
                  ToolCallback callback) {
  const std::string* session_id = GetString(args, "sessionId");
  if (!session_id) {
    std::move(callback).Run(ToolResult::Error(MissingArgument("sessionId")));
    return;
  }
  if (!context.service->sessions().Close(*session_id)) {
    std::move(callback).Run(
        ToolResult::Error("Unknown session: " + *session_id));
    return;
  }
  std::move(callback).Run(ToolResult::Json(base::Value(
      base::DictValue().Set("sessionId", *session_id).Set("closed", true))));
}

void UpdateSession(const ToolContext& context,
                   const base::DictValue& args,
                   ToolCallback callback) {
  const std::string* session_id = GetString(args, "sessionId");
  if (!session_id) {
    std::move(callback).Run(ToolResult::Error(MissingArgument("sessionId")));
    return;
  }
  SessionManager& sessions = context.service->sessions();
  const Session* session = sessions.Get(*session_id);
  if (!session) {
    std::move(callback).Run(
        ToolResult::Error("Unknown session: " + *session_id));
    return;
  }
  std::string error;
  std::optional<base::TimeDelta> idle_timeout =
      GetIdleTimeout(args, session->idle_timeout, &error);
  if (!idle_timeout) {
    std::move(callback).Run(ToolResult::Error(error));
    return;
  }
  sessions.SetIdleTimeout(*session_id, *idle_timeout);
  std::move(callback).Run(ToolResult::Json(
      base::Value(DescribeSession(context, *sessions.Get(*session_id)))));
}

// Tabs ----------------------------------------------------------------------

void AllocateTab(const ToolContext& context,
                 const base::DictValue& args,
                 ToolCallback callback) {
  const std::string* session_id = GetString(args, "sessionId");
  if (!session_id) {
    std::move(callback).Run(ToolResult::Error(MissingArgument("sessionId")));
    return;
  }
  std::string error;
  std::optional<gfx::Size> viewport = GetViewport(args, &error);
  if (!error.empty()) {
    std::move(callback).Run(ToolResult::Error(error));
    return;
  }
  const std::string* url = args.FindString("url");
  auto contents = context.service->sessions().AllocateTab(
      *session_id, url ? GURL(*url) : GURL(), viewport);
  if (!contents.has_value()) {
    std::move(callback).Run(ToolResult::Error(contents.error()));
    return;
  }
  std::move(callback).Run(
      ToolResult::Json(base::Value(DescribeTab(context, *contents))));
}

void ReleaseTab(const ToolContext& context,
                const base::DictValue& args,
                ToolCallback callback) {
  std::string error;
  content::WebContents* contents = GetLeasedTab(context, args, &error);
  if (!contents) {
    std::move(callback).Run(ToolResult::Error(error));
    return;
  }
  const std::string* session_id = GetString(args, "sessionId");
  if (session_id && SessionManager::SessionOf(contents) != *session_id) {
    std::move(callback).Run(ToolResult::Error(
        "The tab is not leased to session " + *session_id));
    return;
  }
  std::string target_id = *args.FindString("targetId");
  context.service->sessions().ReleaseTab(contents);
  std::move(callback).Run(ToolResult::Json(base::Value(
      base::DictValue().Set("targetId", target_id).Set("closed", true))));
}

// Waits for the next primary main frame navigation to finish.
class NavigationWaiter : public content::WebContentsObserver {
 public:
  static void Start(content::WebContents* contents, ToolCallback callback) {
    // Owns itself until it replies.
    new NavigationWaiter(contents, std::move(callback));
  }

 private:
  NavigationWaiter(content::WebContents* contents, ToolCallback callback)
      : content::WebContentsObserver(contents), callback_(std::move(callback)) {
    timer_.Start(FROM_HERE, kNavigationTimeout,
                 base::BindOnce(&NavigationWaiter::OnTimeout,
                                base::Unretained(this)));
  }
  ~NavigationWaiter() override = default;

  void DidFinishNavigation(content::NavigationHandle* handle) override {
    if (!handle->IsInPrimaryMainFrame() || handle->IsSameDocument()) {
      return;
    }
    base::DictValue result;
    result.Set("url", handle->GetURL().spec());
    result.Set("committed", handle->HasCommitted());
    if (handle->GetNetErrorCode() != net::OK) {
      result.Set("error", net::ErrorToShortString(handle->GetNetErrorCode()));
    }
    Reply(ToolResult::Json(base::Value(std::move(result))));
  }

  void WebContentsDestroyed() override {
    Reply(ToolResult::Error("The tab was closed"));
  }

  void OnTimeout() {
    Reply(ToolResult::Json(base::Value(
        base::DictValue()
            .Set("url", web_contents()->GetVisibleURL().spec())
            .Set("loading", true))));
  }

  void Reply(ToolResult result) {
    std::move(callback_).Run(std::move(result));
    delete this;
  }

  ToolCallback callback_;
  base::OneShotTimer timer_;
};

void NavigateTab(const ToolContext& context,
                 const base::DictValue& args,
                 ToolCallback callback) {
  std::string error;
  content::WebContents* contents = GetLeasedTab(context, args, &error);
  const std::string* url_string = GetString(args, "url");
  if (!contents || !url_string) {
    std::move(callback).Run(
        ToolResult::Error(contents ? MissingArgument("url") : error));
    return;
  }
  GURL url(*url_string);
  if (!url.is_valid()) {
    std::move(callback).Run(ToolResult::Error("Invalid URL: " + *url_string));
    return;
  }
  NavigationWaiter::Start(contents, std::move(callback));
  content::NavigationController::LoadURLParams params(url);
  params.transition_type = ui::PAGE_TRANSITION_TYPED;
  contents->GetController().LoadURLWithParams(params);
}

void SetTabViewport(const ToolContext& context,
                    const base::DictValue& args,
                    ToolCallback callback) {
  std::string error;
  content::WebContents* contents = GetLeasedTab(context, args, &error);
  std::optional<gfx::Size> size;
  if (contents) {
    size = GetViewport(args, &error);
    if (!size && error.empty()) {
      error = MissingArgument("width/height");
    }
  }
  if (!error.empty()) {
    std::move(callback).Run(ToolResult::Error(error));
    return;
  }
  gfx::Size applied = context.service->sessions().SetViewport(contents, *size);
  std::move(callback).Run(ToolResult::Json(base::Value(
      base::DictValue()
          .Set("width", applied.width())
          .Set("height", applied.height()))));
}

void CaptureTab(const ToolContext& context,
                const base::DictValue& args,
                ToolCallback callback) {
  std::string error;
  content::WebContents* contents = GetLeasedTab(context, args, &error);
  if (!contents) {
    std::move(callback).Run(ToolResult::Error(error));
    return;
  }
  const std::string* format = args.FindString("format");
  bool png = format && *format == "png";
  if (format && !png && *format != "jpeg") {
    std::move(callback).Run(ToolResult::Error("format must be jpeg or png"));
    return;
  }
  content::RenderWidgetHostView* view = contents->GetRenderWidgetHostView();
  if (!view) {
    std::move(callback).Run(ToolResult::Error("The tab has no view yet"));
    return;
  }
  // CSS pixels (not device pixels): a quarter of the data on 2x screens.
  // Crop to the agent's viewport, which may be smaller than the view of the
  // active tab.
  gfx::Rect source(view->GetViewBounds().size());
  if (std::optional<gfx::Size> viewport =
          SessionManager::ViewportOf(contents)) {
    source.Intersect(gfx::Rect(*viewport));
  }
  view->CopyFromSurface(
      source, source.size(), kCaptureTimeout,
      base::BindOnce(
          [](bool png, ToolCallback callback,
             const content::CopyFromSurfaceResult& result) {
            if (!result.has_value() || result->bitmap.drawsNothing()) {
              std::move(callback).Run(
                  ToolResult::Error("Could not capture the tab"));
              return;
            }
            std::optional<std::vector<uint8_t>> encoded =
                png ? gfx::PNGCodec::EncodeBGRASkBitmap(
                          result->bitmap, /*discard_transparency=*/true)
                    : gfx::JPEGCodec::Encode(result->bitmap, kJpegQuality);
            if (!encoded) {
              std::move(callback).Run(
                  ToolResult::Error("Could not encode the capture"));
              return;
            }
            std::move(callback).Run(
                ToolResult::Image(base::Base64Encode(*encoded),
                                  png ? "image/png" : "image/jpeg"));
          },
          png, std::move(callback)));
}

// Browser-level tools -------------------------------------------------------
//
// Not bound to a Profile: routed through BrowserProfileRouter, admin-only
// (except get-capabilities), schemas reject unknown properties. There is no
// invalid-argument error code in the contract: malformed arguments use
// profile_failed with a fixed message (never an echo of the input).

// The router, or null after replying `unsupported` (isolated profiles off).
BrowserProfileRouter* RouterOrReply(ToolCallback& callback) {
  BrowserProfileRouter* router = BrowserProfileRouter::Get();
  if (!router) {
    std::move(callback).Run(
        ToolResult::ProfileFailure(BrowserProfileError::kUnsupported));
  }
  return router;
}

ToolResult BadArguments() {
  return ToolResult::ProfileFailure(BrowserProfileFailure(
      BrowserProfileError::kProfileFailed, "Unexpected or malformed arguments."));
}

// Every key of `args` is one of `allowed` (additionalProperties:false).
bool OnlyKeys(const base::DictValue& args,
              std::initializer_list<std::string_view> allowed) {
  for (const auto [key, value] : args) {
    if (std::find(allowed.begin(), allowed.end(), std::string_view(key)) ==
        allowed.end()) {
      return false;
    }
  }
  return true;
}

void ReplyRecord(ToolCallback callback,
                 base::expected<ProfileRecord, BrowserProfileFailure> result) {
  if (!result.has_value()) {
    std::move(callback).Run(ToolResult::ProfileFailure(result.error()));
    return;
  }
  std::move(callback).Run(ToolResult::Json(
      base::Value(base::DictValue().Set("profile", result->ToValue()))));
}

void GetCapabilitiesTool(const base::DictValue& args, ToolCallback callback) {
  if (!args.empty()) {
    std::move(callback).Run(BadArguments());
    return;
  }
  std::move(callback).Run(ToolResult::Json(base::Value(BuildCapabilities())));
}

void CreateBrowserProfileTool(const base::DictValue& args,
                              ToolCallback callback) {
  BrowserProfileRouter* router = RouterOrReply(callback);
  if (!router) {
    return;
  }
  const std::string* request_id = args.FindString("requestId");
  const std::string* workspace = args.FindString("workspaceAgent");
  const base::DictValue* persona = args.FindDict("persona");
  const base::Value* proxy = args.Find("proxy");
  if (!OnlyKeys(args,
                {"requestId", "workspaceAgent", "persona", "proxy"}) ||
      !request_id || !workspace || !persona ||
      !IsValidWorkspaceAgentSlug(*workspace) ||
      (proxy && !(proxy->is_none() || proxy->is_string() ||
                  proxy->is_dict()))) {
    std::move(callback).Run(BadArguments());
    return;
  }
  base::Uuid uuid = base::Uuid::ParseCaseInsensitive(*request_id);
  if (!uuid.is_valid()) {
    std::move(callback).Run(BadArguments());
    return;
  }
  CreateProfileArgs create;
  create.request_id = uuid.AsLowercaseString();
  create.workspace_agent = *workspace;
  create.persona = base::Value(persona->Clone());
  if (proxy && !proxy->is_none()) {
    create.proxy = proxy->Clone();
  }
  router->CreateProfile(std::move(create),
                        base::BindOnce(&ReplyRecord, std::move(callback)));
}

void ListBrowserProfilesTool(const base::DictValue& args,
                             ToolCallback callback) {
  BrowserProfileRouter* router = RouterOrReply(callback);
  if (!router) {
    return;
  }
  if (!args.empty()) {
    std::move(callback).Run(BadArguments());
    return;
  }
  base::expected<ProfileList, BrowserProfileFailure> list =
      router->ListProfiles();
  if (!list.has_value()) {
    std::move(callback).Run(ToolResult::ProfileFailure(list.error()));
    return;
  }
  base::ListValue profiles;
  for (const ProfileRecord& record : list->profiles) {
    base::DictValue value = record.ToValue();
    // A ready Profile reports its live committed persona (a persona replaced
    // while drained is not in the registry's first-load summary).
    if (record.lifecycle == "ready") {
      base::expected<ResolvedProfile, BrowserProfileFailure> resolved =
          router->Resolve(record.core_profile_key);
      if (resolved.has_value()) {
        if (std::optional<base::DictValue> summary =
                ManagedProfilePersonaSummary(resolved->profile)) {
          value.Set("personaSummary", std::move(*summary));
        }
      }
    }
    profiles.Append(std::move(value));
  }
  std::move(callback).Run(ToolResult::Json(base::Value(
      base::DictValue()
          .Set("profiles", std::move(profiles))
          .Set("browserEpoch", list->browser_epoch))));
}

// `{coreProfileKey}` only. Replies and returns null on bad arguments.
const std::string* GetKeyArgument(const base::DictValue& args,
                                  ToolCallback& callback) {
  if (!OnlyKeys(args, {"coreProfileKey"})) {
    std::move(callback).Run(BadArguments());
    return nullptr;
  }
  const std::string* key = args.FindString("coreProfileKey");
  if (!key || !IsValidBrowserProfileKey(*key)) {
    std::move(callback).Run(
        ToolResult::ProfileFailure(BrowserProfileError::kInvalidProfileKey));
    return nullptr;
  }
  return key;
}

void LoadBrowserProfileTool(const base::DictValue& args,
                            ToolCallback callback) {
  BrowserProfileRouter* router = RouterOrReply(callback);
  if (!router) {
    return;
  }
  if (const std::string* key = GetKeyArgument(args, callback)) {
    router->LoadProfile(*key,
                        base::BindOnce(&ReplyRecord, std::move(callback)));
  }
}

void StopBrowserProfileTool(const base::DictValue& args,
                            ToolCallback callback) {
  BrowserProfileRouter* router = RouterOrReply(callback);
  if (!router) {
    return;
  }
  if (const std::string* key = GetKeyArgument(args, callback)) {
    router->StopProfile(*key,
                        base::BindOnce(&ReplyRecord, std::move(callback)));
  }
}

void DeleteBrowserProfileTool(const base::DictValue& args,
                              ToolCallback callback) {
  BrowserProfileRouter* router = RouterOrReply(callback);
  if (!router) {
    return;
  }
  if (const std::string* key = GetKeyArgument(args, callback)) {
    router->DeleteProfile(*key,
                          base::BindOnce(&ReplyRecord, std::move(callback)));
  }
}

constexpr char kBrowserNoArgs[] =
    R"({"type":"object","properties":{},"additionalProperties":false})";

constexpr char kCreateBrowserProfileArgs[] = R"({"type":"object","properties":{
  "requestId":{"type":"string","format":"uuid","description":"Idempotency key: the same requestId with the same arguments returns the same profile; with different arguments it fails with request_conflict."},
  "workspaceAgent":{"type":"string","pattern":"^[a-z0-9]+(-[a-z0-9]+)*$","maxLength":64,"description":"The workspace agent (storage partition slug) created inside the new Chromium Profile. Not \"tmp-\"."},
  "persona":{"type":"object","description":"The profile's fingerprint persona (same fields as set-fingerprint; preset required). The seed is generated by the browser and never returned."},
  "proxy":{"oneOf":[{"type":"string"},{"type":"object"}],"description":"Optional proxy of the workspace agent (same forms as create-agent). It is stored encrypted; a proxy that cannot be read back fails the load with proxy_not_ready."}},
  "required":["requestId","workspaceAgent","persona"],"additionalProperties":false})";

constexpr char kCoreProfileKeyArgs[] = R"({"type":"object","properties":{
  "coreProfileKey":{"type":"string","pattern":"^bp_[0-9a-f]{32}$"}},
  "required":["coreProfileKey"],"additionalProperties":false})";

constexpr BrowserTool kBrowserTools[] = {
    {"get-capabilities",
     "Capabilities of this browser: {capabilitiesVersion, isolatedProfiles: "
     "{supported, enabled}, scopedRouting, profileScopeMetadata, "
     "bindingVersion, browserEpoch}. Public and read-only. Clients must not "
     "attempt isolated profile operations unless supported, enabled and "
     "scopedRouting are all true.",
     kBrowserNoArgs, /*admin_only=*/false, &GetCapabilitiesTool},
    {"create-browser-profile",
     "Admin only. Create a persistent isolated Chromium Profile (stopped). "
     "Idempotent by requestId. Returns {profile}: coreProfileKey, "
     "workspaceAgent, lifecycleEpoch, browserEpoch, lifecycle, loaded, "
     "deletionPending, personaSummary, lastErrorCode (no paths, seeds or "
     "credentials). Takes no profile selector.",
     kCreateBrowserProfileArgs, /*admin_only=*/true,
     &CreateBrowserProfileTool},
    {"list-browser-profiles",
     "Admin only. List the isolated Chromium Profiles and the browserEpoch. "
     "Takes no profile selector.",
     kBrowserNoArgs, /*admin_only=*/true, &ListBrowserProfilesTool},
    {"load-browser-profile",
     "Admin only. Load a Chromium Profile and wait until it is ready (the "
     "persona and proxy are in place before any work). Concurrent loads of "
     "one key share one initialisation. Returns {profile}.",
     kCoreProfileKeyArgs, /*admin_only=*/true, &LoadBrowserProfileTool},
    {"stop-browser-profile",
     "Admin only. Drain a Chromium Profile (close its sessions, tabs, workers "
     "and connections, flush storage) and report it stopped. Never stops the "
     "browser or another profile. drain_timeout leaves it draining.",
     kCoreProfileKeyArgs, /*admin_only=*/true, &StopBrowserProfileTool},
    {"delete-browser-profile",
     "Admin only. Delete a stopped Chromium Profile with no sessions, tabs, "
     "workers or connections (profile_busy otherwise). Never the startup "
     "profile.",
     kCoreProfileKeyArgs, /*admin_only=*/true, &DeleteBrowserProfileTool},
};

// Tool table ----------------------------------------------------------------

constexpr char kNoArgs[] = R"({"type":"object","properties":{}})";

constexpr char kAgentIdArgs[] = R"({"type":"object","properties":{
  "id":{"type":"string","description":"Agent id: kebab-case slug, max 64 chars."}},
  "required":["id"]})";

constexpr char kCreateAgentArgs[] = R"({"type":"object","properties":{
  "id":{"type":"string","description":"Agent id: kebab-case slug, max 64 chars (not with throwaway; \"tmp-\" is reserved)."},
  "throwaway":{"type":"boolean","description":"A temporary agent for a one-off job: generated id (tmp-...), storage only in memory (nothing on disk, gone with the browser), deleted with its tabs and save-text files after idleMinutes without activity. No avatar or persistSessionCookies; state-save/state-load refused. At most 50 at once."},
  "idleMinutes":{"type":"integer","description":"Throwaway agents: delete after this many minutes without activity (1-1440, default 15)."},
  "name":{"type":"string","description":"Friendly name, shown on the agent's tabs (max 64 chars; default: the id)."},
  "color":{"type":"string","enum":["grey","blue","red","yellow","green","pink","purple","cyan","orange"],"description":"Color of the agent's tabs (default: picked from the id)."},
  "avatar":{"type":"string","description":"Optional image: https: or data:image/ URL (max 256 KB); empty removes it."},
  "persistSessionCookies":{"type":"boolean","description":"Keep session cookies (no expiry) across browser restarts, like Chrome's \"Continue where you left off\" (default true). A change applies at the next browser start."},
  "proxy":{"oneOf":[{"type":"string","description":"\"scheme://[user[:password]@]host:port\"; scheme http, https or socks5. SOCKS takes no credentials."},{"type":"object","properties":{"scheme":{"type":"string","enum":["http","https","socks5"]},"host":{"type":"string","description":"Hostname or IP literal, no brackets."},"port":{"type":"integer","description":"1-65535."},"username":{"type":"string","description":"http/https only."},"password":{"type":"string","description":"http/https only; needs a username. Stored encrypted, never returned."},"bypass":{"type":"array","items":{"type":"string"},"description":"Hosts that go direct, e.g. \"*.internal\" or \"10.0.0.0/8\"."}},"required":["scheme","host","port"]}],"description":"The agent's own proxy: all its traffic goes through it, with no direct fallback."}}})";

constexpr char kUpdateAgentArgs[] = R"({"type":"object","properties":{
  "id":{"type":"string"},
  "name":{"type":"string","description":"Friendly name, shown on the agent's tabs (max 64 chars; default: the id)."},
  "color":{"type":"string","enum":["grey","blue","red","yellow","green","pink","purple","cyan","orange"],"description":"Color of the agent's tabs (default: picked from the id)."},
  "avatar":{"type":"string","description":"Optional image: https: or data:image/ URL (max 256 KB); empty removes it."},
  "persistSessionCookies":{"type":"boolean","description":"Keep session cookies (no expiry) across browser restarts, like Chrome's \"Continue where you left off\" (default true). A change applies at the next browser start."},
  "proxy":{"oneOf":[{"type":"string","description":"\"scheme://[user[:password]@]host:port\"; scheme http, https or socks5. SOCKS takes no credentials."},{"type":"object","properties":{"scheme":{"type":"string","enum":["http","https","socks5"]},"host":{"type":"string","description":"Hostname or IP literal, no brackets."},"port":{"type":"integer","description":"1-65535."},"username":{"type":"string","description":"http/https only."},"password":{"type":"string","description":"http/https only; needs a username. Stored encrypted, never returned."},"bypass":{"type":"array","items":{"type":"string"},"description":"Hosts that go direct, e.g. \"*.internal\" or \"10.0.0.0/8\"."}},"required":["scheme","host","port"]},{"type":"null","description":"Clears the proxy: the agent connects directly."}],"description":"The agent's own proxy (absent: unchanged). Applies live: open tabs keep working and use it at once."},
  "idleMinutes":{"type":"integer","description":"Throwaway agents only: delete after this many minutes without activity (1-1440)."}},
  "required":["id"]})";

constexpr char kOpenSessionArgs[] = R"({"type":"object","properties":{
  "agent":{"type":"string","description":"Agent id."},
  "idleTimeoutMinutes":{"type":"integer","description":"Close the session after this many minutes without activity (default 0 = never)."}},
  "required":["agent"]})";

constexpr char kUpdateSessionArgs[] = R"({"type":"object","properties":{
  "sessionId":{"type":"string"},
  "idleTimeoutMinutes":{"type":"integer","description":"Close the session after this many minutes without activity (0 = never), counted from now."}},
  "required":["sessionId"]})";

constexpr char kSessionIdArgs[] = R"({"type":"object","properties":{
  "sessionId":{"type":"string"}},"required":["sessionId"]})";

constexpr char kAllocateTabArgs[] = R"({"type":"object","properties":{
  "sessionId":{"type":"string"},
  "url":{"type":"string","description":"URL to open (default about:blank)."},
  "width":{"type":"integer","description":"Viewport width in CSS px."},
  "height":{"type":"integer","description":"Viewport height in CSS px."}},
  "required":["sessionId"]})";

constexpr char kReleaseTabArgs[] = R"({"type":"object","properties":{
  "targetId":{"type":"string"},
  "sessionId":{"type":"string","description":"Optional; checked if given."}},
  "required":["targetId"]})";

constexpr char kNavigateTabArgs[] = R"({"type":"object","properties":{
  "targetId":{"type":"string"},"url":{"type":"string"}},
  "required":["targetId","url"]})";

constexpr char kViewportArgs[] = R"({"type":"object","properties":{
  "targetId":{"type":"string"},
  "width":{"type":"integer"},"height":{"type":"integer"}},
  "required":["targetId","width","height"]})";

constexpr char kCaptureArgs[] = R"({"type":"object","properties":{
  "targetId":{"type":"string"},
  "format":{"type":"string","enum":["jpeg","png"],"description":"Default jpeg."}},
  "required":["targetId"]})";

constexpr char kSetProxyAllArgs[] = R"({"type":"object","properties":{
  "proxy":{"oneOf":[{"type":"string","description":"\"scheme://[user[:password]@]host:port\"; scheme http, https or socks5. SOCKS takes no credentials."},{"type":"object","properties":{"scheme":{"type":"string","enum":["http","https","socks5"]},"host":{"type":"string","description":"Hostname or IP literal, no brackets."},"port":{"type":"integer","description":"1-65535."},"username":{"type":"string","description":"http/https only."},"password":{"type":"string","description":"http/https only; needs a username. Stored encrypted, never returned."},"bypass":{"type":"array","items":{"type":"string"},"description":"Hosts that go direct, e.g. \"*.internal\" or \"10.0.0.0/8\"."}},"required":["scheme","host","port"]},{"type":"null","description":"Clears the proxy of each agent."}],"description":"The proxy to copy into each agent (each keeps its own copy)."},
  "agentIds":{"type":"array","items":{"type":"string"},"description":"Agent ids to set. Default: all persistent agents (not throwaway)."}},
  "required":["proxy"]})";

constexpr char kAssignProxiesArgs[] = R"({"type":"object","properties":{
  "proxies":{"type":"array","minItems":1,"items":{"oneOf":[{"type":"string","description":"\"scheme://[user[:password]@]host:port\"; scheme http, https or socks5."},{"type":"object","properties":{"scheme":{"type":"string","enum":["http","https","socks5"]},"host":{"type":"string"},"port":{"type":"integer"},"username":{"type":"string","description":"http/https only."},"password":{"type":"string","description":"http/https only; needs a username."},"bypass":{"type":"array","items":{"type":"string"}}},"required":["scheme","host","port"]}]},"description":"Proxies, in order: proxies[i] goes to the i-th agent."},
  "agentIds":{"type":"array","items":{"type":"string"},"description":"Agent ids, in order. Default: all persistent agents, oldest first."},
  "reuse":{"type":"boolean","description":"Repeat the proxies when there are more agents (default false: agents past the end keep their proxy)."}},
  "required":["proxies"]})";

constexpr char kTestProxyArgs[] = R"({"type":"object","properties":{
  "agentId":{"type":"string"},
  "url":{"type":"string","description":"Public http or https URL to load, no localhost or private addresses, no credentials; redirects are not followed (default https://api.ipify.org?format=json)."}},
  "required":["agentId"]})";

constexpr char kListAgentsArgs[] = R"({"type":"object","properties":{
  "avatarData":{"type":"boolean","description":"Include uploaded avatar images (large; default: summarized)."}}})";

// A raw string with its own delimiter: the descriptions contain ")" followed
// by a quote (e.g. "Google Inc. (NVIDIA)"), which would end an R"(...)" one.
constexpr char kSetFingerprintArgs[] = R"json({"type":"object","properties":{
  "fingerprint":{"type":["object","null"],"description":"The ONE fingerprint persona of the browser profile, shared by every tab, agent and storage partition (not per agent). null clears it. With preset, a new persona is generated (it keeps the profile's stable identity across presets; clear it first for a new one) and the other fields override it; without preset, the other fields change the current persona. Applied profile-wide to every tab, agent and partition: user agent, client hints, Accept-Language and navigator.language(s), navigator.platform, hardwareConcurrency, deviceMemory, screen size and color depth, devicePixelRatio, and, when given, the WebGL unmasked vendor and renderer. Changes are stored for the next run. Read get-fingerprint for the active persona and pendingRestart. Not applied: canvas, audio, fonts, media, form-control locale; WebRTC is only the native IP handling policy of proxied agents/profiles, never spoofed; other workers are not covered.","additionalProperties":false,"properties":{"preset":{"type":"string","enum":["windows-chrome","macos-chrome","linux-chrome"]},"browserVersion":{"type":"string","description":"Defaults to the engine version. An explicit version must match the engine major and build."},"locale":{"type":"string","description":"e.g. en-US; languages follows unless given."},"languages":{"type":"array","items":{"type":"string"},"minItems":1,"maxItems":8,"description":"navigator.languages; the first one is the locale."},"timezone":{"type":"string","description":"IANA id, e.g. Europe/Paris."},"hardwareConcurrency":{"type":"integer","description":"2-64."},"deviceMemory":{"type":"number","enum":[0.25,0.5,1,2,4,8],"description":"GB; a desktop persona needs at least 2 (smaller values are refused), 8 for an Apple Silicon Mac or more than 16 cores."},"screen":{"type":"object","additionalProperties":false,"properties":{"width":{"type":"integer"},"height":{"type":"integer"},"devicePixelRatio":{"type":"number","description":"1-4 in steps of 0.25."},"colorDepth":{"type":"integer","enum":[24,30]}}},"webgl":{"type":["object","null"],"description":"Optional. What getParameter(UNMASKED_VENDOR_WEBGL / UNMASKED_RENDERER_WEBGL) returns (WEBGL_debug_renderer_info), nothing else of WebGL (no limits, extensions, GLSL or version strings, rendering output). Chrome/ANGLE-shaped strings that must fit the os (Windows: Direct3D, macOS: Metal, Linux: OpenGL or Vulkan). Not generated by a preset: a preset clears it. null clears it.","additionalProperties":false,"properties":{"vendor":{"type":"string","description":"e.g. Google Inc. (NVIDIA)"},"renderer":{"type":"string","description":"e.g. ANGLE (NVIDIA, NVIDIA GeForce RTX 3060 Direct3D11 vs_5_0 ps_5_0, D3D11)"}}},"protection":{"type":["object","null"],"description":"Optional privacy protection settings (preserved across preset changes; null resets to default).","additionalProperties":false,"properties":{"level":{"type":"string","enum":["off","standard"]},"fonts":{"type":["object","null"],"additionalProperties":false,"properties":{"mode":{"type":"string","enum":["system","allowlist"]},"families":{"type":"array","items":{"type":"string"},"minItems":1,"maxItems":128}}},"webrtc":{"type":"string","enum":["default","public_interface_only","disable_non_proxied_udp"]}}}}}},
  "required":["fingerprint"]})json";

constexpr Tool kTools[] = {
    {"list-agents",
     "List agents: identity (name, color, avatar), persistSessionCookies, "
     "proxy (redacted; unreadable if it can't be read), open sessions and "
     "tabs; throwaway agents with idleMinutes and expiresAt. The "
     "fingerprint persona is profile-level, not an agent field: see "
     "get-fingerprint.",
     kListAgentsArgs, &ListAgents},
    {"get-fingerprint",
     "The ONE fingerprint persona of the browser profile, shared by every tab "
     "and agent: {fingerprint: null | the persona without its seed | "
     "{unreadable: true}, pendingRestart: boolean}.",
     kNoArgs, &GetFingerprint},
    {"set-fingerprint",
     "Set (or clear with null) the ONE fingerprint persona of the browser "
     "profile: the device every tab of every agent presents (user agent, "
     "client hints, languages, platform, cores, memory, screen, time zone "
     "and locale). The result includes applied and pendingRestart. A changed persona takes effect on the next run.",
     kSetFingerprintArgs, &SetFingerprint},
    {"create-agent",
     "Create an agent: an identity shown on its tabs, and its own "
     "cookies, logins and storage, kept across restarts (session cookies "
     "too, unless persistSessionCookies is false). proxy routes all its "
     "traffic through a proxy. throwaway: true creates a temporary agent "
     "instead (generated id, in-memory storage, deleted after idleMinutes "
     "without activity).",
     kCreateAgentArgs, &CreateAgent},
    {"update-agent",
     "Change an agent's name, color, avatar or proxy (null clears the "
     "proxy); its open tabs follow. A proxy change applies live. "
     "persistSessionCookies applies at the next browser start.",
     kUpdateAgentArgs, &UpdateAgent},
    {"set-proxy-all",
     "Copy one proxy (or null to clear) into several agents, each keeping "
     "its own copy. Default: all persistent agents.",
     kSetProxyAllArgs, &SetProxyAll},
    {"assign-proxies",
     "Give agents their own proxies, in order: proxies[i] goes to the i-th "
     "agent. reuse repeats the list when there are more agents. Agents past "
     "the end keep their proxy. Returns assigned, unchanged and unused "
     "(redacted) proxies.",
     kAssignProxiesArgs, &AssignProxies},
    {"test-proxy",
     "Check an agent's proxy: sends a request to a URL (default "
     "https://api.ipify.org?format=json) through the agent's proxy. Only "
     "public http or https targets are allowed (no localhost or private "
     "addresses, no credentials in the URL); redirects are not followed. "
     "Returns ok, latencyMs, status, a body excerpt and error details.",
     kTestProxyArgs, &TestProxy},
    {"delete-agent",
     "Close the agent's sessions and tabs and wipe its storage.",
     kAgentIdArgs, &DeleteAgent},
    {"open-session",
     "Start working as an agent. Returns a sessionId and cdpEndpoint; tabs "
     "you allocate are grouped under the agent's name and color. "
     "cdpEndpoint is a browser-level CDP WebSocket that only sees this "
     "session's tabs: use it with Playwright connectOverCDP or agent-browser "
     "--cdp. There, the default browser context is the agent's (cookies, "
     "storage), new pages (Target.createTarget, Playwright newPage) become "
     "session tabs, and Browser.close ends the session. Don't create browser "
     "contexts. Tabs you create over CDP close when that connection ends; "
     "use allocate-tab for a tab that must stay. With a timeout set, the session closes after "
     "idleTimeoutMinutes (default 0 = never) without activity (MCP calls, CDP "
     "messages, the user switching to its tabs). Warns if the agent already "
     "has open sessions: reuse or close them.",
     kOpenSessionArgs, &OpenSession},
    {"list-sessions", "List open sessions and their tabs.", kNoArgs,
     &ListSessions},
    {"close-session", "Close the session's tabs and end it.", kSessionIdArgs,
     &CloseSession},
    {"update-session",
     "Change an open session's idleTimeoutMinutes (0 = never), e.g. before "
     "handing its tab to a person for a long sign-in.",
     kUpdateSessionArgs, &UpdateSession},
    {"allocate-tab",
     "Open a background tab leased to the session, in its agent's storage. "
     "Returns targetId (in Playwright: the page whose CDP session reports "
     "it via Target.getTargetInfo) and cdpUrl (this tab's own page "
     "WebSocket). Tabs it opens (popups, target=_blank) join the session. "
     "width/height set its viewport (see set-tab-viewport).",
     kAllocateTabArgs, &AllocateTab},
    {"release-tab", "Close a leased tab.", kReleaseTabArgs, &ReleaseTab},
    {"navigate-tab",
     "Navigate a leased tab and wait until the navigation commits (not until "
     "the page has loaded or rendered: wait for your own readiness signal, "
     "e.g. a selector, on single-page apps).",
     kNavigateTabArgs, &NavigateTab},
    {"set-tab-viewport",
     "Set a leased tab's viewport in CSS px (device emulation: works for "
     "the active tab and below the window minimum, e.g. 390x844). Kept "
     "across navigations. Returns the size applied.",
     kViewportArgs, &SetTabViewport},
    {"capture-tab",
     "Screenshot of a leased tab's viewport in CSS px, JPEG unless format "
     "png (also in the background). Cheaper than the screenshot page tool.",
     kCaptureArgs, &CaptureTab},
    // CAPTCHA native detection (captcha-contract.md section 2; docs:
    // tools/shuttle/docs/MCP.md). Same access class as create-agent and
    // set-fingerprint. Handlers in captcha_tools.cc.
    {"set-captcha-rules",
     "Replace the whole CAPTCHA rule snapshot (revision, rules; the strict "
     "wire format of the contract: puzzle-slide detection only, selectors "
     "are data). An invalid snapshot is refused atomically and the old one "
     "stays; a lower revision is stale-revision unless identical. Applied "
     "to every agent tab from now on; live challenges of removed rules "
     "retire.",
     captcha_tools::kSetCaptchaRulesArgs, &captcha_tools::SetCaptchaRulesTool,
     /*captcha_privileged=*/true},
    {"get-captcha-rules",
     "Status of the applied CAPTCHA rule snapshot: {revision, applied, "
     "enabledCount, lastError?}. The rules themselves stay in the Manager.",
     captcha_tools::kGetCaptchaRulesArgs, &captcha_tools::GetCaptchaRulesTool,
     /*captcha_privileged=*/true},
    {"probe-captcha",
     "Run the CAPTCHA detector once over a leased tab's frames (detect "
     "only, never acts): {targetId, frames:[{url, ruleId?, state: "
     "\"none\"|\"candidate\"|\"ready\"|\"excluded\", missing?}]}.",
     captcha_tools::kProbeCaptchaArgs, &captcha_tools::ProbeCaptchaTool,
     /*captcha_privileged=*/true},
    {"wait-captcha-events",
     "Long-poll the CAPTCHA event ring (256 kept): {events:[{seq, at, "
     "type: \"challenge-ready\"|\"challenge-gone\"|\"solve-started\"|"
     "\"solve-finished\", challengeId, targetId, ruleId, kind, outcome?, "
     "reason?}], cursor, dropped?}. Returns at once when events after "
     "`cursor` exist, else after waitMs (default 20000, max 30000) with an "
     "empty list.",
     captcha_tools::kWaitCaptchaEventsArgs,
     &captcha_tools::WaitCaptchaEventsTool,
     /*captcha_privileged=*/true},
    {"get-captcha-challenge",
     "One challenge's captured state: {challengeId, targetId, ruleId, type, "
     "stateRevision, capturedAt, images:{role:{mime,b64,width,height,source}}, "
     "instruction|null, geometry:{role:{x,y,width,height}} (CSS px in the "
     "frame viewport at capture), frameUrl}. Errors: challenge-not-found, "
     "challenge-gone, challenge-capturing.",
     captcha_tools::kChallengeIdArgs, &captcha_tools::GetCaptchaChallengeTool,
     /*captcha_privileged=*/true},
    {"diagnose-captcha-recheck",
     "Read-only metadata comparison against a stored CAPTCHA capture. Uses "
     "the actual recheck source/screenshot paths without scrolling or input; "
     "reports all four roles, fixed failure stages, encoded-byte equality for "
     "the puzzle roles (null for handle/track, which are geometry-only "
     "control affordances) and geometry deltas. No images, hashes or URLs. "
     "Decoded-pixel equality is null/not-comparable. At most two calls, with "
     "a 10 second deadline.",
     captcha_tools::kChallengeIdArgs, &captcha_tools::DiagnoseCaptchaRecheckTool,
     /*captcha_privileged=*/true},
    {"solve-captcha-challenge",
     "Attempt one puzzle-slide solve {challengeId, stateRevision, "
     "solution.slideXProportion, verifyTimeoutMs?, deadlineMs?}: rechecks "
     "that the challenge is still fresh (stale answers with NO input sent), "
     "drags the handle with trusted input (no DevTools) per the contract's "
     "travel maths, and verifies the rule's success/failure. While it runs, "
     "mutating page tools and CDP input on that tab answer "
     "captcha-in-progress. Returns the Outcome.",
     captcha_tools::kSolveCaptchaArgs, &captcha_tools::SolveCaptchaChallengeTool,
     /*captcha_privileged=*/true},
    {"sample-captcha-trajectory",
     "Press a puzzle-slide handle and SAMPLE its trajectory without releasing "
     "{challengeId, stateRevision, limitPx?, stepPx?, stopProportion?}. Runs "
     "the same freshness recheck as solve-captcha-challenge (stale answers "
     "with no input sent), stamps mousedown at the handle centre, settles "
     "~150 ms, then moves in stepPx (default 3) increments up to limitPx "
     "(default min(track travel, 0.85 * background width)), waiting ~20 ms per "
     "step, and after each step reads the piece: {challengeId, pressed:true, "
     "samples:[{px, pieceCenter:{proportionX, proportionY} (piece centre "
     "relative to the background box, 1e-4), rotationDeg}], lastPx, limitPx, "
     "stoppedBy: \"limit\"|\"stopProportion\"}. With stopProportion the sweep "
     "stops 15 px past the first sample whose proportionX reaches it (the "
     "vendor flow). The button stays DOWN: finish-captcha-crawl releases it. "
     "One session at a time (busy); an abandoned press is released after 30 s. "
     "The tab stays locked meanwhile.",
     captcha_tools::kSampleCaptchaTrajectoryArgs,
     &captcha_tools::SampleCaptchaTrajectoryTool,
     /*captcha_privileged=*/true},
    {"finish-captcha-crawl",
     "Release a pressed crawl at targetPx and verify {challengeId, targetPx?, "
     "verifyTimeoutMs?, deadlineMs?}. targetPx is clamped to [0, limitPx]; "
     "absent, the release happens at the current position. The gesture is "
     "human-like: two swing passes around the target with a shrinking "
     "amplitude, a ~3 px overshoot back to it, a 900-1600 ms pause, then the "
     "release at the target and the rule's success/failure verdict. Answers "
     "the same Outcome as solve-captcha-challenge; no-session without a parked "
     "crawl of that challenge.",
     captcha_tools::kFinishCaptchaCrawlArgs,
     &captcha_tools::FinishCaptchaCrawlTool,
     /*captcha_privileged=*/true},
     {"reset-captcha-challenge",
     "Click a puzzle-slide widget's reset control, then wait for the picture "
     "to change {challengeId, selector, waitMs?}. The selector is the reset "
     "control's CSS (data only, e.g. #NEW_CAPTCHA svg[viewBox='0 0 16 16']); "
     "it is clicked at its element centre through the trusted input path "
     "(never dragged). Then polls the challenge's stored background image "
     "bytes for up to waitMs (default 8000, 500..15000) while the detector "
     "recollects on its own: {challengeId, ruleHash, clicked:true, changed:"
     "true|false, waitedMs}. changed:true also when the challenge retired "
     "during the wait (the widget re-mounted). No events, no capture, no "
     "status change. Refuses challenge-not-found/challenge-gone/busy (a live "
     "solve or crawl is never stolen).",
     captcha_tools::kResetCaptchaChallengeArgs,
     &captcha_tools::ResetCaptchaChallengeTool,
     /*captcha_privileged=*/true},
    {"read-captcha-elements",
     "Root-scoped numeric read of arbitrary selectors {challengeId, "
     "selectors[1..8], all?}. Resolves root.querySelectorAll inside the "
     "challenge frame (never document; a match outside the root is not "
     "returned) and answers numbers only: {challengeId, ruleHash, "
     "elements:[{selectorIndex, index, count, rect:{x,y,w,h}, angleDeg, "
     "visible, canvasHash, imgSrcLen}]}. No text, attributes, src or HTML; no "
     "input, no status change. <=10 calls/second per challenge (rate-limited).",
     captcha_tools::kReadCaptchaElementsArgs,
     &captcha_tools::ReadCaptchaElementsTool,
     /*captcha_privileged=*/true},
    {"capture-captcha-elements",
     "Root-scoped pictures of up to 8 matched elements {challengeId, "
     "selectors[1..8], mode? \"rendered\"|\"source\"}. rendered (default) is "
     "CopyFromSurface of each element box; source is the element's canvas/img "
     "bytes. Caps: <=8 elements (too-many-elements), <=1024x1024 CSS px at "
     "DPR<=2 and <=2 MB per PNG, <=8 MB per call (element-too-large), <=30 "
     "calls/minute (rate-limited). Answers {challengeId, ruleHash, images:"
     "[{index, selectorIndex, mime, b64, width, height, source}]} - the only "
     "element tool that returns images, like get-captcha-challenge.",
     captcha_tools::kCaptureCaptchaElementsArgs,
     &captcha_tools::CaptureCaptchaElementsTool,
     /*captcha_privileged=*/true},
    {"run-captcha-gesture",
     "Play one trusted-input program {challengeId, anchor, steps[1..300], "
     "verify?}. Points are relative to the anchor's rect centre and must fall "
     "inside the challenge root + 16 px (outside-root, never clamped); the "
     "whole gesture runs through the trusted input path. Steps: press/move/"
     "release/click{x,y}, wait{ms 0..15000}, read{selectors[1..8]} and park. "
     "A read returns the read-captcha-elements numeric shape in the reply, or "
     "in {parked:true, lastIndex, reads} when the program parks (button kept "
     "down, tab locked; continue-captcha-gesture finishes it within 30 s). "
     "Otherwise the program ends with release and answers the Outcome "
     "(transition-based verify; baseline before the first press). Caps: <=300 "
     "steps, one active gesture browser-wide, <=3 admitted attempts per "
     "challenge per 10 min (attempt-cap).",
     captcha_tools::kRunCaptchaGestureArgs,
     &captcha_tools::RunCaptchaGestureTool,
     /*captcha_privileged=*/true},
    {"continue-captcha-gesture",
     "Finish a parked gesture program {challengeId, steps, verify?}: plays the "
     "remaining move/wait/read steps (no press/click/park), ends with release, "
     "takes a FRESH verify baseline immediately before the resume, then runs "
     "the verdict wait and answers the Outcome. The parked press must be "
     "continued within 30 s (gesture-timeout releases it). no-session without "
     "a parked program of that challenge.",
     captcha_tools::kContinueCaptchaGestureArgs,
     &captcha_tools::ContinueCaptchaGestureTool,
     /*captcha_privileged=*/true},
    {"discover-captcha-widget",
     "Read-only reconnaissance of a tab that has NO CAPTCHA rule yet, so a "
     "rule can be built {targetId, maxCandidates? 1..8 default 3}. Runs in the "
     "main frame and every reachable child frame: candidate containers by "
     "id/class keyword (captcha|verify|slide|slider|puzzle|challenge) or "
     "fixed/absolute (z>=100) overlays sized 150..900 px containing a "
     "canvas/img or a grab/pointer element, top-scored by media + pointer + "
     "size + near-centre. Per candidate: a verified-unique selector (unique "
     "#id, else tag.class, else tag.class:nth-of-type, else a short ancestor "
     "path), box, score, and up to 12 notable descendants with a role guess "
     "(background/piece/handle/track/other), selector, tag, kind, box, cursor "
     "and draggable. Answers {targetId, frames:[{origin, candidates:[...]}]}; "
     "numbers, selectors and short tokens only - never text, HTML, src, other "
     "attributes or URLs beyond the origin. No input, no events, no status "
     "change; <=5 calls/minute per tab (rate-limited).",
     captcha_tools::kDiscoverCaptchaWidgetArgs,
     &captcha_tools::DiscoverCaptchaWidgetTool,
     /*captcha_privileged=*/true},
    {"type-captcha-text",
     "Type text into a CAPTCHA input {challengeId, selector?, text, submit?}. "
     "The selector (optional) must resolve inside the challenge root and be an "
     "input/textarea/contenteditable (bad-target otherwise); it is clicked to "
     "focus first. Without a selector the challenge frame's focused element is "
     "used (not-focused when the frame is not focused). text is 1..512 "
     "printable ASCII characters and is delivered as REAL key events through "
     "the widget host (keydown + keypress/textInput + keyup), 8..25 ms apart. "
     "An optional submit selector inside the root is clicked (trusted) after "
     "the last character. Answers {challengeId, ruleHash, typed, submitted}; "
     "never echoes the text. Trusted input: tab locked, one gesture "
     "browser-wide, attempt-cap and <=3 calls/minute.",
     captcha_tools::kTypeCaptchaTextArgs,
     &captcha_tools::TypeCaptchaTextTool,
     /*captcha_privileged=*/true},
    {"fill-captcha-token",
     "Write a solver TOKEN into the page {challengeId, selector, token, "
     "submit?} - the one place a DOM write is allowed: a token captcha has no "
     "gesture and the token IS the answer. The selector must resolve inside "
     "the challenge root; input/textarea gets its value set, any other "
     "targeted element gets textContent, then input and change (bubbles) are "
     "dispatched so frameworks notice. token is 8..8192 characters, no NUL, "
     "and is never echoed. An optional submit selector inside the root is "
     "clicked (trusted) afterwards. Answers {challengeId, ruleHash, "
     "filled:true, submitted}. Same gates and caps as type-captcha-text.",
     captcha_tools::kFillCaptchaTokenArgs,
     &captcha_tools::FillCaptchaTokenTool,
     /*captcha_privileged=*/true},
    {"cancel-captcha-challenge",
     "Abandon an in-flight solve of a challenge: releases the held mouse "
     "button, unlocks the tab and answers the running solve (outcome error, "
     "reason cancelled). {ok:true, state}.",
     captcha_tools::kChallengeIdArgs, &captcha_tools::CancelCaptchaChallengeTool,
     /*captcha_privileged=*/true},
};

}  // namespace

ToolResult::ToolResult() = default;
ToolResult::ToolResult(ToolResult&&) = default;
ToolResult& ToolResult::operator=(ToolResult&&) = default;
ToolResult::~ToolResult() = default;

// static
ToolResult ToolResult::Json(base::Value value) {
  ToolResult result;
  result.content.Append(
      base::DictValue()
          .Set("type", "text")
          .Set("text", base::WriteJson(value).value_or("null")));
  if (value.is_dict()) {
    result.structured_content = std::move(value).TakeDict();
  }
  return result;
}

// static
ToolResult ToolResult::Error(std::string message) {
  ToolResult result;
  result.is_error = true;
  result.content.Append(
      base::DictValue().Set("type", "text").Set("text", std::move(message)));
  return result;
}

// static
ToolResult ToolResult::ProfileFailure(const BrowserProfileFailure& failure) {
  base::DictValue payload =
      base::DictValue().Set("error", failure.ToValue());
  ToolResult result;
  result.is_error = true;
  result.content.Append(
      base::DictValue()
          .Set("type", "text")
          .Set("text", base::WriteJson(payload).value_or("{}")));
  result.structured_content = std::move(payload);
  return result;
}

// static
ToolResult ToolResult::ProfileFailure(BrowserProfileError code) {
  return ProfileFailure(BrowserProfileFailure(code));
}

// static
ToolResult ToolResult::Image(std::string base64_data, std::string mime_type) {
  ToolResult result;
  result.content.Append(base::DictValue()
                            .Set("type", "image")
                            .Set("data", std::move(base64_data))
                            .Set("mimeType", std::move(mime_type)));
  return result;
}

base::DictValue ToolResult::ToValue() && {
  base::DictValue value;
  value.Set("content", std::move(content));
  if (structured_content) {
    value.Set("structuredContent", std::move(*structured_content));
  }
  if (is_error) {
    value.Set("isError", true);
  }
  return value;
}

base::span<const Tool> GetTools() {
  return kTools;
}

base::span<const BrowserTool> GetBrowserTools() {
  return kBrowserTools;
}

const BrowserTool* FindBrowserTool(std::string_view name) {
  for (const BrowserTool& tool : kBrowserTools) {
    if (tool.name == name) {
      return &tool;
    }
  }
  return nullptr;
}

}  // namespace shuttle
