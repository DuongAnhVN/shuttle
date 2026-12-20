// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/shuttle/captcha_rules.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include "base/json/json_writer.h"
#include "base/json/string_escape.h"
#include "base/strings/escape.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/strcat.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/values.h"
#include "crypto/sha2.h"

namespace shuttle {

namespace {

bool IsLowerHexishLabelChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
}

// ^[a-z0-9][a-z0-9-]{0,62}$ without a regex engine.
bool IsValidRuleId(std::string_view id) {
  if (id.empty() || id.size() > kMaxCaptchaRuleIdLen) {
    return false;
  }
  const char first = id.front();
  if (!((first >= 'a' && first <= 'z') || (first >= '0' && first <= '9'))) {
    return false;
  }
  for (char c : id) {
    if (!IsLowerHexishLabelChar(c)) {
      return false;
    }
  }
  return true;
}

// Selectors are DATA (contract section 1): length <= 200, no control
// characters, no NUL. They only ever reach the page through a JSON string
// literal handed to querySelector inside try/catch.
bool IsValidSelector(std::string_view selector) {
  if (selector.empty() || selector.size() > kMaxCaptchaSelectorLen) {
    return false;
  }
  for (char c : selector) {
    if ((unsigned char)c < 0x20 || (unsigned char)c == 0x7F) {
      return false;
    }
  }
  return true;
}

// The same data rules for the action selectors (reset-captcha-challenge), with
// their own, larger length bound.
bool IsValidActionSelector(std::string_view selector, size_t max_len) {
  if (selector.empty() || selector.size() > max_len) {
    return false;
  }
  for (char c : selector) {
    if ((unsigned char)c < 0x20 || (unsigned char)c == 0x7F) {
      return false;
    }
  }
  return true;
}

// A text marker (success/failure text): length bound, no NUL; other control
// characters are meaningless for matching but harmless as data.
bool IsValidText(std::string_view text, size_t max_len) {
  return !text.empty() && text.size() <= max_len && text.find('\0') ==
                                                             std::string::npos;
}

// Hosts: exact host or "*." suffix. No scheme, no port, no path (any ':',
// '/' or '@' is refused), labels of [a-z0-9-] with no empty or hyphen-edge
// label. Already lowercased by the caller.
bool IsValidHost(std::string_view host) {
  std::string_view body = host;
  if (base::StartsWith(body, "*.")) {
    body = body.substr(2);
  }
  if (body.empty() || body.find_first_of(":/@[]") != std::string_view::npos) {
    return false;
  }
  size_t labels = 0;
  size_t start = 0;
  while (start <= body.size()) {
    const size_t dot = body.find('.', start);
    const std::string_view label =
        body.substr(start, dot == std::string_view::npos
                              ? std::string_view::npos
                              : dot - start);
    // Every label (including the last one) is character-checked.
    if (label.empty() || label.front() == '-' || label.back() == '-') {
      return false;
    }
    for (char c : label) {
      if (!IsLowerHexishLabelChar(c)) {
        return false;
      }
    }
    ++labels;
    if (dot == std::string_view::npos) {
      break;
    }
    start = dot + 1;
  }
  return labels >= 1;
}

bool ParsePathPrefix(const std::string& prefix, std::string* out) {
  if (prefix.empty() || prefix.front() != '/' ||
      prefix.find('\0') != std::string::npos) {
    return false;
  }
  *out = prefix;
  return true;
}

// `{hosts: string[1..8], pathPrefixes?: string[0..8]}`, unknown keys refused.
bool ParseUrlMatch(const base::DictValue& dict,
                   const char* what,
                   bool allow_scope,
                   CaptchaUrlMatch* out,
                   std::vector<CaptchaRulesError>* errors) {
  for (const auto [key, value] : dict) {
    if (key != "hosts" && key != "pathPrefixes" &&
        !(allow_scope && key == "scope")) {
      errors->push_back({{}, base::StrCat({what, ": unknown key ", key})});
      return false;
    }
  }
  const base::ListValue* hosts = dict.FindList("hosts");
  if (!hosts || hosts->empty() || hosts->size() > kMaxCaptchaHosts) {
    errors->push_back({{}, base::StrCat({what, ": hosts needs 1..8 entries"})});
    return false;
  }
  for (const base::Value& value : *hosts) {
    const std::string* host = value.GetIfString();
    if (!host) {
      errors->push_back({{}, base::StrCat({what, ": hosts must be strings"})});
      return false;
    }
    std::string lower = base::ToLowerASCII(*host);
    if (!IsValidHost(lower)) {
      errors->push_back({{}, base::StrCat({what, ": bad host ", *host})});
      return false;
    }
    out->hosts.push_back(std::move(lower));
  }
  if (const base::ListValue* prefixes = dict.FindList("pathPrefixes")) {
    if (prefixes->size() > kMaxCaptchaPathPrefixes) {
      errors->push_back(
          {{}, base::StrCat({what, ": too many pathPrefixes"})});
      return false;
    }
    for (const base::Value& value : *prefixes) {
      const std::string* prefix = value.GetIfString();
      std::string parsed;
      if (!prefix || !ParsePathPrefix(*prefix, &parsed)) {
        errors->push_back(
            {{},
             base::StrCat({what, ": every pathPrefix starts with /"})});
        return false;
      }
      out->path_prefixes.push_back(std::move(parsed));
    }
  }
  return true;
}

bool ParseMarker(const base::DictValue& dict,
                 bool allow_url,
                 const char* what,
                 CaptchaMarkerRule* out,
                 std::vector<CaptchaRulesError>* errors) {
  for (const auto [key, value] : dict) {
    const bool known = key == "text" || key == "selector" ||
                       (allow_url && key == "url");
    if (!known) {
      errors->push_back({{}, base::StrCat({what, ": unknown key ", key})});
      return false;
    }
  }
  if (const std::string* text = dict.FindString("text")) {
    if (!IsValidText(*text, kMaxCaptchaTextLen)) {
      errors->push_back(
          {{}, base::StrCat({what, ": text needs 1..200 chars, no NUL"})});
      return false;
    }
    out->text = *text;
  }
  if (const std::string* selector = dict.FindString("selector")) {
    if (!IsValidSelector(*selector)) {
      errors->push_back(
          {{}, base::StrCat({what, ": bad selector"})});
      return false;
    }
    out->selector = *selector;
  }
  if (const std::string* url = dict.FindString("url")) {
    if (!IsValidText(*url, kMaxCaptchaTextLen)) {
      errors->push_back(
          {{}, base::StrCat({what, ": url needs 1..200 chars, no NUL"})});
      return false;
    }
    out->url = *url;
  }
  if (out->empty()) {
    errors->push_back({{}, base::StrCat({what, ": needs one of text, selector",
                                         allow_url ? ", url" : ""})});
    return false;
  }
  return true;
}

// One rule object; on false `errors` got the reason (with the rule id when
// the id itself parsed).
bool ParseOneRule(const base::Value& value,
                  CaptchaRule* out,
                  std::vector<CaptchaRulesError>* errors) {
  const base::DictValue* dict = value.GetIfDict();
  if (!dict) {
    errors->push_back({{}, "every rule is an object"});
    return false;
  }
  auto fail = [&](std::string message) {
    errors->push_back({IsValidRuleId(out->id) ? out->id : std::string(),
                       std::move(message)});
    return false;
  };
  // The id first: every later message names the rule it belongs to.
  const std::string* id = dict->FindString("id");
  if (!id || !IsValidRuleId(*id)) {
    errors->push_back({{}, "bad rule id"});
    return false;
  }
  out->id = *id;
  for (const auto [key, val] : *dict) {
    if (key != "id" && key != "name" && key != "enabled" && key != "match" &&
        key != "detect" && key != "type" && key != "binding" &&
        key != "roles" && key != "success" && key != "failure" &&
        key != "travelMode") {
      return fail(base::StrCat({"unknown key ", key}));
    }
  }
  if (const std::string* name = dict->FindString("name")) {
    if (name->size() > kMaxCaptchaRuleNameLen ||
        name->find('\0') != std::string::npos) {
      return fail("name is at most 80 chars, no NUL");
    }
    out->name = *name;
  }
  const std::optional<bool> enabled = dict->FindBool("enabled");
  if (!enabled.has_value()) {
    return fail("enabled is required");
  }
  out->enabled = *enabled;
  const std::string* type = dict->FindString("type");
  const bool generic = type && *type == "generic";
  if (type && !generic && *type != "puzzle-slide") {
    return fail("type is \"puzzle-slide\" or \"generic\"");
  }
  out->generic = generic;
  if (const std::string* mode = dict->FindString("travelMode")) {
    if (*mode == "ratio") {
      out->travel_direct = false;
    } else if (*mode == "direct") {
      out->travel_direct = true;
    } else {
      return fail("travelMode is ratio or direct");
    }
  }

  const base::DictValue* match = dict->FindDict("match");
  if (!match) {
    return fail("match is required");
  }
  for (const auto [key, val] : *match) {
    if (key != "page" && key != "frame") {
      return fail(base::StrCat({"match: unknown key ", key}));
    }
  }
  const base::DictValue* page = match->FindDict("page");
  const base::DictValue* frame = match->FindDict("frame");
  if (!page && !frame) {
    return fail("match needs page and/or frame");
  }
  if (page) {
    out->has_page = true;
    if (!ParseUrlMatch(*page, "match.page", /*allow_scope=*/false, &out->page,
                       errors)) {
      return fail("bad match.page");
    }
  }
  if (frame) {
    out->has_frame = true;
    const std::string* scope = frame->FindString("scope");
    if (!scope || (*scope != "main" && *scope != "iframe")) {
      return fail("match.frame.scope is main or iframe");
    }
    out->frame_scope_main = *scope == "main";
    if (!ParseUrlMatch(*frame, "match.frame", /*allow_scope=*/true,
                       &out->frame, errors)) {
      return fail("bad match.frame");
    }
  }

  const base::DictValue* detect = dict->FindDict("detect");
  if (!detect) {
    return fail("detect is required");
  }
  for (const auto [key, val] : *detect) {
    if (key != "root" && key != "requiredSelectors" &&
        key != "excludedSelectors" && key != "requireVisible") {
      return fail(base::StrCat({"detect: unknown key ", key}));
    }
  }
  const std::string* root = detect->FindString("root");
  if (!root || !IsValidSelector(*root)) {
    return fail("detect.root needs a selector of at most 200 chars");
  }
  out->detect.root = *root;
  if (const base::ListValue* req = detect->FindList("requiredSelectors")) {
    if (req->size() > kMaxCaptchaSelectors) {
      return fail("detect.requiredSelectors: at most 8");
    }
    for (const base::Value& item : *req) {
      const std::string* selector = item.GetIfString();
      if (!selector || !IsValidSelector(*selector)) {
        return fail("detect.requiredSelectors: bad selector");
      }
      out->detect.required_selectors.push_back(*selector);
    }
  }
  if (const base::ListValue* exc = detect->FindList("excludedSelectors")) {
    if (exc->size() > kMaxCaptchaSelectors) {
      return fail("detect.excludedSelectors: at most 8");
    }
    for (const base::Value& item : *exc) {
      const std::string* selector = item.GetIfString();
      if (!selector || !IsValidSelector(*selector)) {
        return fail("detect.excludedSelectors: bad selector");
      }
      out->detect.excluded_selectors.push_back(*selector);
    }
  }
  if (const std::optional<bool> visible = detect->FindBool("requireVisible")) {
    out->detect.require_visible = *visible;
  }

  // Roles: the puzzle-slide binding is the alias that expands to the four
  // legacy roles; a generic rule carries the role map directly (ITEM 3 wire).
  const base::DictValue* roles = dict->FindDict("roles");
  const base::DictValue* binding = dict->FindDict("binding");
  if (dict->Find("roles") && !roles) {
    return fail("roles must be an object");
  }
  if (dict->Find("binding") && !binding) {
    return fail("binding must be an object");
  }
  if (generic) {
    if (binding) {
      return fail("generic rules take roles, not binding");
    }
    if (!roles) {
      return fail("roles is required for generic rules");
    }
    if (roles->empty() || roles->size() > kMaxCaptchaRoles) {
      return fail("roles takes 1..12 entries");
    }
    for (const auto [name, spec_value] : *roles) {
      if (!IsValidCaptchaRoleName(name)) {
        return fail(base::StrCat({"roles: bad role name ", name}));
      }
      const base::DictValue* spec = spec_value.GetIfDict();
      if (!spec) {
        return fail(base::StrCat({"roles.", name, " is an object"}));
      }
      for (const auto entry : *spec) {
        const std::string& key = entry.first;
        if (key != "selector" && key != "required" && key != "kind" &&
            key != "all") {
          return fail(base::StrCat({"roles.", name, ": unknown key ", key}));
        }
      }
      const std::string* selector = spec->FindString("selector");
      if (!selector || !IsValidActionSelector(*selector,
                                              kMaxCaptchaRoleSelectorLen)) {
        return fail(base::StrCat({"roles.", name,
                                  ".selector needs 1..512 data chars"}));
      }
      CaptchaRoleSpec role;
      role.name = name;
      role.selector = *selector;
      role.required = spec->FindBool("required").value_or(false);
      role.all = spec->FindBool("all").value_or(false);
      if (const std::string* kind = spec->FindString("kind")) {
        if (*kind == "control") {
          role.control = true;
        } else if (*kind != "content") {
          return fail(base::StrCat({"roles.", name,
                                    ".kind is content or control"}));
        }
      }
      out->roles.push_back(std::move(role));
    }
    if (!CaptchaRuleHasContentRole(*out)) {
      return fail("roles needs at least one content role");
    }
  } else {
    if (roles) {
      return fail("puzzle-slide rules take binding, not roles");
    }
    if (!binding) {
      return fail("binding is required");
    }
    for (const auto [key, val] : *binding) {
      if (key != "background" && key != "piece" && key != "handle" &&
          key != "track" && key != "instruction") {
        return fail(base::StrCat({"binding: unknown key ", key}));
      }
    }
    struct {
      const char* key;
      std::string CaptchaBinding::*dest;
    } kBindingRoles[] = {
        {"background", &CaptchaBinding::background},
        {"piece", &CaptchaBinding::piece},
        {"handle", &CaptchaBinding::handle},
        {"track", &CaptchaBinding::track},
    };
    for (const auto& role : kBindingRoles) {
      const std::string* selector = binding->FindString(role.key);
      if (!selector || !IsValidSelector(*selector)) {
        return fail(base::StrCat({"binding.", role.key, ": bad selector"}));
      }
      out->binding.*(role.dest) = *selector;
    }
    if (const std::string* instruction = binding->FindString("instruction")) {
      if (!IsValidSelector(*instruction)) {
        return fail("binding.instruction: bad selector");
      }
      out->binding.instruction = *instruction;
    }
    // The alias expansion: identity with the pre-ITEM-3 four roles (all
    // required, handle/track control), so collection, digest and freshness are
    // unchanged.
    for (const auto& role : kBindingRoles) {
      CaptchaRoleSpec expanded;
      expanded.name = role.key;
      expanded.selector = out->binding.*(role.dest);
      expanded.required = true;  // Manager DEFAULT_REQUIRED_ROLES
      expanded.control = IsCaptchaControlRole(role.key);
      out->roles.push_back(std::move(expanded));
    }
  }

  if (const base::DictValue* success = dict->FindDict("success")) {
    out->has_success = true;
    if (!ParseMarker(*success, /*allow_url=*/true, "success", &out->success,
                     errors)) {
      return fail("bad success");
    }
  }
  if (const base::DictValue* failure = dict->FindDict("failure")) {
    out->has_failure = true;
    if (!ParseMarker(*failure, /*allow_url=*/false, "failure", &out->failure,
                     errors)) {
      return fail("bad failure");
    }
  }
  return true;
}

base::ListValue ToStringList(const std::vector<std::string>& values) {
  base::ListValue list;
  for (const std::string& value : values) {
    list.Append(value);
  }
  return list;
}

// The short code the puzzle-slide widget key and missing markers have always
// used (bg/pc/hd/tr); a generic role keeps its own name.
std::string LegacyRoleCode(std::string_view name) {
  if (name == "background") {
    return "bg";
  }
  if (name == "piece") {
    return "pc";
  }
  if (name == "handle") {
    return "hd";
  }
  if (name == "track") {
    return "tr";
  }
  return std::string(name);
}

// A numeric field that accepts JSON ints and doubles (base::DictValue keeps
// them as distinct types).
bool FindNumber(const base::DictValue& dict, std::string_view key, double* out) {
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

}  // namespace

// Chromium style: classes with non-trivial members declared in a header get
// their special members defined out of line.
CaptchaUrlMatch::CaptchaUrlMatch() = default;
CaptchaUrlMatch::CaptchaUrlMatch(const CaptchaUrlMatch&) = default;
CaptchaUrlMatch& CaptchaUrlMatch::operator=(const CaptchaUrlMatch&) = default;
CaptchaUrlMatch::CaptchaUrlMatch(CaptchaUrlMatch&&) = default;
CaptchaUrlMatch& CaptchaUrlMatch::operator=(CaptchaUrlMatch&&) = default;
CaptchaUrlMatch::~CaptchaUrlMatch() = default;

CaptchaDetectSpec::CaptchaDetectSpec() = default;
CaptchaDetectSpec::CaptchaDetectSpec(const CaptchaDetectSpec&) = default;
CaptchaDetectSpec& CaptchaDetectSpec::operator=(
    const CaptchaDetectSpec&) = default;
CaptchaDetectSpec::CaptchaDetectSpec(CaptchaDetectSpec&&) = default;
CaptchaDetectSpec& CaptchaDetectSpec::operator=(CaptchaDetectSpec&&) = default;
CaptchaDetectSpec::~CaptchaDetectSpec() = default;

CaptchaBinding::CaptchaBinding() = default;
CaptchaBinding::CaptchaBinding(const CaptchaBinding&) = default;
CaptchaBinding& CaptchaBinding::operator=(const CaptchaBinding&) = default;
CaptchaBinding::CaptchaBinding(CaptchaBinding&&) = default;
CaptchaBinding& CaptchaBinding::operator=(CaptchaBinding&&) = default;
CaptchaBinding::~CaptchaBinding() = default;

CaptchaRoleSpec::CaptchaRoleSpec() = default;
CaptchaRoleSpec::CaptchaRoleSpec(const CaptchaRoleSpec&) = default;
CaptchaRoleSpec& CaptchaRoleSpec::operator=(const CaptchaRoleSpec&) = default;
CaptchaRoleSpec::CaptchaRoleSpec(CaptchaRoleSpec&&) = default;
CaptchaRoleSpec& CaptchaRoleSpec::operator=(CaptchaRoleSpec&&) = default;
CaptchaRoleSpec::~CaptchaRoleSpec() = default;

CaptchaMarkerRule::CaptchaMarkerRule() = default;
CaptchaMarkerRule::CaptchaMarkerRule(const CaptchaMarkerRule&) = default;
CaptchaMarkerRule& CaptchaMarkerRule::operator=(
    const CaptchaMarkerRule&) = default;
CaptchaMarkerRule::CaptchaMarkerRule(CaptchaMarkerRule&&) = default;
CaptchaMarkerRule& CaptchaMarkerRule::operator=(CaptchaMarkerRule&&) = default;
CaptchaMarkerRule::~CaptchaMarkerRule() = default;

CaptchaRule::CaptchaRule() = default;
CaptchaRule::CaptchaRule(const CaptchaRule&) = default;
CaptchaRule& CaptchaRule::operator=(const CaptchaRule&) = default;
CaptchaRule::CaptchaRule(CaptchaRule&&) = default;
CaptchaRule& CaptchaRule::operator=(CaptchaRule&&) = default;
CaptchaRule::~CaptchaRule() = default;

bool CaptchaHostMatches(std::string_view pattern, std::string_view host) {
  if (pattern.starts_with("*.")) {
    const std::string_view rest = pattern.substr(2);  // "example.com"
    // Suffix only, with one label or more before it: "*.example.com" matches
    // "a.example.com", never the apex "example.com" (contract section 1).
    return host.size() > rest.size() + 1 && host.ends_with(rest) &&
           host[host.size() - rest.size() - 1] == '.';
  }
  return pattern == host;
}

bool CaptchaUrlMatchHits(const CaptchaUrlMatch& match,
                         std::string_view host,
                         std::string_view path) {
  if (!match.path_prefixes.empty()) {
    std::string_view normalized = path.empty() ? std::string_view("/") : path;
    bool path_hit = false;
    for (const std::string& prefix : match.path_prefixes) {
      if (normalized.starts_with(prefix)) {
        path_hit = true;
        break;
      }
    }
    if (!path_hit) {
      return false;
    }
  }
  for (const std::string& pattern : match.hosts) {
    if (CaptchaHostMatches(pattern, host)) {
      return true;
    }
  }
  return false;
}

bool IsCaptchaControlRole(std::string_view role) {
  return role == "handle" || role == "track";
}

bool CaptchaRuleAppliesToFrame(const CaptchaRule& rule,
                               bool is_main_frame,
                               std::string_view frame_host,
                               std::string_view frame_path,
                               std::string_view page_host,
                               std::string_view page_path) {
  if (rule.has_page &&
      !CaptchaUrlMatchHits(rule.page, page_host, page_path)) {
    return false;
  }
  if (is_main_frame) {
    if (rule.has_frame) {
      return rule.frame_scope_main &&
             CaptchaUrlMatchHits(rule.frame, frame_host, frame_path);
    }
    return rule.has_page;
  }
  if (rule.has_frame) {
    return !rule.frame_scope_main &&
           CaptchaUrlMatchHits(rule.frame, frame_host, frame_path);
  }
  // page-only rules check the main frame only.
  return false;
}

bool ParseCaptchaRules(const base::DictValue& args,
                       int* revision,
                       std::vector<CaptchaRule>* rules,
                       std::vector<CaptchaRulesError>* errors) {
  for (const auto [key, value] : args) {
    if (key != "revision" && key != "rules") {
      errors->push_back({{}, base::StrCat({"unknown key ", key})});
      return false;
    }
  }
  const std::optional<int> parsed_revision = args.FindInt("revision");
  const base::ListValue* list = args.FindList("rules");
  if (!parsed_revision || parsed_revision.value() < 1 || !list) {
    errors->push_back(
        {{}, "revision needs an integer >= 1 and rules a list"});
    return false;
  }
  if (list->size() > kMaxCaptchaRules) {
    errors->push_back({{}, "at most 32 rules per snapshot"});
    return false;
  }
  // `Value` has no const-ListValue ctor; `ValueView` (json_writer.h:46,
  // values.h:976) accepts the list directly.
  const std::optional<std::string> json = base::WriteJson(*list);
  if (!json || json->size() > kMaxCaptchaRulesJsonBytes) {
    errors->push_back({{}, "the rules JSON is over 64 KB"});
    return false;
  }
  std::vector<CaptchaRule> parsed;
  for (const base::Value& value : *list) {
    CaptchaRule rule;
    const size_t errors_before = errors->size();
    if (!ParseOneRule(value, &rule, errors)) {
      if (errors->size() == errors_before) {
        errors->push_back({{}, "bad rule"});
      }
      continue;
    }
    if (std::any_of(parsed.begin(), parsed.end(),
                    [&](const CaptchaRule& other) {
                      return other.id == rule.id;
                    })) {
      errors->push_back({rule.id, "duplicate rule id"});
      rule.id.clear();
      continue;
    }
    parsed.push_back(std::move(rule));
  }
  if (!errors->empty()) {
    return false;
  }
  *revision = parsed_revision.value();
  *rules = std::move(parsed);
  return true;
}

std::string SerializeCaptchaRules(const std::vector<CaptchaRule>& rules) {
  base::ListValue list;
  for (const CaptchaRule& rule : rules) {
    base::DictValue dict;
    dict.Set("id", rule.id);
    if (!rule.name.empty()) {
      dict.Set("name", rule.name);
    }
    dict.Set("enabled", rule.enabled);
    base::DictValue match;
    if (rule.has_page) {
      base::DictValue page;
      page.Set("hosts", ToStringList(rule.page.hosts));
      if (!rule.page.path_prefixes.empty()) {
        page.Set("pathPrefixes", ToStringList(rule.page.path_prefixes));
      }
      match.Set("page", std::move(page));
    }
    if (rule.has_frame) {
      base::DictValue frame;
      frame.Set("scope", rule.frame_scope_main ? "main" : "iframe");
      frame.Set("hosts", ToStringList(rule.frame.hosts));
      if (!rule.frame.path_prefixes.empty()) {
        frame.Set("pathPrefixes", ToStringList(rule.frame.path_prefixes));
      }
      match.Set("frame", std::move(frame));
    }
    dict.Set("match", std::move(match));
    base::DictValue detect;
    detect.Set("root", rule.detect.root);
    detect.Set("requiredSelectors",
               ToStringList(rule.detect.required_selectors));
    detect.Set("excludedSelectors",
               ToStringList(rule.detect.excluded_selectors));
    detect.Set("requireVisible", rule.detect.require_visible);
    dict.Set("detect", std::move(detect));
    dict.Set("type", rule.generic ? "generic" : "puzzle-slide");
    if (rule.generic) {
      // The generic wire form: the role map is the rule's identity. A
      // puzzle-slide rule keeps serializing its binding (unchanged), so the
      // snapshot identity of existing rules survives the upgrade.
      base::DictValue roles;
      for (const CaptchaRoleSpec& role : rule.roles) {
        base::DictValue entry;
        entry.Set("selector", role.selector);
        entry.Set("required", role.required);
        entry.Set("kind", role.control ? "control" : "content");
        entry.Set("all", role.all);
        roles.Set(role.name, std::move(entry));
      }
      dict.Set("roles", std::move(roles));
    } else {
      base::DictValue binding;
      binding.Set("background", rule.binding.background);
      binding.Set("piece", rule.binding.piece);
      binding.Set("handle", rule.binding.handle);
      binding.Set("track", rule.binding.track);
      if (!rule.binding.instruction.empty()) {
        binding.Set("instruction", rule.binding.instruction);
      }
      dict.Set("binding", std::move(binding));
    }
    if (rule.has_success) {
      base::DictValue success;
      if (!rule.success.text.empty()) {
        success.Set("text", rule.success.text);
      }
      if (!rule.success.selector.empty()) {
        success.Set("selector", rule.success.selector);
      }
      if (!rule.success.url.empty()) {
        success.Set("url", rule.success.url);
      }
      dict.Set("success", std::move(success));
    }
    if (rule.has_failure) {
      base::DictValue failure;
      if (!rule.failure.text.empty()) {
        failure.Set("text", rule.failure.text);
      }
      if (!rule.failure.selector.empty()) {
        failure.Set("selector", rule.failure.selector);
      }
      dict.Set("failure", std::move(failure));
    }
    if (rule.travel_direct) {
      dict.Set("travelMode", "direct");
    }
    list.Append(std::move(dict));
  }
  return base::WriteJson(list).value_or("[]");
}

std::string CanonicalRuleJson(const CaptchaRule& rule) {
  return SerializeCaptchaRules(std::vector<CaptchaRule>{rule});
}

bool IsValidCaptchaRoleName(std::string_view name) {
  if (name.empty() || name.size() > kMaxCaptchaRoleNameLen) {
    return false;
  }
  const char first = name.front();
  if (!(first >= 'a' && first <= 'z')) {
    return false;
  }
  for (char c : name) {
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
          c == '-')) {
      return false;
    }
  }
  return true;
}

