// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/shuttle/file_workspace.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <utility>

#include "base/containers/span.h"
#include "base/files/scoped_file.h"
#include "base/posix/eintr_wrapper.h"
#include "base/rand_util.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"

namespace shuttle {

namespace {

FileError MakeError(FileErrorCode code, std::string message) {
  return FileError{code, std::move(message)};
}

void SetError(FileError* error, FileErrorCode code, std::string message) {
  if (error) {
    *error = MakeError(code, std::move(message));
  }
}

std::string HexLower(base::span<const uint8_t> bytes) {
  static constexpr std::string_view kHex = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (uint8_t byte : bytes) {
    out.push_back(kHex[byte >> 4]);
    out.push_back(kHex[byte & 0x0f]);
  }
  return out;
}

uint64_t HashPath(std::string_view path) {
  uint64_t hash = 1469598103934665603ULL;
  for (unsigned char c : path) {
    hash ^= c;
    hash *= 1099511628211ULL;
  }
  return hash;
}

// Deterministic name of the temp file that receives put-file chunks for
// `path`, in the final file's directory. Starts with the reserved prefix
// ".shuttle-put-" that ValidateWorkspacePath rejects from callers.
std::string PutTempName(std::string_view path) {
  const uint64_t hash = HashPath(path);
  std::string out = ".shuttle-put-";
  static constexpr char kHex[] = "0123456789abcdef";
  for (int shift = 60; shift >= 0; shift -= 4) {
    out.push_back(kHex[(hash >> shift) & 0x0f]);
  }
  out += ".tmp";
  return out;
}

bool IsReservedName(std::string_view name) {
  return base::StartsWith(name, ".shuttle-put-") ||
         base::StartsWith(name, ".shuttle-");
}

bool IsSafeIdChar(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '-' || c == '_';
}

bool IsGroupOrWorldWritable(mode_t mode) {
  return (mode & 0022) != 0;
}

bool IsPrivateMode(mode_t mode) {
  return (mode & 0077) == 0;
}

// Opens directory `name` in `parent_fd` (creating it 0700 if `create`) without
// following a link; it must be a directory owned by this user and end up 0700.
// The same hardened pattern as page_tools.cc OpenPrivateDir.
base::ScopedFD OpenPrivateDir(int parent_fd,
                              const std::string& name,
                              bool create,
                              int* err) {
  *err = 0;
  if (create) {
    if (mkdirat(parent_fd, name.c_str(), 0700) != 0 && errno != EEXIST) {
      *err = errno;
      return base::ScopedFD();
    }
  }
  base::ScopedFD fd(HANDLE_EINTR(openat(
      parent_fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)));
  if (!fd.is_valid()) {
    *err = errno;
    return base::ScopedFD();
  }
  struct stat st;
  if (fstat(fd.get(), &st) != 0 || !S_ISDIR(st.st_mode) ||
      st.st_uid != geteuid()) {
    *err = EACCES;
    return base::ScopedFD();
  }
  if ((st.st_mode & 07777) != 0700 && fchmod(fd.get(), 0700) != 0) {
    *err = errno ? errno : EACCES;
    return base::ScopedFD();
  }
  return fd;
}

// Opens an existing directory of this user without following links and without
// changing its mode (used for listing and deletion).
base::ScopedFD OpenOwnDir(int parent_fd, const std::string& name) {
  base::ScopedFD fd(HANDLE_EINTR(openat(
      parent_fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)));
  struct stat st;
  if (!fd.is_valid() || fstat(fd.get(), &st) != 0 || !S_ISDIR(st.st_mode) ||
      st.st_uid != geteuid()) {
    return base::ScopedFD();
  }
  return fd;
}

std::vector<std::string> ListDirNames(int dir_fd) {
  std::vector<std::string> names;
  int list_fd = HANDLE_EINTR(dup(dir_fd));
  DIR* dir = list_fd >= 0 ? fdopendir(list_fd) : nullptr;
  if (!dir) {
    if (list_fd >= 0) {
      close(list_fd);
    }
    return names;
  }
  while (struct dirent* entry = readdir(dir)) {
    std::string_view name(entry->d_name);
    if (name != "." && name != "..") {
      names.emplace_back(name);
    }
  }
  closedir(dir);
  std::sort(names.begin(), names.end());
  return names;
}

// Removes `name` in `parent_fd` and everything below it, relative to opened
// directories only: links are removed as links, never followed.
void DeleteTreeAt(int parent_fd, const std::string& name, int depth) {
  struct stat st;
  if (fstatat(parent_fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
    return;
  }
  if (!S_ISDIR(st.st_mode)) {
    unlinkat(parent_fd, name.c_str(), 0);
    return;
  }
  if (depth <= 0) {
    return;
  }
  base::ScopedFD dir_fd = OpenOwnDir(parent_fd, name);
  if (!dir_fd.is_valid()) {
    return;
  }
  for (const std::string& child : ListDirNames(dir_fd.get())) {
    DeleteTreeAt(dir_fd.get(), child, depth - 1);
  }
  unlinkat(parent_fd, name.c_str(), AT_REMOVEDIR);
}

struct AgentDirs {
  base::ScopedFD profile_fd;
  base::ScopedFD shuttle_fd;
  base::ScopedFD files_fd;
  base::ScopedFD agent_fd;
  base::ScopedFD bucket_fd;
};

// Opens <profile>/shuttle/files/<agent>[/<bucket>] without following links
// below the trusted profile directory. `bucket` may be empty.
bool OpenAgentDirs(const base::FilePath& profile_path,
                   const std::string& agent,
                   const std::string& bucket,
                   bool create,
                   AgentDirs* out,
                   int* fail_err) {
  *fail_err = 0;
  if (!IsValidWorkspaceAgentId(agent)) {
    *fail_err = EINVAL;
    return false;
  }
  out->profile_fd.reset(HANDLE_EINTR(
      open(profile_path.value().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)));
  if (!out->profile_fd.is_valid()) {
    *fail_err = errno;
    return false;
  }
  int err = 0;
  out->shuttle_fd =
      OpenPrivateDir(out->profile_fd.get(), "shuttle", create, &err);
  if (!out->shuttle_fd.is_valid()) {
    *fail_err = err;
    return false;
  }
  out->files_fd = OpenPrivateDir(out->shuttle_fd.get(), "files", create, &err);
  if (!out->files_fd.is_valid()) {
    *fail_err = err;
    return false;
  }
  out->agent_fd = OpenPrivateDir(out->files_fd.get(), agent, create, &err);
  if (!out->agent_fd.is_valid()) {
    *fail_err = err;
    return false;
  }
  if (!bucket.empty()) {
    out->bucket_fd =
        OpenPrivateDir(out->agent_fd.get(), bucket, create, &err);
    if (!out->bucket_fd.is_valid()) {
      *fail_err = err;
      return false;
    }
  }
  return true;
}

FileError OpenFailure(int err, std::string not_found,
                      std::string invalid) {
  if (err == ENOENT || err == ENOTDIR) {
    return MakeError(FileErrorCode::kFileNotFound, std::move(not_found));
  }
  return MakeError(FileErrorCode::kInvalidPath, std::move(invalid));
}

// Opens the directory that holds the final segment of `segments`. `segments`
// includes the bucket at index 0, and `bucket_fd` is already open on that
// bucket; every segment between the bucket and the file name is opened below
// it (created 0700 if `create`).
bool OpenParentDir(int bucket_fd,
                   const std::vector<std::string>& segments,
                   bool create,
                   base::ScopedFD* parent,
                   int* err) {
  *err = 0;
  if (segments.size() <= 2) {
    parent->reset(HANDLE_EINTR(dup(bucket_fd)));
    if (!parent->is_valid()) {
      *err = errno;
      return false;
    }
    return true;
  }
  base::ScopedFD cur = OpenPrivateDir(bucket_fd, segments[1], create, err);
  if (!cur.is_valid()) {
    return false;
  }
  for (size_t i = 2; i + 1 < segments.size(); ++i) {
    cur = OpenPrivateDir(cur.get(), segments[i], create, err);
    if (!cur.is_valid()) {
      return false;
    }
  }
  *parent = std::move(cur);
  return true;
}

// Opens one regular file of this user with a single link. Symlinks (O_NOFOLLOW)
// and hard links (st_nlink != 1) are refused. `require_private` refuses any
// group/other permission; otherwise group/other write is still refused.
// Callers hold a directory of mode 0700 around it.
FileResult<base::ScopedFD> OpenRegularFileAt(int parent_fd,
                                             const std::string& name,
                                             int flags,
                                             bool require_private) {
  base::ScopedFD fd(HANDLE_EINTR(openat(
      parent_fd, name.c_str(), flags | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)));
  if (!fd.is_valid()) {
    const int err = errno;
    if (err == ENOENT || err == ENOTDIR) {
      return base::unexpected(
          MakeError(FileErrorCode::kFileNotFound, "File not found"));
    }
    return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                      "Not a regular file (or a link)"));
  }
  struct stat st;
  if (fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode) ||
      st.st_uid != geteuid() || st.st_nlink != 1) {
    return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                      "Not a regular file (or linked)"));
  }
  if (require_private ? !IsPrivateMode(st.st_mode)
                      : IsGroupOrWorldWritable(st.st_mode)) {
    return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                      "File permissions are not private"));
  }
  if (st.st_size > kMaxFileBytes) {
    return base::unexpected(
        MakeError(FileErrorCode::kFileTooLarge, "File exceeds 2 GiB"));
  }
  return FileResult<base::ScopedFD>(std::move(fd));
}

