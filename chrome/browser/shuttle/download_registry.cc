// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/shuttle/download_registry.h"

#include <algorithm>
#include <utility>

#include "base/files/file_path.h"
#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/task/sequenced_task_runner.h"
#include "base/task/thread_pool.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversions.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/shuttle/session_manager.h"
#include "components/download/public/common/download_danger_type.h"
#include "components/download/public/common/download_interrupt_reasons.h"
#include "components/download/public/common/download_url_parameters.h"
#include "content/public/browser/download_item_utils.h"
#include "content/public/browser/download_request_utils.h"
#include "content/public/browser/web_contents.h"
#include "net/traffic_annotation/network_traffic_annotation.h"
#include "url/gurl.h"

namespace shuttle {

namespace {

const net::NetworkTrafficAnnotationTag kShuttleDownloadTrafficAnnotation =
    net::DefineNetworkTrafficAnnotation("shuttle_download_url", R"(
        semantics {
          sender: "Shuttle"
          description:
            "Downloads a file requested by an agent through the MCP "
            "download-url tool."
          trigger: "A download-url MCP tool call."
          data: "The requested URL and standard HTTP request headers."
          destination: WEBSITE
        }
        policy {
          cookies_allowed: YES
          cookies_store: "user"
          setting: "This feature cannot be disabled in settings."
          policy_exception_justification: "Not implemented."
        })");

bool IsBlockedDangerType(download::DownloadDangerType danger) {
  switch (danger) {
    case download::DOWNLOAD_DANGER_TYPE_DANGEROUS_FILE:
    case download::DOWNLOAD_DANGER_TYPE_DANGEROUS_URL:
    case download::DOWNLOAD_DANGER_TYPE_DANGEROUS_CONTENT:
    case download::DOWNLOAD_DANGER_TYPE_UNCOMMON_CONTENT:
    case download::DOWNLOAD_DANGER_TYPE_DANGEROUS_HOST:
    case download::DOWNLOAD_DANGER_TYPE_POTENTIALLY_UNWANTED:
    case download::DOWNLOAD_DANGER_TYPE_BLOCKED_PASSWORD_PROTECTED:
    case download::DOWNLOAD_DANGER_TYPE_BLOCKED_TOO_LARGE:
    case download::DOWNLOAD_DANGER_TYPE_SENSITIVE_CONTENT_BLOCK:
    case download::DOWNLOAD_DANGER_TYPE_DEEP_SCANNED_OPENED_DANGEROUS:
    case download::DOWNLOAD_DANGER_TYPE_DANGEROUS_ACCOUNT_COMPROMISE:
    case download::DOWNLOAD_DANGER_TYPE_DEEP_SCANNED_FAILED:
    case download::DOWNLOAD_DANGER_TYPE_BLOCKED_SCAN_FAILED:
    case download::DOWNLOAD_DANGER_TYPE_FORCE_SAVE_TO_GDRIVE:
    case download::DOWNLOAD_DANGER_TYPE_FORCE_SAVE_TO_ONEDRIVE:
      return true;
    default:
      return false;
  }
}

bool IsBlocked(const download::DownloadItem& item) {
  const download::DownloadInterruptReason reason = item.GetLastReason();
  if (reason == download::DOWNLOAD_INTERRUPT_REASON_FILE_BLOCKED ||
      reason == download::DOWNLOAD_INTERRUPT_REASON_LOCAL_DOWNLOAD_BLOCKED) {
    return true;
  }
  const download::DownloadItem::InsecureDownloadStatus insecure =
      item.GetInsecureDownloadStatus();
  if (insecure == download::DownloadItem::InsecureDownloadStatus::BLOCK ||
      insecure == download::DownloadItem::InsecureDownloadStatus::SILENT_BLOCK) {
    return true;
  }
  return IsBlockedDangerType(item.GetDangerType());
}

std::string StateOf(const download::DownloadItem& item) {
  // A file Chromium marked dangerous/blocked stays `blocked`, even if the
  // bytes arrived or the item was later cancelled: there is no tool to bypass
  // the warning in the fileTools contract.
  if (IsBlocked(item)) {
    return "blocked";
  }
  switch (item.GetState()) {
    case download::DownloadItem::IN_PROGRESS:
      // Target not determined yet (or still waiting): pending; once the
      // target path is reserved it is in flight.
      return item.GetTargetFilePath().empty() ? "pending" : "in_progress";
    case download::DownloadItem::COMPLETE:
      return "complete";
    case download::DownloadItem::CANCELLED:
      return "cancelled";
    case download::DownloadItem::INTERRUPTED:
      return "interrupted";
    case download::DownloadItem::MAX_DOWNLOAD_STATE:
      return "interrupted";
  }
  return "interrupted";
}

std::string WorkspacePathUnderOut(const base::FilePath& target,
                                  const base::FilePath& out_dir) {
  if (target.empty() || out_dir.empty()) {
    return std::string();
  }
  const std::string prefix = out_dir.value() + "/";
  const std::string path = target.value();
  if (base::StartsWith(path, prefix) && path.size() > prefix.size()) {
    return "out/" + path.substr(prefix.size());
  }
  return std::string();
}

}  // namespace

DownloadRegistry::DownloadRegistry(Profile* profile, SessionManager* sessions)
    : profile_(profile), sessions_(sessions) {}

DownloadRegistry::~DownloadRegistry() {
  Shutdown();
}

void DownloadRegistry::Initialize() {
  if (initialized_) {
    return;
  }
  initialized_ = true;
  resolver_token_ = RegisterShuttleDownloadResolver(
      base::BindRepeating(&DownloadRegistry::ResolveTarget,
                          base::Unretained(this)));
  // Defer GetDownloadManager() until Profile initialization finishes (calling
  // it inside ShuttleService's constructor triggers ProfileKey::
  // GetProtoDatabaseProvider() before db_provider_ is set).
  if (base::SequencedTaskRunner::HasCurrentDefault()) {
    base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&DownloadRegistry::EnsureManagerObserver,
                                  weak_factory_.GetWeakPtr()));
  }
}