const CaptchaRoleSpec* FindCaptchaRole(const CaptchaRule& rule,
                                       std::string_view name) {
  for (const CaptchaRoleSpec& role : rule.roles) {
    if (role.name == name) {
      return &role;
    }
  }
  return nullptr;
}

bool CaptchaRuleHasContentRole(const CaptchaRule& rule) {
  for (const CaptchaRoleSpec& role : rule.roles) {
    if (!role.control) {
      return true;
    }
  }
  return false;
}

bool CaptchaRootSanityOk(std::string_view root_selector,
                         double x,
                         double y,
                         double width,
                         double height,
                         double viewport_width,
                         double viewport_height) {
  std::string selector;
  base::TrimWhitespaceASCII(root_selector, base::TRIM_ALL, &selector);
  selector = base::ToLowerASCII(selector);
  if (selector == "html" || selector == "body" || selector == ":root") {
    return false;  // the page itself, not a widget
  }
  if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(width) ||
      !std::isfinite(height) || width <= 0.0 || height <= 0.0) {
    return false;  // no layout: nothing to click or drag in
  }
  if (width > kMaxCaptchaRootPx || height > kMaxCaptchaRootPx) {
    return false;
  }
  if (std::isfinite(viewport_width) && viewport_width > 0.0 &&
      width > viewport_width * kMaxCaptchaRootViewportFraction) {
    return false;
  }
  if (std::isfinite(viewport_height) && viewport_height > 0.0 &&
      height > viewport_height * kMaxCaptchaRootViewportFraction) {
    return false;
  }
  return true;
}