void SumDirBytes(int dir_fd, int depth, int* visited, int64_t* total) {
  if (depth <= 0 || *total > kMaxAgentBytes) {
    return;
  }
  for (const std::string& name : ListDirNames(dir_fd)) {
    if (static_cast<size_t>(++*visited) > kMaxListedEntries ||
        *total > kMaxAgentBytes) {
      return;
    }
    struct stat st;
    if (fstatat(dir_fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
      continue;
    }
    if (S_ISREG(st.st_mode)) {
      if (st.st_uid == geteuid() && st.st_size > 0) {
        *total += st.st_size;
        if (*total > kMaxAgentBytes) {
          return;
        }
      }
    } else if (S_ISDIR(st.st_mode)) {
      base::ScopedFD sub = OpenOwnDir(dir_fd, name);
      if (sub.is_valid()) {
        SumDirBytes(sub.get(), depth - 1, visited, total);
      }
    }
  }
}

int64_t WorkspaceBytes(int agent_fd) {
  int64_t total = 0;
  int visited = 0;
  SumDirBytes(agent_fd, static_cast<int>(kMaxPathDepth), &visited, &total);
  return total;
}

bool WriteAll(int fd, std::string_view data) {
  base::span<const char> remaining = data;
  while (!remaining.empty()) {
    ssize_t n = HANDLE_EINTR(write(fd, remaining.data(), remaining.size()));
    if (n <= 0) {
      return false;
    }
    remaining = remaining.subspan(static_cast<size_t>(n));
  }
  return true;
}

// Copies `src_fd` to `dst_fd` (read/write descriptors); the copy is bounded by
// kMaxFileBytes and uses the already opened descriptors only.
FileResult<int64_t> CopyFileContents(int src_fd, int dst_fd) {
  constexpr size_t kBufferBytes = 64 * 1024;
  std::string buffer(kBufferBytes, '\0');
  int64_t total = 0;
  for (;;) {
    ssize_t n = HANDLE_EINTR(read(src_fd, buffer.data(), buffer.size()));
    if (n < 0) {
      return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                        "Could not read the workspace file"));
    }
    if (n == 0) {
      break;
    }
    if (total > kMaxFileBytes - n) {
      return base::unexpected(
          MakeError(FileErrorCode::kFileTooLarge, "File exceeds 2 GiB"));
    }
    if (!WriteAll(dst_fd, std::string_view(buffer.data(), n))) {
      const int err = errno;
      if (err == ENOSPC || err == EDQUOT) {
        return base::unexpected(MakeError(FileErrorCode::kWorkspaceFull,
                                          "Workspace storage is full"));
      }
      return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                        "Could not copy the file"));
    }
    total += n;
  }
  return total;
}

