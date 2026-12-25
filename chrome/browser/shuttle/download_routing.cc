// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/shuttle/download_routing.h"

#include <map>
#include <utility>
#include <vector>

#include "base/no_destructor.h"
#include "base/synchronization/lock.h"

namespace shuttle {

namespace {

struct ResolverRegistry {
  base::Lock lock;
  int next_token = 0;
  std::map<int, ShuttleDownloadResolver> resolvers;
};

ResolverRegistry& GetRegistry() {
  static base::NoDestructor<ResolverRegistry> registry;
  return *registry;
}

}  // namespace

int RegisterShuttleDownloadResolver(ShuttleDownloadResolver resolver) {
  ResolverRegistry& registry = GetRegistry();
  base::AutoLock lock(registry.lock);
  const int token = ++registry.next_token;
  registry.resolvers.emplace(token, std::move(resolver));
  return token;
}

void UnregisterShuttleDownloadResolver(int token) {
  ResolverRegistry& registry = GetRegistry();
  base::AutoLock lock(registry.lock);
  registry.resolvers.erase(token);
}

std::optional<ShuttleDownloadTarget> GetShuttleDownloadTarget(
    const download::DownloadItem* download) {
  if (!download) {
    return std::nullopt;
  }
  std::vector<ShuttleDownloadResolver> resolvers;
  {
    ResolverRegistry& registry = GetRegistry();
    base::AutoLock lock(registry.lock);
    resolvers.reserve(registry.resolvers.size());
    for (const auto& [token, resolver] : registry.resolvers) {
      resolvers.push_back(resolver);
    }
  }
  for (const ShuttleDownloadResolver& resolver : resolvers) {
    if (std::optional<ShuttleDownloadTarget> target = resolver.Run(download)) {
      return target;
    }
  }
  return std::nullopt;
}

ShuttleDownloadTarget MakeShuttleDownloadTarget(
    const base::FilePath& profile_path,
    const std::string& agent) {
  return ShuttleDownloadTarget{
      profile_path, agent,
      profile_path.Append("shuttle").Append("files").Append(agent).Append(
          "out")};
}

bool IsShuttleOutputPath(const base::FilePath& profile_path,
                         const base::FilePath& path) {
  if (profile_path.empty() || path.empty() || !path.IsAbsolute()) {
    return false;
  }
  const base::FilePath out_dir = path.DirName();
  if (out_dir.BaseName().value() != FILE_PATH_LITERAL("out")) {
    return false;
  }
  const base::FilePath agent_dir = out_dir.DirName();
  if (agent_dir.BaseName().empty()) {
    return false;
  }
  return agent_dir.DirName() ==
         profile_path.Append("shuttle").Append("files");
}

}  // namespace shuttle