std::string CaptchaRuleHash(const CaptchaRule& rule) {
  const std::string digest =
      crypto::SHA256HashString(CanonicalRuleJson(rule));
  const std::string hex = base::HexEncodeLower(digest);
  return hex.substr(0, 16);
}

bool CaptchaRateAllow(std::deque<base::TimeTicks>* calls,
                      base::TimeTicks now,
                      base::TimeDelta window,
                      size_t max) {
  if (!calls || max == 0 || window <= base::TimeDelta()) {
    return false;
  }
  while (!calls->empty() && now - calls->front() >= window) {
    calls->pop_front();
  }
  if (calls->size() >= max) {
    return false;
  }
  calls->push_back(now);
  return true;
}

CaptchaProgramStep::CaptchaProgramStep() = default;
CaptchaProgramStep::CaptchaProgramStep(const CaptchaProgramStep&) = default;
CaptchaProgramStep& CaptchaProgramStep::operator=(const CaptchaProgramStep&) =
    default;
CaptchaProgramStep::CaptchaProgramStep(CaptchaProgramStep&&) = default;
CaptchaProgramStep& CaptchaProgramStep::operator=(CaptchaProgramStep&&) =
    default;
CaptchaProgramStep::~CaptchaProgramStep() = default;

bool ParseCaptchaProgramSteps(const base::ListValue& steps,
                              std::vector<CaptchaProgramStep>* out,
                              std::string* error) {
  auto fail = [&](std::string message) {
    if (error) {
      *error = std::move(message);
    }
    return false;
  };
  if (steps.empty() || steps.size() > kMaxCaptchaProgramSteps) {
    return fail("steps takes 1..300 entries");
  }
  std::vector<CaptchaProgramStep> parsed;
  for (size_t index = 0; index < steps.size(); ++index) {
    const base::DictValue* dict = steps[index].GetIfDict();
    if (!dict) {
      return fail(base::StrCat({"step ", base::NumberToString(index),
                                " is an object"}));
    }
    const std::string prefix =
        base::StrCat({"step ", base::NumberToString(index), ": "});
    const std::string* type = dict->FindString("type");
    if (!type) {
      return fail(prefix + "type is required");
    }
    CaptchaProgramStep step;
    bool needs_point = false;
    if (*type == "press") {
      step.kind = CaptchaProgramStepKind::kPress;
      needs_point = true;
    } else if (*type == "move") {
      step.kind = CaptchaProgramStepKind::kMove;
      needs_point = true;
    } else if (*type == "release") {
      step.kind = CaptchaProgramStepKind::kRelease;
      needs_point = true;
    } else if (*type == "click") {
      step.kind = CaptchaProgramStepKind::kClick;
      needs_point = true;
    } else if (*type == "wait") {
      step.kind = CaptchaProgramStepKind::kWait;
    } else if (*type == "read") {
      step.kind = CaptchaProgramStepKind::kRead;
    } else if (*type == "park") {
      step.kind = CaptchaProgramStepKind::kPark;
    } else if (*type == "key") {
      step.kind = CaptchaProgramStepKind::kKey;
    } else if (*type == "type") {
      step.kind = CaptchaProgramStepKind::kType;
    } else if (*type == "rotate") {
      step.kind = CaptchaProgramStepKind::kRotate;
    } else {
      return fail(prefix + "unknown type");
    }
    const bool is_rotate = step.kind == CaptchaProgramStepKind::kRotate;
    // Unknown keys are refused: the wire is strict like every other tool.
    for (const auto [key, value] : *dict) {
      const bool known =
          key == "type" || key == "x" || key == "y" || key == "ms" ||
          key == "clickCount" || key == "selectors" || key == "key" ||
          key == "text" || key == "cx" || key == "cy" || key == "radius" ||
          key == "fromDeg" || key == "toDeg";
      if (!known) {
        return fail(prefix + base::StrCat({"unknown key ", key}));
      }
      const bool allowed =
          key == "type"               ? true
          : (key == "x" || key == "y") ? needs_point
          : key == "clickCount"     ? step.kind == CaptchaProgramStepKind::kClick
          : key == "ms"             ? (step.kind == CaptchaProgramStepKind::kWait ||
                                       is_rotate)
          : key == "selectors"      ? step.kind == CaptchaProgramStepKind::kRead
          : key == "key"            ? step.kind == CaptchaProgramStepKind::kKey
          : key == "text"           ? step.kind == CaptchaProgramStepKind::kType
          : is_rotate               ? true  // cx/cy/radius/fromDeg/toDeg
                                    : false;
      if (!allowed) {
        return fail(prefix + base::StrCat({key, " is not valid for this type"}));
      }
    }
    if (needs_point) {
      if (!FindNumber(*dict, "x", &step.x) ||
          !FindNumber(*dict, "y", &step.y)) {
        return fail(prefix + "x and y are required");
      }
      if (!std::isfinite(step.x) || !std::isfinite(step.y) ||
          std::abs(step.x) > 16384.0 || std::abs(step.y) > 16384.0) {
        return fail(prefix + "x/y must be finite within 16384");
      }
      if (step.kind == CaptchaProgramStepKind::kClick) {
        step.click_count = dict->FindInt("clickCount").value_or(1);
        if (step.click_count < 1 || step.click_count > 3) {
          return fail(prefix + "clickCount is 1..3");
        }
      }
    }
    if (step.kind == CaptchaProgramStepKind::kWait) {
      const std::optional<int> ms = dict->FindInt("ms");
      if (!ms || *ms < 0 || *ms > 15000) {
        return fail(prefix + "ms is required, 0..15000");
      }
      step.ms = *ms;
    }
    if (step.kind == CaptchaProgramStepKind::kRead) {
      const base::ListValue* selectors = dict->FindList("selectors");
      if (!selectors || selectors->empty() || selectors->size() > 8) {
        return fail(prefix + "selectors takes 1..8 entries");
      }
      for (const base::Value& item : *selectors) {
        const std::string* selector = item.GetIfString();
        if (!selector || !IsValidCaptchaActionSelector(*selector)) {
          return fail(prefix + "bad selector");
        }
        step.selectors.push_back(*selector);
      }
    }
    if (step.kind == CaptchaProgramStepKind::kKey) {
      const std::string* key = dict->FindString("key");
      if (!key || !IsValidCaptchaProgramKey(*key)) {
        return fail(prefix +
                    "key must be Enter, Tab, Escape, Backspace or Space");
      }
      step.key = *key;
    }
    if (step.kind == CaptchaProgramStepKind::kType) {
      const std::string* text = dict->FindString("text");
      if (!text || !IsValidCaptchaTypedText(*text)) {
        return fail(prefix + "text is 1..512 printable characters");
      }
      step.text = *text;
    }
    if (is_rotate) {
      if (!FindNumber(*dict, "cx", &step.cx) ||
          !FindNumber(*dict, "cy", &step.cy) ||
          !FindNumber(*dict, "radius", &step.radius) ||
          !FindNumber(*dict, "fromDeg", &step.from_deg) ||
          !FindNumber(*dict, "toDeg", &step.to_deg)) {
        return fail(prefix + "rotate needs cx, cy, radius, fromDeg and toDeg");
      }
      const std::optional<int> ms = dict->FindInt("ms");
      if (!ms || *ms < 1 || *ms > 15000) {
        return fail(prefix + "rotate ms is required, 1..15000");
      }
      step.ms = *ms;
      if (!std::isfinite(step.cx) || !std::isfinite(step.cy) ||
          !std::isfinite(step.radius) || step.radius <= 0.0 ||
          !std::isfinite(step.from_deg) || !std::isfinite(step.to_deg)) {
        return fail(prefix + "rotate geometry must be finite with radius > 0");
      }
    }
    parsed.push_back(std::move(step));
  }
  *out = std::move(parsed);
  return true;
}