// Lists regular files below `dir_fd` recursively. Links and non-private
// entries are skipped; `prefix` is the workspace-relative path of `dir_fd`.
FileResult<bool> WalkDir(int dir_fd,
                         const std::string& prefix,
                         std::vector<FileEntry>* entries,
                         int depth,
                         int* visited) {
  if (depth <= 0) {
    return true;
  }
  for (const std::string& name : ListDirNames(dir_fd)) {
    if (IsReservedName(name)) {
      continue;
    }
    if (static_cast<size_t>(++*visited) > kMaxListedEntries) {
      return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                        "Too many files in the workspace"));
    }
    struct stat st;
    if (fstatat(dir_fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
      continue;
    }
    const std::string child = prefix + "/" + name;
    if (S_ISREG(st.st_mode)) {
      if (st.st_uid == geteuid() && st.st_nlink == 1 &&
          !IsGroupOrWorldWritable(st.st_mode) && st.st_size >= 0 &&
          st.st_size <= kMaxFileBytes) {
        entries->push_back(FileEntry{child, st.st_size});
      }
    } else if (S_ISDIR(st.st_mode)) {
      base::ScopedFD sub = OpenOwnDir(dir_fd, name);
      if (sub.is_valid()) {
        auto result = WalkDir(sub.get(), child, entries, depth - 1, visited);
        if (!result.has_value()) {
          return result;
        }
      }
    }
  }
  return true;
}

bool ValidSegment(std::string_view segment) {
  if (segment.empty() || segment.size() > kMaxNameBytes) {
    return false;
  }
  if (segment == "." || segment == ".." || IsReservedName(segment)) {
    return false;
  }
  return true;
}

}  // namespace

std::string_view FileErrorCodeName(FileErrorCode code) {
  switch (code) {
    case FileErrorCode::kInvalidPath:
      return "invalid_path";
    case FileErrorCode::kFileNotFound:
      return "file_not_found";
    case FileErrorCode::kFileTooLarge:
      return "file_too_large";
    case FileErrorCode::kWorkspaceFull:
      return "workspace_full";
    case FileErrorCode::kOriginMismatch:
      return "origin_mismatch";
    case FileErrorCode::kNotMultiple:
      return "not_multiple";
    case FileErrorCode::kUnknownDownload:
      return "unknown_download";
    case FileErrorCode::kUnsupported:
      return "unsupported";
  }
  return "invalid_path";
}

bool IsValidWorkspaceAgentId(std::string_view agent) {
  if (agent.empty() || agent.size() > 128) {
    return false;
  }
  for (unsigned char c : agent) {
    if (!IsSafeIdChar(c)) {
      return false;
    }
  }
  return true;
}

bool IsValidSessionId(std::string_view session_id) {
  if (session_id.empty() || session_id.size() > 128) {
    return false;
  }
  for (unsigned char c : session_id) {
    if (!IsSafeIdChar(c)) {
      return false;
    }
  }
  return true;
}

bool ValidateWorkspacePath(std::string_view path,
                           bool require_in,
                           bool allow_bucket_only,
                           std::vector<std::string>* segments,
                           FileError* error) {
  if (segments) {
    segments->clear();
  }
  if (path.empty()) {
    SetError(error, FileErrorCode::kInvalidPath, "Path is required");
    return false;
  }
  if (path.size() > kMaxPathBytes) {
    SetError(error, FileErrorCode::kInvalidPath, "Path is too long");
    return false;
  }
  if (path.front() == '/' || path.find('\\') != std::string_view::npos) {
    SetError(error, FileErrorCode::kInvalidPath, "Path must be relative");
    return false;
  }
  for (unsigned char c : path) {
    if (c < 0x20 || c == 0x7f) {
      SetError(error, FileErrorCode::kInvalidPath,
               "Path contains control characters");
      return false;
    }
  }
  if (!base::IsStringUTF8(path)) {
    SetError(error, FileErrorCode::kInvalidPath, "Path is not valid UTF-8");
    return false;
  }

  std::vector<std::string> parts;
  size_t start = 0;
  while (start <= path.size()) {
    const size_t slash = path.find('/', start);
    const size_t end =
        slash == std::string_view::npos ? path.size() : slash;
    std::string_view part = path.substr(start, end - start);
    if (!ValidSegment(part)) {
      SetError(error, FileErrorCode::kInvalidPath,
               part.empty() ? "Path has an empty segment"
                            : "Path has an invalid segment");
      return false;
    }
    if (parts.size() >= kMaxPathDepth) {
      SetError(error, FileErrorCode::kInvalidPath, "Path is too deep");
      return false;
    }
    parts.emplace_back(part);
    if (slash == std::string_view::npos) {
      break;
    }
    start = slash + 1;
  }

  if (parts[0] != "in" && parts[0] != "out") {
    SetError(error, FileErrorCode::kInvalidPath,
             "Path must start with in/ or out/");
    return false;
  }
  if (require_in && parts[0] != "in") {
    SetError(error, FileErrorCode::kInvalidPath, "Path must be under in/");
    return false;
  }
  if (!allow_bucket_only && parts.size() < 2) {
    SetError(error, FileErrorCode::kInvalidPath, "Path must name a file");
    return false;
  }
  if (segments) {
    *segments = std::move(parts);
  }
  return true;
}