void DownloadRegistry::EnsureManagerObserver() {
  if (manager_ || !initialized_ || !profile_) {
    return;
  }
  manager_ = profile_->GetDownloadManager();
  if (manager_) {
    manager_->AddObserver(this);
  }
}

void DownloadRegistry::Shutdown() {
  weak_factory_.InvalidateWeakPtrs();
  if (resolver_token_ != 0) {
    UnregisterShuttleDownloadResolver(resolver_token_);
    resolver_token_ = 0;
  }
  if (manager_) {
    manager_->RemoveObserver(this);
    manager_ = nullptr;
  }
  for (auto& [id, entry] : entries_) {
    if (entry.item && entry.observing) {
      entry.item->RemoveObserver(this);
    }
    entry.item = nullptr;
    entry.observing = false;
  }
  entries_.clear();
  initialized_ = false;
}

bool DownloadRegistry::StartDownload(content::WebContents* contents,
                                     const GURL& url,
                                     std::string* error) {
  if (!contents || !url.is_valid() || !url.SchemeIsHTTPOrHTTPS()) {
    if (error) {
      *error = "Only http and https URLs can be downloaded.";
    }
    return false;
  }
  if (SessionManager::SessionOf(contents).empty()) {
    if (error) {
      *error = "The tab is not leased to an open session.";
    }
    return false;
  }
  EnsureManagerObserver();
  content::DownloadManager* manager =
      profile_ ? profile_->GetDownloadManager() : nullptr;
  if (!manager) {
    if (error) {
      *error = "The download manager is not available.";
    }
    return false;
  }
  std::unique_ptr<download::DownloadUrlParameters> params =
      content::DownloadRequestUtils::CreateDownloadForWebContentsMainFrame(
          contents, url, kShuttleDownloadTrafficAnnotation);
  if (!params) {
    if (error) {
      *error = "Could not create the download request.";
    }
    return false;
  }
  // No save dialog: the target is the owning agent's private out/ directory
  // (determined by DownloadTargetDeterminer through ResolveTarget()).
  params->set_prompt(false);
  manager->DownloadUrl(std::move(params));
  return true;
}