bool CaptchaProgramWellFormed(const std::vector<CaptchaProgramStep>& steps,
                              bool is_continue,
                              std::string* error) {
  auto fail = [&](std::string message) {
    if (error) {
      *error = std::move(message);
    }
    return false;
  };
  if (steps.empty()) {
    return fail("empty program");
  }
  // A continued program starts with the button already down from the park.
  bool pressed = is_continue;
  for (size_t i = 0; i < steps.size(); ++i) {
    const CaptchaProgramStep& step = steps[i];
    const std::string where =
        base::StrCat({"step ", base::NumberToString(i), ": "});
    if (step.kind == CaptchaProgramStepKind::kPress ||
        step.kind == CaptchaProgramStepKind::kClick ||
        step.kind == CaptchaProgramStepKind::kRotate) {
      if (is_continue) {
        return fail(where + "a continued program moves, types and releases");
      }
      if (pressed) {
        return fail(where + "already pressed");
      }
      // A click and a rotate are self-contained press+release pairs; a press
      // stays down until its release.
      pressed = step.kind == CaptchaProgramStepKind::kPress;
    } else if (step.kind == CaptchaProgramStepKind::kRelease) {
      if (!pressed) {
        return fail(where + "release without press");
      }
      pressed = false;
    } else if (step.kind == CaptchaProgramStepKind::kPark) {
      if (is_continue) {
        return fail(where + "a continued program must release");
      }
      if (!pressed) {
        return fail(where + "park without press");
      }
      if (i + 1 != steps.size()) {
        return fail(where + "park must be the last step");
      }
    }
  }
  if (pressed) {
    return fail("the program ends with the button down (release or park)");
  }
  if (is_continue && steps.back().kind != CaptchaProgramStepKind::kRelease) {
    return fail("a continued program must end with release");
  }
  return true;
}