base::FilePath SessionStagingDir(const base::FilePath& profile_path,
                                 const std::string& session_id) {
  return profile_path.Append("shuttle")
      .Append("staging")
      .Append(session_id);
}

std::string SanitizeDownloadFilename(std::string_view suggested) {
  const size_t sep = suggested.find_last_of("/\\");
  std::string_view base = sep == std::string_view::npos
                              ? suggested
                              : suggested.substr(sep + 1);
  if (!base::IsStringUTF8(base)) {
    return "download";
  }
  std::string clean;
  clean.reserve(base.size());
  for (unsigned char c : base) {
    if (c < 0x20 || c == 0x7f || c == '/' || c == '\\') {
      continue;
    }
    clean.push_back(static_cast<char>(c));
  }
  const size_t first_keep = clean.find_first_not_of(". ");
  if (first_keep == std::string::npos) {
    return "download";
  }
  clean.erase(0, first_keep);
  // Collapse any remaining ".." runs inside the filename (Chromium itself
  // turns "../escape.txt" into "_.._escape.txt" before calling here).
  for (size_t pos = clean.find(".."); pos != std::string::npos;
       pos = clean.find("..", pos)) {
    clean.replace(pos, 2, "_");
  }
  while (!clean.empty() && (clean.back() == '.' || clean.back() == ' ')) {
    clean.pop_back();
  }
  if (clean.empty() || !base::IsStringUTF8(clean)) {
    return "download";
  }
  // Bound the name in bytes without splitting a UTF-8 sequence.
  constexpr size_t kMaxSanitizedBytes = 200;
  if (clean.size() > kMaxSanitizedBytes) {
    size_t cut = kMaxSanitizedBytes;
    while (cut > 0 && (static_cast<unsigned char>(clean[cut]) & 0xC0) == 0x80) {
      --cut;
    }
    clean.resize(cut);
  }
  if (clean.empty() || IsReservedName(clean)) {
    return "download";
  }
  return clean;
}

FileWorkspace::FileWorkspace(base::FilePath profile_path)
    : profile_path_(std::move(profile_path)) {}

FileWorkspace::~FileWorkspace() = default;

