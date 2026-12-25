// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_SHUTTLE_DOWNLOAD_REGISTRY_H_
#define CHROME_BROWSER_SHUTTLE_DOWNLOAD_REGISTRY_H_

#include <stdint.h>

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "chrome/browser/shuttle/download_routing.h"
#include "components/download/public/common/download_item.h"
#include "content/public/browser/download_manager.h"

class GURL;
class Profile;

namespace content {
class WebContents;
}

namespace shuttle {

class SessionManager;

// One download an agent owns, as exposed by list-downloads / get-download /
// cancel-download. `download_id` is the DownloadItem GUID. Downloads whose
// owner cannot be resolved (including history loaded after a restart) are
// never listed.
struct DownloadInfo {
  std::string download_id;
  std::string agent;
  std::string session_id;
  std::string target_id;
  std::string url;
  // pending, in_progress, complete, interrupted, cancelled or blocked.
  std::string state;
  std::string filename;
  // Workspace-relative path ("out/<name>") once the target is inside the
  // agent's out/ directory, otherwise "".
  std::string path;
  int64_t received_bytes = 0;
  int64_t total_bytes = 0;
};

// One per ShuttleService (Profile): observes the profile's DownloadManager and
// DownloadItems, captures the owner (session, agent, tab) at creation time,
// answers agent-scoped queries, cancels a session's in-progress downloads on
// session close, and resolves the agent's out/ directory for the download
// target determiner hook (download_routing.h).
class DownloadRegistry : public content::DownloadManager::Observer,
                         public download::DownloadItem::Observer {
 public:
  DownloadRegistry(Profile* profile, SessionManager* sessions);
  DownloadRegistry(const DownloadRegistry&) = delete;
  DownloadRegistry& operator=(const DownloadRegistry&) = delete;
  ~DownloadRegistry() override;

  // Starts observing the profile's DownloadManager and registers the Shuttle
  // download target resolver. Idempotent.
  void Initialize();
  // Stops observing, unregisters the resolver and drops every tracked entry.
  // Idempotent; called before the manager/profile go away.
  void Shutdown();

  // download-url: creates a download associated with the main frame of
  // `contents` (so it uses the tab's cookies, proxy and storage partition).
  // Only http/https URLs are accepted upstream.
  bool StartDownload(content::WebContents* contents,
                     const GURL& url,
                     std::string* error);

  // Scoped queries: only entries owned by `agent` are visible.
  std::vector<DownloadInfo> ListForAgent(
      const std::string& agent,
      const std::optional<std::string>& target_id) const;
  std::optional<DownloadInfo> GetForAgent(
      const std::string& agent,
      const std::string& download_id) const;
  // Returns nullopt when `download_id` is unknown or belongs to another agent.
  // `cancelled` is true when a cancellation of an in-progress download was
  // requested.
  std::optional<DownloadInfo> CancelForAgent(const std::string& agent,
                                             const std::string& download_id,
                                             bool* cancelled);

  // Cancels the session's in-progress downloads (session close).
  void OnSessionClosed(const std::string& session_id);

  // Called by the download target determiner (through download_routing) on
  // the UI thread. Resolves the owner from the download itself, because the
  // target may be determined before OnDownloadCreated() runs.
  std::optional<ShuttleDownloadTarget> ResolveTarget(
      const download::DownloadItem* item) const;

  // content::DownloadManager::Observer:
  void OnDownloadCreated(content::DownloadManager* manager,
                         download::DownloadItem* item) override;
  void ManagerGoingDown(content::DownloadManager* manager) override;

  // download::DownloadItem::Observer:
  void OnDownloadUpdated(download::DownloadItem* item) override;
  void OnDownloadRemoved(download::DownloadItem* item) override;
  void OnDownloadDestroyed(download::DownloadItem* item) override;

 private:
  struct Entry {
    DownloadInfo info;
    raw_ptr<download::DownloadItem> item = nullptr;
    bool observing = false;
    bool permissions_applied = false;
  };

  void EnsureManagerObserver();
  void FillInfo(const download::DownloadItem* item, DownloadInfo* info) const;
  void Refresh(download::DownloadItem* item);

  raw_ptr<Profile> profile_;
  raw_ptr<SessionManager> sessions_;
  raw_ptr<content::DownloadManager> manager_ = nullptr;
  int resolver_token_ = 0;
  bool initialized_ = false;
  std::map<std::string, Entry> entries_;
  base::WeakPtrFactory<DownloadRegistry> weak_factory_{this};
};

}  // namespace shuttle

#endif  // CHROME_BROWSER_SHUTTLE_DOWNLOAD_REGISTRY_H_