bool CaptchaProgramWaitsFit(const std::vector<CaptchaProgramStep>& steps,
                            base::TimeDelta* total) {
  base::TimeDelta sum;
  for (const CaptchaProgramStep& step : steps) {
    if (step.kind == CaptchaProgramStepKind::kWait ||
        step.kind == CaptchaProgramStepKind::kRotate) {
      // A rotate's ms is the arc's duration, part of the same active budget.
      sum += base::Milliseconds(step.ms);
    }
  }
  if (total) {
    *total = sum;
  }
  return sum <= kCaptchaActiveGestureLimit;
}

bool CaptchaProgramPointInsideRoot(double point_x,
                                   double point_y,
                                   double root_x,
                                   double root_y,
                                   double root_width,
                                   double root_height) {
  if (!std::isfinite(point_x) || !std::isfinite(point_y) ||
      !std::isfinite(root_x) || !std::isfinite(root_y) ||
      !std::isfinite(root_width) || !std::isfinite(root_height) ||
      root_width <= 0.0 || root_height <= 0.0) {
    return false;
  }
  return point_x >= root_x - kCaptchaGestureMarginPx &&
         point_y >= root_y - kCaptchaGestureMarginPx &&
         point_x <= root_x + root_width + kCaptchaGestureMarginPx &&
         point_y <= root_y + root_height + kCaptchaGestureMarginPx;
}

