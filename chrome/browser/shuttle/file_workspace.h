// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_SHUTTLE_FILE_WORKSPACE_H_
#define CHROME_BROWSER_SHUTTLE_FILE_WORKSPACE_H_

#include <stdint.h>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/files/file_path.h"
#include "base/types/expected.h"

namespace shuttle {

// Per-file and per-agent limits of the agent file workspace (Plan 2/2, section
// 2). Named constants so the tests and the docs cannot drift from the code.
inline constexpr int64_t kMaxFileBytes = int64_t{2} * 1024 * 1024 * 1024;
inline constexpr int64_t kMaxAgentBytes = int64_t{10} * 1024 * 1024 * 1024;
inline constexpr size_t kMaxChunkBytes = 512 * 1024;
inline constexpr size_t kMaxUploadFiles = 64;
// Deepest relative path accepted below in/ or out/ and the most entries a
// recursive listing is allowed to visit.
inline constexpr size_t kMaxPathDepth = 16;
inline constexpr size_t kMaxListedEntries = 10000;
inline constexpr size_t kMaxPathBytes = 1024;
inline constexpr size_t kMaxNameBytes = 255;

// Version of the `fileTools` capability object (capabilitiesVersion stays 1).
inline constexpr int kFileToolsVersion = 1;

// Error codes of the fileTools contract (Plan 2/2, section 1).
enum class FileErrorCode {
  kInvalidPath,
  kFileNotFound,
  kFileTooLarge,
  kWorkspaceFull,
  kOriginMismatch,
  kNotMultiple,
  kUnknownDownload,
  kUnsupported,
};

// Wire name of `code`, e.g. "invalid_path".
std::string_view FileErrorCodeName(FileErrorCode code);

struct FileError {
  FileErrorCode code = FileErrorCode::kInvalidPath;
  std::string message;
};

template <typename T>
using FileResult = base::expected<T, FileError>;

struct FileEntry {
  // Relative to the agent workspace: "in/..." or "out/...".
  std::string path;
  int64_t size = 0;
};

struct PutResult {
  std::string path;
  // Bytes stored so far; the final size once `final` is true.
  int64_t size = 0;
  bool final = false;
};

struct ReadResult {
  std::string path;
  int64_t offset = 0;
  // Raw bytes read (base64 encoded by the MCP layer).
  std::string data;
  // Total size of the file.
  int64_t size = 0;
  bool eof = false;
};

struct StagedFile {
  // Original workspace-relative path ("in/...").
  std::string path;
  // File name shown to the page (the workspace basename).
  std::string basename;
  int64_t size = 0;
  // Absolute path of the private copy in the session's staging directory.
  std::string staging_path;
};

struct StageResult {
  std::vector<StagedFile> files;
  // <profile>/shuttle/staging/<session_id>.
  base::FilePath staging_dir;
};

// Pure helpers (unit tested).
bool IsValidWorkspaceAgentId(std::string_view agent);
bool IsValidSessionId(std::string_view session_id);

// Validates a relative workspace path ("in/..." or "out/..."):
//  - no absolute path, no "..", ".", empty segment, backslash, control
//    character, invalid UTF-8, overlong segment/path or reserved temp name;
//  - Unicode names are accepted;
//  - `require_in`: only the `in/` bucket is allowed (put-file, upload-file);
//  - `allow_bucket_only`: "in" / "out" alone is accepted (list-files).
bool ValidateWorkspacePath(std::string_view path,
                           bool require_in,
                           bool allow_bucket_only,
                           std::vector<std::string>* segments,
                           FileError* error);

// <profile>/shuttle/staging/<session_id>.
base::FilePath SessionStagingDir(const base::FilePath& profile_path,
                                 const std::string& session_id);

// Sanitizes a suggested download filename: no directory separators or control
// characters, bounded length, Unicode kept, never empty and never a reserved
// workspace temp name.
std::string SanitizeDownloadFilename(std::string_view suggested);

// The agent file workspace: <profile>/shuttle/files/<agent>/{in,out} (0700
// directories, 0600 files). Every operation blocks on disk I/O and must run
// off the UI thread (ShuttleService posts to ProfileRegistry's file runner).
class FileWorkspace {
 public:
  explicit FileWorkspace(base::FilePath profile_path);
  FileWorkspace(const FileWorkspace&) = delete;
  FileWorkspace& operator=(const FileWorkspace&) = delete;
  ~FileWorkspace();

  // put-file: writes one chunk into in/... A temp file next to the final entry
  // receives the chunks; the final chunk publishes it atomically without
  // overwriting an existing file (linkat(2) + unlink, never rename over).
  FileResult<PutResult> PutFile(const std::string& agent,
                                std::string_view path,
                                int64_t offset,
                                std::string_view data,
                                bool final);

  // read-file: reads at most `length` bytes (<= kMaxChunkBytes) from offset.
  FileResult<ReadResult> ReadFile(const std::string& agent,
                                  std::string_view path,
                                  int64_t offset,
                                  int64_t length);

  // list-files: lists regular files under in/ and out/, or under the given
  // directory/file path.
  FileResult<std::vector<FileEntry>> ListFiles(
      const std::string& agent,
      std::optional<std::string_view> path);

  // delete-file: deletes one regular file (never a link target or directory).
  FileResult<bool> DeleteFile(const std::string& agent,
                              std::string_view path);

  // upload-file: copies workspace files (all under in/) into a fresh private
  // directory below <profile>/shuttle/staging/<session_id>/ from the opened
  // source descriptors. Later edits to the workspace files do not change the
  // staged copy. The session's staging directory is removed on session close.
  FileResult<StageResult> StageForUpload(const std::string& session_id,
                                         const std::string& agent,
                                         const std::vector<std::string>& paths);

  // Creates <profile>/shuttle/files/<agent>/{in,out} (0700) if missing.
  FileResult<bool> EnsureWorkspace(const std::string& agent);

  // Creates <profile>/shuttle/files/<agent>/out (0700) if missing: the target
  // directory of agent downloads.
  bool EnsureOutputDir(const std::string& agent);

  // Deletes <profile>/shuttle/staging/<session_id> (session close).
  void DeleteSessionStaging(const std::string& session_id);

  const base::FilePath& profile_path() const { return profile_path_; }

 private:
  const base::FilePath profile_path_;
};

// Static blocking helpers equivalent to the methods above.
bool EnsureOutputDirectoryBlocking(const base::FilePath& profile_path,
                                   const std::string& agent);
void DeleteSessionStagingBlocking(const base::FilePath& profile_path,
                                  const std::string& session_id);
// Deletes <profile>/shuttle/files/<agent> (agent deletion cleanup, e.g. after a
// write raced with delete-agent).
void DeleteWorkspaceBlocking(const base::FilePath& profile_path,
                             const std::string& agent);

// get-capabilities `fileTools`: true when the components are compiled in.
// Upload additionally needs the agent-browser sidecar at runtime.
bool FileToolsUploadAvailable();
bool FileToolsDownloadAvailable();
bool FileToolsTransferAvailable();

}  // namespace shuttle

#endif  // CHROME_BROWSER_SHUTTLE_FILE_WORKSPACE_H_