void DownloadRegistry::FillInfo(const download::DownloadItem* item,
                                DownloadInfo* info) const {
  info->url = item->GetURL().spec();
  info->state = StateOf(*item);
  info->received_bytes = item->GetReceivedBytes();
  info->total_bytes = item->GetTotalBytes();
  info->filename =
      base::UTF16ToUTF8(item->GetFileNameToReportUser().LossyDisplayName());
  const base::FilePath out_dir =
      profile_ ? MakeShuttleDownloadTarget(profile_->GetPath(), info->agent)
                     .output_dir
               : base::FilePath();
  base::FilePath target = item->GetTargetFilePath();
  if (target.empty()) {
    target = item->GetFullPath();
  }
  info->path = WorkspacePathUnderOut(target, out_dir);
}

void DownloadRegistry::Refresh(download::DownloadItem* item) {
  if (!item) {
    return;
  }
  auto it = entries_.find(item->GetGuid());
  if (it == entries_.end() || it->second.item != item) {
    return;
  }
  FillInfo(item, &it->second.info);
}

void DownloadRegistry::OnDownloadCreated(content::DownloadManager* manager,
                                         download::DownloadItem* item) {
  if (!item) {
    return;
  }
  // History-loaded downloads (and anything not starting in progress) are not
  // restored: after a restart, finished files remain visible through
  // list-files, and no download history comes back.
  if (item->GetState() != download::DownloadItem::IN_PROGRESS) {
    return;
  }
  if (!profile_ ||
      content::DownloadItemUtils::GetBrowserContext(item) != profile_) {
    return;
  }
  // The owner is captured right at creation: the tab/session may close later
  // while the download continues to completion.
  content::WebContents* contents =
      content::DownloadItemUtils::GetOriginalWebContents(item);
  if (!contents) {
    return;  // Unknown owner: never listed to anyone.
  }
  const std::string session_id = SessionManager::SessionOf(contents);
  if (session_id.empty() || !sessions_) {
    return;
  }
  const Session* session = sessions_->Get(session_id);
  if (!session || !IsValidWorkspaceAgentId(session->agent)) {
    return;
  }
  const std::string guid = item->GetGuid();
  if (guid.empty() || entries_.contains(guid)) {
    return;
  }
  Entry entry;
  entry.info.download_id = guid;
  entry.info.agent = session->agent;
  entry.info.session_id = session_id;
  entry.info.target_id = SessionManager::TargetIdOf(contents);
  entry.item = item;
  entry.observing = true;
  FillInfo(item, &entry.info);
  item->AddObserver(this);
  // Agent downloads are never opened automatically.
  if (item->GetOpenWhenComplete()) {
    item->SetOpenWhenComplete(false);
  }
  entries_.emplace(guid, std::move(entry));
}

void DownloadRegistry::ManagerGoingDown(content::DownloadManager* manager) {
  // The manager is shutting down and iterating its observer list: never call
  // back into it (no RemoveObserver). The items are still alive here; detach
  // from them so a late OnDownloadDestroyed cannot reach a dead registry.
  for (auto& [id, entry] : entries_) {
    if (entry.item && entry.observing) {
      entry.item->RemoveObserver(this);
    }
    entry.item = nullptr;
    entry.observing = false;
  }
  manager_ = nullptr;
}

void DownloadRegistry::OnDownloadUpdated(download::DownloadItem* item) {
  Refresh(item);
  if (!item || item->GetState() != download::DownloadItem::COMPLETE) {
    return;
  }
  auto it = entries_.find(item->GetGuid());
  if (it == entries_.end() || it->second.item != item ||
      it->second.permissions_applied) {
    return;
  }
  const base::FilePath target = item->GetTargetFilePath();
  if (target.empty()) {
    return;
  }
  it->second.permissions_applied = true;
  // Chromium creates completed downloads with umask-default mode (e.g. 0644).
  // Restrict the file itself to owner-only (0600) to match workspace files.
  base::ThreadPool::PostTask(
      FROM_HERE, {base::MayBlock(), base::TaskPriority::USER_VISIBLE},
      base::BindOnce(
          [](base::FilePath path) { base::SetPosixFilePermissions(path, 0600); },
          target));
}

void DownloadRegistry::OnDownloadRemoved(download::DownloadItem* item) {
  Refresh(item);
}

