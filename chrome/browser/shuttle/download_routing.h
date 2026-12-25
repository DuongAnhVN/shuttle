// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_SHUTTLE_DOWNLOAD_ROUTING_H_
#define CHROME_BROWSER_SHUTTLE_DOWNLOAD_ROUTING_H_

#include <optional>
#include <string>

#include "base/files/file_path.h"
#include "base/functional/callback.h"
#include "chrome/browser/shuttle/file_workspace.h"

namespace download {
class DownloadItem;
}

namespace shuttle {

// Where an agent-owned download goes: <profile>/shuttle/files/<agent>/out.
struct ShuttleDownloadTarget {
  base::FilePath profile_path;
  std::string agent;
  base::FilePath output_dir;
};

// Resolves the Shuttle owner of a download, or nullopt for an ordinary user
// download (or an owner that is gone). Called on the UI thread while the
// download target is determined.
using ShuttleDownloadResolver = base::RepeatingCallback<
    std::optional<ShuttleDownloadTarget>(const download::DownloadItem*)>;

// Small base-only glue between the Shuttle service (which knows sessions and
// agents) and the Chromium download stack (which cannot depend on
// ShuttleService without a dependency cycle).
int RegisterShuttleDownloadResolver(ShuttleDownloadResolver resolver);
void UnregisterShuttleDownloadResolver(int token);

// The Shuttle target of `download` (the first registered resolver that claims
// it), or nullopt for user downloads.
std::optional<ShuttleDownloadTarget> GetShuttleDownloadTarget(
    const download::DownloadItem* download);

// Convenience constructor for resolvers.
ShuttleDownloadTarget MakeShuttleDownloadTarget(
    const base::FilePath& profile_path,
    const std::string& agent);

// True when `path` is a direct file below one of this profile's agent output
// directories (<profile>/shuttle/files/<agent>/out/<name>). Used to suppress
// automatic opening by user extension preferences.
bool IsShuttleOutputPath(const base::FilePath& profile_path,
                         const base::FilePath& path);

}  // namespace shuttle

#endif  // CHROME_BROWSER_SHUTTLE_DOWNLOAD_ROUTING_H_