FileResult<PutResult> FileWorkspace::PutFile(const std::string& agent,
                                             std::string_view path,
                                             int64_t offset,
                                             std::string_view data,
                                             bool final) {
  std::vector<std::string> segments;
  FileError error;
  if (!ValidateWorkspacePath(path, /*require_in=*/true,
                             /*allow_bucket_only=*/false, &segments,
                             &error)) {
    return base::unexpected(std::move(error));
  }
  if (offset < 0) {
    return base::unexpected(
        MakeError(FileErrorCode::kInvalidPath, "Offset must be >= 0"));
  }
  if (data.size() > kMaxChunkBytes) {
    return base::unexpected(
        MakeError(FileErrorCode::kFileTooLarge, "Chunk exceeds 512 KiB"));
  }
  if (offset > kMaxFileBytes ||
      static_cast<uint64_t>(data.size()) >
          static_cast<uint64_t>(kMaxFileBytes - offset)) {
    return base::unexpected(
        MakeError(FileErrorCode::kFileTooLarge, "File exceeds 2 GiB"));
  }
  const int64_t new_size = offset + static_cast<int64_t>(data.size());

  AgentDirs dirs;
  int err = 0;
  if (!OpenAgentDirs(profile_path_, agent, segments[0], /*create=*/true, &dirs,
                     &err)) {
    return base::unexpected(
        MakeError(FileErrorCode::kInvalidPath, "Could not open the workspace"));
  }
  const std::string& file_name = segments.back();
  base::ScopedFD parent;
  if (!OpenParentDir(dirs.bucket_fd.get(), segments, /*create=*/true, &parent,
                     &err)) {
    return base::unexpected(
        MakeError(FileErrorCode::kInvalidPath, "Could not open the workspace"));
  }

  struct stat existing;
  if (fstatat(parent.get(), file_name.c_str(), &existing,
              AT_SYMLINK_NOFOLLOW) == 0) {
    return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                      "A file already exists at this path"));
  }
  if (errno != ENOENT) {
    return base::unexpected(
        MakeError(FileErrorCode::kInvalidPath, "Could not inspect the path"));
  }

  const std::string temp_name = PutTempName(path);
  base::ScopedFD temp;
  if (offset == 0) {
    unlinkat(parent.get(), temp_name.c_str(), 0);
    temp.reset(HANDLE_EINTR(openat(
        parent.get(), temp_name.c_str(),
        O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600)));
  } else {
    temp.reset(HANDLE_EINTR(openat(
        parent.get(), temp_name.c_str(),
        O_RDWR | O_NOFOLLOW | O_CLOEXEC)));
  }
  if (!temp.is_valid()) {
    return base::unexpected(MakeError(
        FileErrorCode::kInvalidPath,
        offset == 0 ? "Could not create the partial file"
                    : "No partial file to continue; start at offset 0"));
  }
  struct stat st;
  if (fstat(temp.get(), &st) != 0 || !S_ISREG(st.st_mode) ||
      st.st_uid != geteuid() || st.st_nlink != 1) {
    unlinkat(parent.get(), temp_name.c_str(), 0);
    return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                      "Partial file is not a regular file"));
  }
  if (offset == 0) {
    if (fchmod(temp.get(), 0600) != 0) {
      unlinkat(parent.get(), temp_name.c_str(), 0);
      return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                        "Could not secure the partial file"));
    }
  } else {
    if (!IsPrivateMode(st.st_mode) || fchmod(temp.get(), 0600) != 0) {
      unlinkat(parent.get(), temp_name.c_str(), 0);
      return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                        "Partial file permissions are unsafe"));
    }
    if (st.st_size != offset) {
      unlinkat(parent.get(), temp_name.c_str(), 0);
      return base::unexpected(MakeError(
          FileErrorCode::kInvalidPath,
          "Offset does not match the size of the partial file"));
    }
    if (lseek(temp.get(), offset, SEEK_SET) < 0) {
      unlinkat(parent.get(), temp_name.c_str(), 0);
      return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                        "Could not seek the partial file"));
    }
  }

  const int64_t workspace_bytes = WorkspaceBytes(dirs.agent_fd.get());
  if (workspace_bytes > kMaxAgentBytes ||
      static_cast<uint64_t>(data.size()) >
          static_cast<uint64_t>(kMaxAgentBytes - workspace_bytes)) {
    unlinkat(parent.get(), temp_name.c_str(), 0);
    return base::unexpected(
        MakeError(FileErrorCode::kWorkspaceFull, "Agent workspace exceeds 10 GiB"));
  }

  if (!WriteAll(temp.get(), data)) {
    const int write_err = errno;
    unlinkat(parent.get(), temp_name.c_str(), 0);
    if (write_err == ENOSPC || write_err == EDQUOT) {
      return base::unexpected(
          MakeError(FileErrorCode::kWorkspaceFull, "Workspace storage is full"));
    }
    return base::unexpected(
        MakeError(FileErrorCode::kInvalidPath, "Could not write the file"));
  }
  if (fstat(temp.get(), &st) != 0 || !S_ISREG(st.st_mode) ||
      st.st_uid != geteuid() || st.st_nlink != 1 || st.st_size != new_size) {
    unlinkat(parent.get(), temp_name.c_str(), 0);
    return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                      "Could not verify the partial file"));
  }

  if (!final) {
    return FileResult<PutResult>(PutResult{std::string(path), new_size, false});
  }

  if (HANDLE_EINTR(fsync(temp.get())) != 0) {
    unlinkat(parent.get(), temp_name.c_str(), 0);
    return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                      "Could not flush the file"));
  }
  temp.reset();
  // linkat(2) publishes the final name atomically and never replaces an
  // existing entry (EEXIST); renameat(2) would overwrite.
  if (linkat(parent.get(), temp_name.c_str(), parent.get(), file_name.c_str(),
             0) != 0) {
    const int link_err = errno;
    unlinkat(parent.get(), temp_name.c_str(), 0);
    if (link_err == EEXIST) {
      return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                        "A file already exists at this path"));
    }
    return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                      "Could not store the file"));
  }
  unlinkat(parent.get(), temp_name.c_str(), 0);
  // Best effort durability of the directory entry.
  HANDLE_EINTR(fsync(parent.get()));
  return FileResult<PutResult>(PutResult{std::string(path), new_size, true});
}

FileResult<ReadResult> FileWorkspace::ReadFile(const std::string& agent,
                                               std::string_view path,
                                               int64_t offset,
                                               int64_t length) {
  std::vector<std::string> segments;
  FileError error;
  if (!ValidateWorkspacePath(path, /*require_in=*/false,
                             /*allow_bucket_only=*/false, &segments,
                             &error)) {
    return base::unexpected(std::move(error));
  }
  if (offset < 0 || length < 0) {
    return base::unexpected(
        MakeError(FileErrorCode::kInvalidPath, "Bad offset or length"));
  }
  if (length > static_cast<int64_t>(kMaxChunkBytes)) {
    return base::unexpected(
        MakeError(FileErrorCode::kFileTooLarge, "length exceeds 512 KiB"));
  }

  AgentDirs dirs;
  int err = 0;
  if (!OpenAgentDirs(profile_path_, agent, segments[0], /*create=*/false, &dirs,
                     &err)) {
    return base::unexpected(OpenFailure(
        err, "File not found", "Workspace is not accessible"));
  }
  base::ScopedFD parent;
  if (!OpenParentDir(dirs.bucket_fd.get(), segments, /*create=*/false, &parent,
                     &err)) {
    return base::unexpected(OpenFailure(
        err, "File not found", "Workspace path is not accessible"));
  }
  FileResult<base::ScopedFD> file =
      OpenRegularFileAt(parent.get(), segments.back(), O_RDONLY,
                        /*require_private=*/false);
  if (!file.has_value()) {
    return base::unexpected(std::move(file.error()));
  }
  struct stat st;
  if (fstat(file->get(), &st) != 0 || !S_ISREG(st.st_mode) ||
      st.st_size < 0 || st.st_size > kMaxFileBytes) {
    return base::unexpected(
        MakeError(FileErrorCode::kInvalidPath, "Not a regular file"));
  }
  const int64_t size = st.st_size;
  int64_t want = 0;
  if (offset < size) {
    want = std::min(length, size - offset);
  }
  std::string data(static_cast<size_t>(want), '\0');
  int64_t got = 0;
  while (got < want) {
    base::span<char> buf = base::span(data).subspan(static_cast<size_t>(got));
    ssize_t n = HANDLE_EINTR(
        pread(file->get(), buf.data(), buf.size(),
              static_cast<off_t>(offset + got)));
    if (n < 0) {
      return base::unexpected(
          MakeError(FileErrorCode::kInvalidPath, "Could not read the file"));
    }
    if (n == 0) {
      break;
    }
    got += n;
  }
  data.resize(static_cast<size_t>(got));
  return FileResult<ReadResult>(ReadResult{
      std::string(path), offset, std::move(data), size, offset + got >= size});
}