bool ParseCaptchaVerifyOverride(const base::DictValue& verify,
                                CaptchaMarkerRule* success,
                                CaptchaMarkerRule* failure,
                                std::string* error) {
  auto fail = [&](std::string message) {
    if (error) {
      *error = std::move(message);
    }
    return false;
  };
  for (const auto [key, value] : verify) {
    if (key != "success" && key != "failure") {
      return fail(base::StrCat({"verify: unknown key ", key}));
    }
    if (!value.GetIfDict()) {
      return fail(base::StrCat({"verify.", key, " must be an object"}));
    }
  }
  std::vector<CaptchaRulesError> errors;
  if (const base::DictValue* dict = verify.FindDict("success")) {
    if (!dict->empty() &&
        !ParseMarker(*dict, /*allow_url=*/true, "verify.success", success,
                     &errors)) {
      return fail(errors.empty() ? "bad verify.success" : errors[0].error);
    }
  }
  if (const base::DictValue* dict = verify.FindDict("failure")) {
    if (!dict->empty() &&
        !ParseMarker(*dict, /*allow_url=*/true, "verify.failure", failure,
                     &errors)) {
      return fail(errors.empty() ? "bad verify.failure" : errors[0].error);
    }
  }
  return true;
}

std::string CaptchaCssEscapeIdent(std::string_view value) {
  std::string out;
  for (size_t i = 0; i < value.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(value[i]);
    const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9');
    const bool safe = alnum || c == '-' || c == '_' || c >= 0x80;
    const bool leading_digit = i == 0 && c >= '0' && c <= '9';
    if (safe && !leading_digit) {
      out += static_cast<char>(c);
      continue;
    }
    // CSS hex escape, terminated by a space so the next char is not read as a
    // hex digit.
    out += base::StringPrintf("\\%x ", static_cast<unsigned int>(c));
  }
  return out;
}