void DownloadRegistry::OnDownloadDestroyed(download::DownloadItem* item) {
  if (!item) {
    return;
  }
  auto it = entries_.find(item->GetGuid());
  if (it == entries_.end()) {
    return;
  }
  if (it->second.item != item) {
    return;
  }
  if (it->second.observing) {
    item->RemoveObserver(this);
    it->second.observing = false;
  }
  it->second.item = nullptr;
  // The last snapshot taken in OnDownloadUpdated/OnDownloadRemoved stays
  // available for get-download until shutdown.
}

std::vector<DownloadInfo> DownloadRegistry::ListForAgent(
    const std::string& agent,
    const std::optional<std::string>& target_id) const {
  std::vector<DownloadInfo> out;
  for (const auto& [id, entry] : entries_) {
    if (entry.info.agent != agent) {
      continue;
    }
    if (target_id && entry.info.target_id != *target_id) {
      continue;
    }
    DownloadInfo info = entry.info;
    if (entry.item) {
      FillInfo(entry.item, &info);
    }
    out.push_back(std::move(info));
  }
  std::sort(out.begin(), out.end(),
            [](const DownloadInfo& a, const DownloadInfo& b) {
              return a.download_id < b.download_id;
            });
  return out;
}

std::optional<DownloadInfo> DownloadRegistry::GetForAgent(
    const std::string& agent,
    const std::string& download_id) const {
  auto it = entries_.find(download_id);
  if (it == entries_.end() || it->second.info.agent != agent) {
    return std::nullopt;
  }
  DownloadInfo info = it->second.info;
  if (it->second.item) {
    FillInfo(it->second.item, &info);
  }
  return info;
}

std::optional<DownloadInfo> DownloadRegistry::CancelForAgent(
    const std::string& agent,
    const std::string& download_id,
    bool* cancelled) {
  if (cancelled) {
    *cancelled = false;
  }
  auto it = entries_.find(download_id);
  if (it == entries_.end() || it->second.info.agent != agent) {
    return std::nullopt;
  }
  Entry& entry = it->second;
  if (entry.item &&
      entry.item->GetState() == download::DownloadItem::IN_PROGRESS) {
    entry.item->Cancel(/*user_cancel=*/true);
    if (cancelled) {
      *cancelled = true;
    }
  }
  DownloadInfo info = entry.info;
  if (entry.item) {
    FillInfo(entry.item, &info);
  }
  return info;
}

void DownloadRegistry::OnSessionClosed(const std::string& session_id) {
  for (auto& [id, entry] : entries_) {
    if (entry.info.session_id != session_id) {
      continue;
    }
    if (entry.item &&
        entry.item->GetState() == download::DownloadItem::IN_PROGRESS) {
      entry.item->Cancel(/*user_cancel=*/true);
    }
    if (entry.item) {
      FillInfo(entry.item, &entry.info);
    }
  }
}

std::optional<ShuttleDownloadTarget> DownloadRegistry::ResolveTarget(
    const download::DownloadItem* item) const {
  if (!item || !profile_) {
    return std::nullopt;
  }
  if (content::DownloadItemUtils::GetBrowserContext(item) != profile_) {
    return std::nullopt;
  }
  // The owner captured at creation (OnDownloadCreated) wins: the tab may
  // already be closed when the target is determined, while the download must
  // still stay in its owner's out/ directory.
  auto it = entries_.find(item->GetGuid());
  if (it != entries_.end() && it->second.item == item) {
    if (!IsValidWorkspaceAgentId(it->second.info.agent)) {
      return std::nullopt;
    }
    return MakeShuttleDownloadTarget(profile_->GetPath(),
                                     it->second.info.agent);
  }
  content::WebContents* contents =
      content::DownloadItemUtils::GetOriginalWebContents(item);
  if (!contents || !sessions_) {
    return std::nullopt;
  }
  const std::string session_id = SessionManager::SessionOf(contents);
  if (session_id.empty()) {
    return std::nullopt;
  }
  const Session* session = sessions_->Get(session_id);
  if (!session || !IsValidWorkspaceAgentId(session->agent)) {
    return std::nullopt;
  }
  return MakeShuttleDownloadTarget(profile_->GetPath(), session->agent);
}

}  // namespace shuttle