FileResult<std::vector<FileEntry>> FileWorkspace::ListFiles(
    const std::string& agent,
    std::optional<std::string_view> path) {
  std::vector<FileEntry> entries;
  int visited = 0;
  if (!path || path->empty()) {
    AgentDirs dirs;
    int err = 0;
    if (!OpenAgentDirs(profile_path_, agent, std::string(),
                       /*create=*/false, &dirs, &err)) {
      if (err == ENOENT || err == ENOTDIR) {
        return FileResult<std::vector<FileEntry>>(std::move(entries));
      }
      return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                        "Workspace is not accessible"));
    }
    for (const char* bucket : {"in", "out"}) {
      int bucket_err = 0;
      base::ScopedFD bucket_fd = OpenPrivateDir(
          dirs.agent_fd.get(), bucket, /*create=*/false, &bucket_err);
      if (!bucket_fd.is_valid()) {
        if (bucket_err == ENOENT || bucket_err == ENOTDIR) {
          continue;
        }
        return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                          "Workspace is not accessible"));
      }
      auto listed = WalkDir(bucket_fd.get(), bucket, &entries,
                            static_cast<int>(kMaxPathDepth), &visited);
      if (!listed.has_value()) {
        return base::unexpected(std::move(listed.error()));
      }
    }
    std::sort(entries.begin(), entries.end(),
              [](const FileEntry& a, const FileEntry& b) {
                return a.path < b.path;
              });
    return FileResult<std::vector<FileEntry>>(std::move(entries));
  }

  std::vector<std::string> segments;
  FileError error;
  if (!ValidateWorkspacePath(*path, /*require_in=*/false,
                             /*allow_bucket_only=*/true, &segments, &error)) {
    return base::unexpected(std::move(error));
  }
  AgentDirs dirs;
  int err = 0;
  if (!OpenAgentDirs(profile_path_, agent, segments[0], /*create=*/false, &dirs,
                     &err)) {
    if (segments.size() == 1 && (err == ENOENT || err == ENOTDIR)) {
      return FileResult<std::vector<FileEntry>>(std::move(entries));
    }
    return base::unexpected(OpenFailure(
        err, "Path not found", "Workspace is not accessible"));
  }
  if (segments.size() == 1) {
    auto listed = WalkDir(dirs.bucket_fd.get(), segments[0], &entries,
                          static_cast<int>(kMaxPathDepth), &visited);
    if (!listed.has_value()) {
      return base::unexpected(std::move(listed.error()));
    }
    std::sort(entries.begin(), entries.end(),
              [](const FileEntry& a, const FileEntry& b) {
                return a.path < b.path;
              });
    return FileResult<std::vector<FileEntry>>(std::move(entries));
  }

  // Walk the intermediate directories, then inspect the last segment: it can
  // be a directory (list its contents) or a regular file (list it).
  base::ScopedFD cur;
  if (!OpenParentDir(dirs.bucket_fd.get(), segments, /*create=*/false, &cur,
                     &err)) {
    return base::unexpected(
        OpenFailure(err, "Path not found", "Workspace path is not accessible"));
  }
  const std::string& last = segments.back();
  struct stat st;
  if (fstatat(cur.get(), last.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
    const int lstat_err = errno;
    if (lstat_err == ENOENT || lstat_err == ENOTDIR) {
      return base::unexpected(
          MakeError(FileErrorCode::kFileNotFound, "Path not found"));
    }
    return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                      "Could not inspect the path"));
  }
  const std::string rel = std::string(*path);
  if (S_ISREG(st.st_mode)) {
    if (st.st_uid != geteuid() || st.st_nlink != 1 ||
        IsGroupOrWorldWritable(st.st_mode) || st.st_size < 0 ||
        st.st_size > kMaxFileBytes) {
      return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                        "Not a private regular file"));
    }
    entries.push_back(FileEntry{rel, st.st_size});
    return FileResult<std::vector<FileEntry>>(std::move(entries));
  }
  if (S_ISDIR(st.st_mode)) {
    base::ScopedFD sub = OpenOwnDir(cur.get(), last);
    if (!sub.is_valid()) {
      return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                        "Directory is not accessible"));
    }
    auto listed = WalkDir(sub.get(), rel, &entries,
                          static_cast<int>(kMaxPathDepth), &visited);
    if (!listed.has_value()) {
      return base::unexpected(std::move(listed.error()));
    }
    std::sort(entries.begin(), entries.end(),
              [](const FileEntry& a, const FileEntry& b) {
                return a.path < b.path;
              });
    return FileResult<std::vector<FileEntry>>(std::move(entries));
  }
  return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                    "Not a regular file or directory"));
}