std::string CaptchaStableSelector(const CaptchaSelectorParts& parts) {
  if (!parts.id.empty() && parts.id_unique) {
    return "#" + CaptchaCssEscapeIdent(parts.id);
  }
  const std::string tag = base::ToLowerASCII(parts.tag);
  std::string cls = parts.unique_class;
  if (cls.empty() && !parts.classes.empty()) {
    cls = parts.classes.front();
  }
  if (tag.empty()) {
    return cls.empty() ? std::string()
                       : "." + CaptchaCssEscapeIdent(cls);
  }
  std::string selector = tag;
  if (!cls.empty()) {
    selector += "." + CaptchaCssEscapeIdent(cls);
  }
  if (!parts.unique_class.empty()) {
    return selector;  // tag.class matches exactly one element
  }
  const int nth = std::max(1, parts.nth_of_type);
  return selector + ":nth-of-type(" + base::NumberToString(nth) + ")";
}

namespace {

bool BoxesOverlap(const CaptchaDiscoveryBox& a, const CaptchaDiscoveryBox& b) {
  const double left = std::max(a.x, b.x);
  const double top = std::max(a.y, b.y);
  const double right = std::min(a.x + a.width, b.x + b.width);
  const double bottom = std::min(a.y + a.height, b.y + b.height);
  return right > left && bottom > top;
}

bool IsPointerCursor(const std::string& cursor) {
  return cursor == "grab" || cursor == "grabbing" || cursor == "pointer";
}

}  // namespace

std::vector<std::string> CaptchaGuessRoles(
    const CaptchaDiscoveryBox& container,
    const std::vector<CaptchaRoleCandidate>& elements) {
  std::vector<std::string> roles(elements.size(), "other");
  const double centre_x = container.x + container.width / 2.0;
  const double centre_y = container.y + container.height / 2.0;
  // background: the first big image/canvas near the top or around the centre.
  int background = -1;
  for (size_t i = 0; i < elements.size(); ++i) {
    const CaptchaRoleCandidate& element = elements[i];
    if (element.kind == CaptchaDiscoveryKind::kElement) {
      continue;
    }
    if (element.box.width <= 60.0 && element.box.height <= 60.0) {
      continue;
    }
    const double element_centre_y = element.box.y + element.box.height / 2.0;
    const bool contains_centre =
        centre_x >= element.box.x &&
        centre_x <= element.box.x + element.box.width &&
        centre_y >= element.box.y &&
        centre_y <= element.box.y + element.box.height;
    const bool upper =
        element_centre_y <= container.y + container.height * 0.6;
    if (contains_centre || upper) {
      background = static_cast<int>(i);
      break;
    }
  }
  if (background >= 0) {
    roles[background] = "background";
    // piece: the next image/canvas overlapping the background.
    for (size_t i = 0; i < elements.size(); ++i) {
      if (static_cast<int>(i) == background ||
          elements[i].kind == CaptchaDiscoveryKind::kElement) {
        continue;
      }
      if (BoxesOverlap(elements[i].box, elements[background].box)) {
        roles[i] = "piece";
        break;
      }
    }
  }
  // handle: a pointer element in the lower third, at least 20 px tall.
  int handle = -1;
  for (size_t i = 0; i < elements.size(); ++i) {
    const CaptchaRoleCandidate& element = elements[i];
    if (!IsPointerCursor(element.cursor) || element.box.height < 20.0) {
      continue;
    }
    if (element.box.y >= container.y + container.height * 2.0 / 3.0) {
      handle = static_cast<int>(i);
      break;
    }
  }
  if (handle >= 0) {
    roles[handle] = "handle";
    const int parent = elements[handle].parent_index;
    if (parent >= 0 && static_cast<size_t>(parent) < elements.size() &&
        elements[parent].box.width > 200.0) {
      roles[parent] = "track";
    }
  }
  return roles;
}