FileResult<bool> FileWorkspace::DeleteFile(const std::string& agent,
                                           std::string_view path) {
  std::vector<std::string> segments;
  FileError error;
  if (!ValidateWorkspacePath(path, /*require_in=*/false,
                             /*allow_bucket_only=*/false, &segments, &error)) {
    return base::unexpected(std::move(error));
  }
  AgentDirs dirs;
  int err = 0;
  if (!OpenAgentDirs(profile_path_, agent, segments[0], /*create=*/false, &dirs,
                     &err)) {
    return base::unexpected(OpenFailure(
        err, "File not found", "Workspace is not accessible"));
  }
  base::ScopedFD parent;
  if (!OpenParentDir(dirs.bucket_fd.get(), segments, /*create=*/false, &parent,
                     &err)) {
    return base::unexpected(OpenFailure(
        err, "File not found", "Workspace path is not accessible"));
  }
  struct stat st;
  if (fstatat(parent.get(), segments.back().c_str(), &st,
              AT_SYMLINK_NOFOLLOW) != 0) {
    const int lstat_err = errno;
    if (lstat_err == ENOENT || lstat_err == ENOTDIR) {
      return base::unexpected(
          MakeError(FileErrorCode::kFileNotFound, "File not found"));
    }
    return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                      "Could not inspect the file"));
  }
  if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 ||
      IsGroupOrWorldWritable(st.st_mode)) {
    return base::unexpected(MakeError(
        FileErrorCode::kInvalidPath, "Not a private regular file"));
  }
  if (unlinkat(parent.get(), segments.back().c_str(), 0) != 0) {
    if (errno == ENOENT) {
      return base::unexpected(
          MakeError(FileErrorCode::kFileNotFound, "File not found"));
    }
    return base::unexpected(
        MakeError(FileErrorCode::kInvalidPath, "Could not delete the file"));
  }
  return FileResult<bool>(true);
}

FileResult<StageResult> FileWorkspace::StageForUpload(
    const std::string& session_id,
    const std::string& agent,
    const std::vector<std::string>& paths) {
  if (!IsValidSessionId(session_id)) {
    return base::unexpected(
        MakeError(FileErrorCode::kInvalidPath, "Invalid session id"));
  }
  if (!IsValidWorkspaceAgentId(agent)) {
    return base::unexpected(
        MakeError(FileErrorCode::kInvalidPath, "Invalid agent id"));
  }
  if (paths.empty()) {
    return base::unexpected(
        MakeError(FileErrorCode::kInvalidPath, "No files to upload"));
  }
  if (paths.size() > kMaxUploadFiles) {
    return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                      "Too many files (at most 64 per upload)"));
  }
  for (const std::string& path : paths) {
    FileError error;
    if (!ValidateWorkspacePath(path, /*require_in=*/true,
                               /*allow_bucket_only=*/false, nullptr, &error)) {
      return base::unexpected(std::move(error));
    }
  }

  // Staging directories: <profile>/shuttle/staging/<session_id>/<call>.
  base::ScopedFD profile_fd(HANDLE_EINTR(open(
      profile_path_.value().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)));
  int err = 0;
  base::ScopedFD shuttle_fd;
  base::ScopedFD staging_fd;
  base::ScopedFD session_fd;
  if (profile_fd.is_valid()) {
    shuttle_fd = OpenPrivateDir(profile_fd.get(), "shuttle", true, &err);
  }
  if (shuttle_fd.is_valid()) {
    staging_fd = OpenPrivateDir(shuttle_fd.get(), "staging", true, &err);
  }
  if (staging_fd.is_valid()) {
    session_fd = OpenPrivateDir(staging_fd.get(), session_id, true, &err);
  }
  if (!session_fd.is_valid()) {
    return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                      "Could not prepare the staging directory"));
  }

  const std::vector<uint8_t> random = base::RandBytesAsVector(16);
  const std::string call_name = HexLower(random);
  base::ScopedFD call_fd = OpenPrivateDir(session_fd.get(), call_name,
                                          /*create=*/true, &err);
  if (!call_fd.is_valid()) {
    return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                      "Could not prepare the staging directory"));
  }

  StageResult result;
  result.staging_dir = SessionStagingDir(profile_path_, session_id);
  for (size_t i = 0; i < paths.size(); ++i) {
    std::vector<std::string> segments;
    FileError error;
    if (!ValidateWorkspacePath(paths[i], /*require_in=*/true,
                               /*allow_bucket_only=*/false, &segments,
                               &error)) {
      DeleteTreeAt(session_fd.get(), call_name, 16);
      return base::unexpected(std::move(error));
    }
    AgentDirs dirs;
    int open_err = 0;
    if (!OpenAgentDirs(profile_path_, agent, segments[0],
                       /*create=*/false, &dirs, &open_err)) {
      DeleteTreeAt(session_fd.get(), call_name, 16);
      return base::unexpected(OpenFailure(
          open_err, "File not found", "Workspace is not accessible"));
    }
    base::ScopedFD parent;
    if (!OpenParentDir(dirs.bucket_fd.get(), segments, /*create=*/false,
                       &parent, &open_err)) {
      DeleteTreeAt(session_fd.get(), call_name, 16);
      return base::unexpected(OpenFailure(
          open_err, "File not found", "Workspace path is not accessible"));
    }
    FileResult<base::ScopedFD> source =
        OpenRegularFileAt(parent.get(), segments.back(), O_RDONLY,
                          /*require_private=*/true);
    if (!source.has_value()) {
      DeleteTreeAt(session_fd.get(), call_name, 16);
      return base::unexpected(std::move(source.error()));
    }

    const std::string sub = base::StringPrintf("%zu", i);
    base::ScopedFD sub_fd =
        OpenPrivateDir(call_fd.get(), sub, /*create=*/true, &open_err);
    if (!sub_fd.is_valid()) {
      DeleteTreeAt(session_fd.get(), call_name, 16);
      return base::unexpected(MakeError(
          FileErrorCode::kInvalidPath, "Could not prepare the staged file"));
    }
    base::ScopedFD dest(HANDLE_EINTR(openat(
        sub_fd.get(), segments.back().c_str(),
        O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600)));
    if (!dest.is_valid()) {
      DeleteTreeAt(session_fd.get(), call_name, 16);
      return base::unexpected(MakeError(
          FileErrorCode::kInvalidPath, "Could not create the staged file"));
    }
    struct stat dst_st;
    if (fchmod(dest.get(), 0600) != 0 || fstat(dest.get(), &dst_st) != 0 ||
        !S_ISREG(dst_st.st_mode) || dst_st.st_uid != geteuid() ||
        dst_st.st_nlink != 1) {
      DeleteTreeAt(session_fd.get(), call_name, 16);
      return base::unexpected(MakeError(
          FileErrorCode::kInvalidPath, "Could not secure the staged file"));
    }
    FileResult<int64_t> copied =
        CopyFileContents(source->get(), dest.get());
    if (!copied.has_value()) {
      DeleteTreeAt(session_fd.get(), call_name, 16);
      return base::unexpected(std::move(copied.error()));
    }
    if (HANDLE_EINTR(fsync(dest.get())) != 0 ||
        fstat(dest.get(), &dst_st) != 0 || !S_ISREG(dst_st.st_mode) ||
        dst_st.st_uid != geteuid() || dst_st.st_nlink != 1 ||
        dst_st.st_size != *copied) {
      DeleteTreeAt(session_fd.get(), call_name, 16);
      return base::unexpected(MakeError(
          FileErrorCode::kInvalidPath, "Could not verify the staged file"));
    }
    StagedFile staged;
    staged.path = paths[i];
    staged.basename = segments.back();
    staged.size = *copied;
    staged.staging_path = result.staging_dir.value() + "/" + call_name + "/" +
                          sub + "/" + segments.back();
    result.files.push_back(std::move(staged));
  }
  return FileResult<StageResult>(std::move(result));
}