std::string CaptchaCheckSpecJson(
    const std::vector<const CaptchaRule*>& rules) {
  base::ListValue list;
  for (const CaptchaRule* rule : rules) {
    base::DictValue dict;
    dict.Set("id", rule->id);
    dict.Set("root", rule->detect.root);
    dict.Set("req", ToStringList(rule->detect.required_selectors));
    dict.Set("exc", ToStringList(rule->detect.excluded_selectors));
    dict.Set("vis", rule->detect.require_visible);
    // The role list the check script runs. `c` is the legacy short code the
    // puzzle-slide widget key and missing markers have always used (bg/pc/hd/
    // tr), so the alias keeps producing byte-identical output; a generic role
    // uses its own name.
    base::ListValue roles;
    for (const CaptchaRoleSpec& role : rule->roles) {
      base::DictValue entry;
      entry.Set("n", rule->generic ? role.name : LegacyRoleCode(role.name));
      entry.Set("s", role.selector);
      entry.Set("r", role.required);
      entry.Set("a", role.all);
      roles.Append(std::move(entry));
    }
    dict.Set("roles", std::move(roles));
    list.Append(std::move(dict));
  }
  return base::WriteJson(list).value_or("[]");
}

std::string QuoteAsJsonLiteral(std::string_view value) {
  return base::GetQuotedJSONString(value);
}

std::optional<CaptchaSlideMath> BuildSlidePlan(double slide_x_proportion,
                                               double background_width,
                                               double piece_width,
                                               double handle_width,
                                               double handle_center_x,
                                               double handle_center_y,
                                               double track_width,
                                               bool travel_direct) {
  if (!std::isfinite(slide_x_proportion) || slide_x_proportion < 0.0 ||
      slide_x_proportion > 1.0 || !std::isfinite(background_width) ||
      background_width <= 0.0 || !std::isfinite(piece_width) ||
      piece_width < 0.0 || !std::isfinite(handle_width) ||
      handle_width < 0.0 || !std::isfinite(track_width) ||
      track_width <= 0.0 || !std::isfinite(handle_center_x) ||
      !std::isfinite(handle_center_y)) {
    return std::nullopt;
  }
  const double piece_target_x = slide_x_proportion * background_width;
  double travel = piece_target_x;  // "direct", and the ratio fallback
  if (!travel_direct) {
    const double denominator = background_width - piece_width;
    if (denominator > 0.0) {
      travel = piece_target_x * (track_width - handle_width) / denominator;
    }
  }
  const double max_travel = track_width - handle_width;
  travel = std::clamp(travel, 0.0, std::max(0.0, max_travel));
  CaptchaSlideMath plan;
  plan.from_x = handle_center_x;
  plan.from_y = handle_center_y;
  plan.to_x = handle_center_x + travel;
  plan.to_y = handle_center_y;
  return plan;
}

std::optional<CaptchaCrawlMath> BuildCrawlPlan(double background_width,
                                               double handle_width,
                                               double handle_center_x,
                                               double handle_center_y,
                                               double track_width,
                                               double requested_limit_px,
                                               double requested_step_px) {
  if (!std::isfinite(background_width) || background_width <= 0.0 ||
      !std::isfinite(handle_width) || handle_width < 0.0 ||
      !std::isfinite(track_width) || track_width <= 0.0 ||
      !std::isfinite(handle_center_x) || !std::isfinite(handle_center_y)) {
    return std::nullopt;
  }
  const double max_px =
      std::min(track_width - handle_width, background_width * 0.85);
  if (!(max_px >= 1.0)) {
    return std::nullopt;  // no room to sample
  }
  CaptchaCrawlMath plan;
  plan.from_x = handle_center_x;
  plan.from_y = handle_center_y;
  plan.limit_px = (std::isfinite(requested_limit_px) &&
                   requested_limit_px > 0.0)
                      ? std::clamp(requested_limit_px, 1.0, max_px)
                      : max_px;
  plan.step_px = (std::isfinite(requested_step_px) && requested_step_px > 0.0)
                     ? std::clamp(requested_step_px, 1.0, 50.0)
                     : 3.0;
  return plan;
}

double CrawlProportion(double center, double box_origin, double box_size) {
  if (!std::isfinite(center) || !std::isfinite(box_origin) ||
      !std::isfinite(box_size) || box_size <= 0.0) {
    return 0.0;
  }
  return std::round((center - box_origin) / box_size * 1e4) / 1e4;
}

bool IsValidCaptchaActionSelector(std::string_view selector) {
  return IsValidActionSelector(selector, kMaxCaptchaActionSelectorLen);
}

bool CrawlStopAfterSample(double stop_proportion,
                          double proportion_x,
                          double px,
                          double* crossing_px) {
  if (!crossing_px || !std::isfinite(stop_proportion) ||
      stop_proportion < 0.0 || !std::isfinite(proportion_x) ||
      !std::isfinite(px)) {
    return false;  // no early stop configured (or unusable input)
  }
  if (*crossing_px < 0.0 && proportion_x >= stop_proportion) {
    *crossing_px = px;  // the crossing sample is kept; the stop follows later
  }
  return *crossing_px >= 0.0 && px >= *crossing_px + kCaptchaCrawlOvershootPx;
}

bool IsValidCaptchaTypedText(std::string_view text) {
  if (text.empty() || text.size() > kMaxCaptchaTextInputLen) {
    return false;
  }
  for (char c : text) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (byte < 0x20 || byte > 0x7E) {
      return false;  // controls, NUL and non-ASCII are refused
    }
  }
  return true;
}

bool IsValidCaptchaToken(std::string_view token) {
  if (token.size() < kMinCaptchaTokenLen ||
      token.size() > kMaxCaptchaTokenLen) {
    return false;
  }
  return token.find('\0') == std::string_view::npos;
}

bool IsValidCaptchaProgramKey(std::string_view key) {
  return key == "Enter" || key == "Tab" || key == "Escape" ||
         key == "Backspace" || key == "Space";
}

std::vector<CaptchaArcPoint> CaptchaArcPoints(double cx,
                                              double cy,
                                              double radius,
                                              double from_deg,
                                              double to_deg,
                                              int steps) {
  std::vector<CaptchaArcPoint> points;
  if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(radius) ||
      radius <= 0.0 || !std::isfinite(from_deg) || !std::isfinite(to_deg)) {
    return points;
  }
  const int count = std::clamp(steps, 1, 64);
  constexpr double kPi = 3.14159265358979323846;
  points.reserve(static_cast<size_t>(count) + 1);
  for (int i = 0; i <= count; ++i) {
    const double t = static_cast<double>(i) / count;
    const double degrees = from_deg + (to_deg - from_deg) * t;
    const double radians = degrees * kPi / 180.0;
    points.push_back({cx + radius * std::cos(radians),
                      cy + radius * std::sin(radians)});
  }
  return points;
}

}  // namespace shuttle