FileResult<bool> FileWorkspace::EnsureWorkspace(const std::string& agent) {
  AgentDirs dirs;
  int err = 0;
  if (!OpenAgentDirs(profile_path_, agent, std::string(), /*create=*/true,
                     &dirs, &err)) {
    return base::unexpected(
        MakeError(FileErrorCode::kInvalidPath, "Could not create the workspace"));
  }
  for (const char* bucket : {"in", "out"}) {
    if (!OpenPrivateDir(dirs.agent_fd.get(), bucket, /*create=*/true, &err)
             .is_valid()) {
      return base::unexpected(MakeError(FileErrorCode::kInvalidPath,
                                        "Could not create the workspace"));
    }
  }
  return FileResult<bool>(true);
}

bool FileWorkspace::EnsureOutputDir(const std::string& agent) {
  return EnsureOutputDirectoryBlocking(profile_path_, agent);
}

void FileWorkspace::DeleteSessionStaging(const std::string& session_id) {
  DeleteSessionStagingBlocking(profile_path_, session_id);
}

bool EnsureOutputDirectoryBlocking(const base::FilePath& profile_path,
                                   const std::string& agent) {
  AgentDirs dirs;
  int err = 0;
  if (!OpenAgentDirs(profile_path, agent, std::string(), /*create=*/true,
                     &dirs, &err)) {
    return false;
  }
  return OpenPrivateDir(dirs.agent_fd.get(), "out", /*create=*/true, &err)
      .is_valid();
}

void DeleteSessionStagingBlocking(const base::FilePath& profile_path,
                                  const std::string& session_id) {
  if (!IsValidSessionId(session_id)) {
    return;
  }
  base::ScopedFD profile_fd(HANDLE_EINTR(open(
      profile_path.value().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)));
  if (!profile_fd.is_valid()) {
    return;
  }
  int err = 0;
  base::ScopedFD shuttle_fd =
      OpenPrivateDir(profile_fd.get(), "shuttle", /*create=*/false, &err);
  if (!shuttle_fd.is_valid()) {
    return;
  }
  base::ScopedFD staging_fd =
      OpenPrivateDir(shuttle_fd.get(), "staging", /*create=*/false, &err);
  if (!staging_fd.is_valid()) {
    return;
  }
  DeleteTreeAt(staging_fd.get(), session_id, 16);
}

void DeleteWorkspaceBlocking(const base::FilePath& profile_path,
                             const std::string& agent) {
  if (!IsValidWorkspaceAgentId(agent)) {
    return;
  }
  base::ScopedFD profile_fd(HANDLE_EINTR(open(
      profile_path.value().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)));
  if (!profile_fd.is_valid()) {
    return;
  }
  int err = 0;
  base::ScopedFD shuttle_fd =
      OpenPrivateDir(profile_fd.get(), "shuttle", /*create=*/false, &err);
  if (!shuttle_fd.is_valid()) {
    return;
  }
  base::ScopedFD files_fd =
      OpenPrivateDir(shuttle_fd.get(), "files", /*create=*/false, &err);
  if (!files_fd.is_valid()) {
    return;
  }
  DeleteTreeAt(files_fd.get(), agent, static_cast<int>(kMaxPathDepth) + 8);
}

// static
bool FileToolsUploadAvailable() {
  return true;
}

// static
bool FileToolsDownloadAvailable() {
  return true;
}

// static
bool FileToolsTransferAvailable() {
  return true;
}

}  // namespace shuttle
