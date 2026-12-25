// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/shuttle/file_workspace.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/files/file_path.h"
#include "base/files/file_util.h"
#include "base/files/scoped_file.h"
#include "base/files/scoped_temp_dir.h"
#include "base/posix/eintr_wrapper.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace shuttle {
namespace {

constexpr char kAgent[] = "agent-1";

class FileWorkspaceTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(temp_dir_.CreateUniqueTempDir());
    ASSERT_TRUE(base::CreateDirectory(ProfilePath()));
    ASSERT_EQ(0, chmod(ProfilePath().value().c_str(), 0700));
  }

  base::FilePath ProfilePath() const {
    return temp_dir_.GetPath().Append("profile");
  }
  base::FilePath WorkspaceDir(const std::string& agent) const {
    return ProfilePath().Append("shuttle").Append("files").Append(agent);
  }
  base::FilePath InDir(const std::string& agent) const {
    return WorkspaceDir(agent).Append("in");
  }
  base::FilePath OutDir(const std::string& agent) const {
    return WorkspaceDir(agent).Append("out");
  }
  base::FilePath StagingDir(const std::string& session_id) const {
    return ProfilePath()
        .Append("shuttle")
        .Append("staging")
        .Append(session_id);
  }

  base::ScopedTempDir temp_dir_;
};

void WriteHostFile(const base::FilePath& path,
                   std::string_view data,
                   mode_t mode = 0600) {
  base::ScopedFD fd(HANDLE_EINTR(open(
      path.value().c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode)));
  ASSERT_TRUE(fd.is_valid()) << path.value() << ": " << strerror(errno);
  ASSERT_EQ(0, fchmod(fd.get(), mode));
  size_t written = 0;
  while (written < data.size()) {
    ssize_t n = HANDLE_EINTR(
        write(fd.get(), data.data() + written, data.size() - written));
    ASSERT_GT(n, 0) << path.value() << ": " << strerror(errno);
    written += static_cast<size_t>(n);
  }
}

std::string ReadHostFile(const base::FilePath& path) {
  std::string data;
  EXPECT_TRUE(base::ReadFileToString(path, &data)) << path.value();
  return data;
}

mode_t ModeOf(const base::FilePath& path) {
  struct stat st;
  EXPECT_EQ(0, stat(path.value().c_str(), &st)) << path.value();
  return st.st_mode & 0777;
}

bool CreateSparseFile(const base::FilePath& path, int64_t size) {
  base::ScopedFD fd(HANDLE_EINTR(open(
      path.value().c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600)));
  if (!fd.is_valid()) {
    return false;
  }
  if (fchmod(fd.get(), 0600) != 0) {
    return false;
  }
  return ftruncate(fd.get(), static_cast<off_t>(size)) == 0;
}

std::optional<std::string_view> PathView(const char* path) {
  return std::optional<std::string_view>(std::string_view(path));
}

// --- Pure helpers -------------------------------------------------------------

TEST(FileWorkspacePureTest, AgentAndSessionIds) {
  EXPECT_TRUE(IsValidWorkspaceAgentId("agent-1"));
  EXPECT_TRUE(IsValidWorkspaceAgentId("tmp-abc123"));
  EXPECT_TRUE(IsValidWorkspaceAgentId("A_b-9"));
  EXPECT_TRUE(IsValidWorkspaceAgentId(std::string(128, 'a')));
  EXPECT_FALSE(IsValidWorkspaceAgentId(""));
  EXPECT_FALSE(IsValidWorkspaceAgentId(std::string(129, 'a')));
  EXPECT_FALSE(IsValidWorkspaceAgentId("../evil"));
  EXPECT_FALSE(IsValidWorkspaceAgentId("a/b"));
  EXPECT_FALSE(IsValidWorkspaceAgentId("a\\b"));
  EXPECT_FALSE(IsValidWorkspaceAgentId("a b"));
  EXPECT_FALSE(IsValidWorkspaceAgentId("a\n"));
  EXPECT_FALSE(IsValidWorkspaceAgentId("é"));

  EXPECT_TRUE(IsValidSessionId("session_123-ABC"));
  EXPECT_FALSE(IsValidSessionId(""));
  EXPECT_FALSE(IsValidSessionId(".."));
  EXPECT_FALSE(IsValidSessionId("a/b"));
  EXPECT_FALSE(IsValidSessionId(std::string(129, 's')));
}

TEST(FileWorkspacePureTest, ValidateWorkspacePath) {
  std::vector<std::string> segments;
  FileError error;
  EXPECT_TRUE(ValidateWorkspacePath("in/a.txt", /*require_in=*/false,
                                    /*allow_bucket_only=*/false, &segments,
                                    &error));
  EXPECT_EQ(segments.size(), 2u);
  EXPECT_EQ(segments[0], "in");
  EXPECT_EQ(segments[1], "a.txt");

  EXPECT_TRUE(ValidateWorkspacePath("in/dir/Ảnh đồ ăn.jpg",
                                    /*require_in=*/true,
                                    /*allow_bucket_only=*/false, &segments,
                                    &error));
  EXPECT_EQ(segments.size(), 3u);
  EXPECT_EQ(segments.back(), "Ảnh đồ ăn.jpg");

  EXPECT_TRUE(ValidateWorkspacePath("out/report.pdf", /*require_in=*/false,
                                    /*allow_bucket_only=*/false, &segments,
                                    &error));
  EXPECT_FALSE(ValidateWorkspacePath("out/report.pdf", /*require_in=*/true,
                                     /*allow_bucket_only=*/false, &segments,
                                     &error));
  EXPECT_EQ(error.code, FileErrorCode::kInvalidPath);

  EXPECT_FALSE(ValidateWorkspacePath("in", /*require_in=*/false,
                                     /*allow_bucket_only=*/false, &segments,
                                     &error));
  EXPECT_TRUE(ValidateWorkspacePath("in", /*require_in=*/false,
                                    /*allow_bucket_only=*/true, &segments,
                                    &error));
  EXPECT_TRUE(ValidateWorkspacePath("out", /*require_in=*/false,
                                    /*allow_bucket_only=*/true, &segments,
                                    &error));
  EXPECT_FALSE(ValidateWorkspacePath("in", /*require_in=*/true,
                                     /*allow_bucket_only=*/false, &segments,
                                     &error));

  const std::string too_long_name = "in/" + std::string(256, 'a');
  std::string too_deep = "in";
  for (size_t i = 0; i < kMaxPathDepth; ++i) {
    too_deep += "/d";
  }
  std::string too_long_path = "in/";
  while (too_long_path.size() <= kMaxPathBytes) {
    too_long_path += "abcdefghij/";
  }
  const std::string invalid_utf8 = std::string("in/a") + "\xff" + "b";
  const std::string control = std::string("in/a") + "\x01" + "b";
  const char* invalid_paths[] = {
      "",
      "/etc/passwd",
      "in/../out/x",
      "../x",
      "in//x",
      "in/./x",
      "in\\x",
      "foo/x",
      "in/.shuttle-put-0123.tmp",
      "in/.shuttle-x",
      "in/x/",
  };
  for (const char* path : invalid_paths) {
    std::vector<std::string> ignored;
    FileError err;
    EXPECT_FALSE(ValidateWorkspacePath(path, /*require_in=*/false,
                                       /*allow_bucket_only=*/false, &ignored,
                                       &err))
        << path;
    EXPECT_EQ(err.code, FileErrorCode::kInvalidPath) << path;
  }
  EXPECT_FALSE(ValidateWorkspacePath(too_long_name, false, false, nullptr,
                                     &error));
  EXPECT_FALSE(ValidateWorkspacePath(too_deep, false, false, nullptr, &error));
  EXPECT_FALSE(
      ValidateWorkspacePath(too_long_path, false, false, nullptr, &error));
  EXPECT_FALSE(
      ValidateWorkspacePath(invalid_utf8, false, false, nullptr, &error));
  EXPECT_FALSE(ValidateWorkspacePath(control, false, false, nullptr, &error));
}

TEST(FileWorkspacePureTest, StagingPathAndFilenameSanitizing) {
  const base::FilePath profile = base::FilePath("/tmp/profile");
  EXPECT_EQ(SessionStagingDir(profile, "s1"),
            profile.Append("shuttle").Append("staging").Append("s1"));

  EXPECT_EQ(SanitizeDownloadFilename("report.pdf"), "report.pdf");
  EXPECT_EQ(SanitizeDownloadFilename("../../etc/passwd"), "passwd");
  EXPECT_EQ(SanitizeDownloadFilename("C:\\temp\\a.txt"), "a.txt");
  EXPECT_EQ(SanitizeDownloadFilename("..\\..\\evil.exe"), "evil.exe");
  EXPECT_EQ(SanitizeDownloadFilename("  spaced name . "), "spaced name");
  EXPECT_EQ(SanitizeDownloadFilename(".hidden"), "hidden");
  EXPECT_EQ(SanitizeDownloadFilename(""), "download");
  EXPECT_EQ(SanitizeDownloadFilename("."), "download");
  EXPECT_EQ(SanitizeDownloadFilename(".."), "download");
  EXPECT_EQ(SanitizeDownloadFilename("   "), "download");
  EXPECT_EQ(SanitizeDownloadFilename("..."), "download");
  EXPECT_EQ(SanitizeDownloadFilename("a/b/"), "download");
  EXPECT_EQ(SanitizeDownloadFilename("báo cáo.pdf"), "báo cáo.pdf");
  EXPECT_EQ(SanitizeDownloadFilename(".shuttle-put-abc.tmp"), "download");
  EXPECT_EQ(SanitizeDownloadFilename("bad\nname.txt"), "badname.txt");
  EXPECT_EQ(SanitizeDownloadFilename(std::string("bad\xff") + "name"),
            "download");

  // Overlong names are truncated on a UTF-8 boundary and stay valid UTF-8.
  const std::string long_utf8 = std::string(400, 'a') + "é.pdf";
  const std::string sanitized = SanitizeDownloadFilename(long_utf8);
  EXPECT_LE(sanitized.size(), 200u);
  EXPECT_FALSE(sanitized.empty());
  base::FilePath path(sanitized);
  EXPECT_EQ(path.BaseName().value(), sanitized);
}

TEST(FileWorkspacePureTest, ErrorCodesAndConstants) {
  EXPECT_EQ(std::string(FileErrorCodeName(FileErrorCode::kInvalidPath)),
            "invalid_path");
  EXPECT_EQ(std::string(FileErrorCodeName(FileErrorCode::kFileNotFound)),
            "file_not_found");
  EXPECT_EQ(std::string(FileErrorCodeName(FileErrorCode::kFileTooLarge)),
            "file_too_large");
  EXPECT_EQ(std::string(FileErrorCodeName(FileErrorCode::kWorkspaceFull)),
            "workspace_full");
  EXPECT_EQ(std::string(FileErrorCodeName(FileErrorCode::kOriginMismatch)),
            "origin_mismatch");
  EXPECT_EQ(std::string(FileErrorCodeName(FileErrorCode::kNotMultiple)),
            "not_multiple");
  EXPECT_EQ(std::string(FileErrorCodeName(FileErrorCode::kUnknownDownload)),
            "unknown_download");
  EXPECT_EQ(std::string(FileErrorCodeName(FileErrorCode::kUnsupported)),
            "unsupported");

  EXPECT_EQ(kMaxFileBytes, int64_t{2} * 1024 * 1024 * 1024);
  EXPECT_EQ(kMaxAgentBytes, int64_t{10} * 1024 * 1024 * 1024);
  EXPECT_EQ(kMaxChunkBytes, size_t{512} * 1024);
  EXPECT_EQ(kFileToolsVersion, 1);
  EXPECT_TRUE(FileToolsUploadAvailable());
  EXPECT_TRUE(FileToolsDownloadAvailable());
  EXPECT_TRUE(FileToolsTransferAvailable());
}

// --- put-file -----------------------------------------------------------------

TEST_F(FileWorkspaceTest, PutFileWritesPrivateFileAtomically) {
  FileWorkspace ws(ProfilePath());
  FileResult<PutResult> put = ws.PutFile(kAgent, "in/hello.txt", 0, "hello",
                                         /*final=*/true);
  ASSERT_TRUE(put.has_value()) << put.error().message;
  EXPECT_EQ(put->path, "in/hello.txt");
  EXPECT_EQ(put->size, 5);
  EXPECT_TRUE(put->final);

  const base::FilePath file = InDir(kAgent).Append("hello.txt");
  EXPECT_TRUE(base::PathExists(file));
  EXPECT_EQ(ReadHostFile(file), "hello");
  EXPECT_EQ(ModeOf(file), 0600u);
  EXPECT_EQ(ModeOf(InDir(kAgent)), 0700u);
  EXPECT_EQ(ModeOf(OutDir(kAgent)), 0700u);
  EXPECT_EQ(ModeOf(WorkspaceDir(kAgent)), 0700u);
  EXPECT_EQ(ModeOf(ProfilePath().Append("shuttle").Append("files")), 0700u);
  EXPECT_EQ(ModeOf(ProfilePath().Append("shuttle")), 0700u);
}

TEST_F(FileWorkspaceTest, PutFileChunksAndEmptyFile) {
  FileWorkspace ws(ProfilePath());
  FileResult<PutResult> first =
      ws.PutFile(kAgent, "in/chunks.bin", 0, "hello", /*final=*/false);
  ASSERT_TRUE(first.has_value()) << first.error().message;
  EXPECT_EQ(first->size, 5);
  EXPECT_FALSE(first->final);
  // The partial temp file is not published or listed.
  EXPECT_FALSE(base::PathExists(InDir(kAgent).Append("chunks.bin")));
  auto partial = ws.ListFiles(kAgent, std::nullopt);
  ASSERT_TRUE(partial.has_value());
  EXPECT_TRUE(partial->empty());

  FileResult<PutResult> second =
      ws.PutFile(kAgent, "in/chunks.bin", 5, " world", /*final=*/true);
  ASSERT_TRUE(second.has_value()) << second.error().message;
  EXPECT_EQ(second->size, 11);
  EXPECT_TRUE(second->final);
  EXPECT_EQ(ReadHostFile(InDir(kAgent).Append("chunks.bin")), "hello world");

  FileResult<PutResult> empty =
      ws.PutFile(kAgent, "in/empty.bin", 0, "", /*final=*/true);
  ASSERT_TRUE(empty.has_value()) << empty.error().message;
  EXPECT_EQ(empty->size, 0);
  EXPECT_TRUE(empty->final);
  EXPECT_TRUE(base::PathExists(InDir(kAgent).Append("empty.bin")));
  EXPECT_EQ(ModeOf(InDir(kAgent).Append("empty.bin")), 0600u);
}

TEST_F(FileWorkspaceTest, PutFileRefusesOverwriteAndBadOffsets) {
  FileWorkspace ws(ProfilePath());
  ASSERT_TRUE(
      ws.PutFile(kAgent, "in/a.txt", 0, "first", /*final=*/true).has_value());

  FileResult<PutResult> again =
      ws.PutFile(kAgent, "in/a.txt", 0, "second", /*final=*/true);
  ASSERT_FALSE(again.has_value());
  EXPECT_EQ(again.error().code, FileErrorCode::kInvalidPath);
  EXPECT_EQ(ReadHostFile(InDir(kAgent).Append("a.txt")), "first");

  FileResult<PutResult> again_partial =
      ws.PutFile(kAgent, "in/a.txt", 0, "second", /*final=*/false);
  ASSERT_FALSE(again_partial.has_value());
  EXPECT_EQ(again_partial.error().code, FileErrorCode::kInvalidPath);
  EXPECT_EQ(ReadHostFile(InDir(kAgent).Append("a.txt")), "first");

  // Continuation without a partial file is refused.
  FileResult<PutResult> no_partial =
      ws.PutFile(kAgent, "in/part.bin", 3, "x", /*final=*/true);
  ASSERT_FALSE(no_partial.has_value());
  EXPECT_EQ(no_partial.error().code, FileErrorCode::kInvalidPath);

  // Offset mismatch is refused (and drops the partial file).
  ASSERT_TRUE(
      ws.PutFile(kAgent, "in/part.bin", 0, "abc", /*final=*/false).has_value());
  FileResult<PutResult> mismatch =
      ws.PutFile(kAgent, "in/part.bin", 2, "x", /*final=*/true);
  ASSERT_FALSE(mismatch.has_value());
  EXPECT_EQ(mismatch.error().code, FileErrorCode::kInvalidPath);
  EXPECT_FALSE(base::PathExists(InDir(kAgent).Append("part.bin")));

  FileResult<PutResult> negative =
      ws.PutFile(kAgent, "in/neg.bin", -1, "x", /*final=*/true);
  ASSERT_FALSE(negative.has_value());
  EXPECT_EQ(negative.error().code, FileErrorCode::kInvalidPath);

  FileResult<PutResult> out_bucket =
      ws.PutFile(kAgent, "out/x.bin", 0, "x", /*final=*/true);
  ASSERT_FALSE(out_bucket.has_value());
  EXPECT_EQ(out_bucket.error().code, FileErrorCode::kInvalidPath);

  FileResult<PutResult> bad_agent =
      ws.PutFile("../evil", "in/x.bin", 0, "x", /*final=*/true);
  ASSERT_FALSE(bad_agent.has_value());
  EXPECT_EQ(bad_agent.error().code, FileErrorCode::kInvalidPath);
}

TEST_F(FileWorkspaceTest, PutFileSizeLimits) {
  FileWorkspace ws(ProfilePath());
  const std::string chunk(kMaxChunkBytes + 1, 'x');
  FileResult<PutResult> big_chunk =
      ws.PutFile(kAgent, "in/big.bin", 0, chunk, /*final=*/true);
  ASSERT_FALSE(big_chunk.has_value());
  EXPECT_EQ(big_chunk.error().code, FileErrorCode::kFileTooLarge);

  FileResult<PutResult> over_file =
      ws.PutFile(kAgent, "in/over.bin", kMaxFileBytes, "x", /*final=*/true);
  ASSERT_FALSE(over_file.has_value());
  EXPECT_EQ(over_file.error().code, FileErrorCode::kFileTooLarge);

  FileResult<PutResult> past_file =
      ws.PutFile(kAgent, "in/past.bin", kMaxFileBytes + 1, "", /*final=*/true);
  ASSERT_FALSE(past_file.has_value());
  EXPECT_EQ(past_file.error().code, FileErrorCode::kFileTooLarge);
}

TEST_F(FileWorkspaceTest, PutFileEnforcesAgentWorkspaceQuota) {
  FileWorkspace ws(ProfilePath());
  ASSERT_TRUE(ws.EnsureWorkspace(kAgent).has_value());
  const base::FilePath fill =
      InDir(kAgent).Append("sparse-fill.bin");
  if (!CreateSparseFile(fill, kMaxAgentBytes)) {
    GTEST_SKIP() << "Sparse files unavailable: " << strerror(errno);
  }
  FileResult<PutResult> put =
      ws.PutFile(kAgent, "in/one-more.bin", 0, "x", /*final=*/true);
  ASSERT_FALSE(put.has_value());
  EXPECT_EQ(put.error().code, FileErrorCode::kWorkspaceFull);
  EXPECT_FALSE(base::PathExists(InDir(kAgent).Append("one-more.bin")));
}

TEST_F(FileWorkspaceTest, PutFileAcceptsUnicodeAndNestedPaths) {
  FileWorkspace ws(ProfilePath());
  const std::string path = "in/thư mục/Ảnh đồ ăn.jpg";
  FileResult<PutResult> put = ws.PutFile(kAgent, path, 0, "jpeg-bytes",
                                         /*final=*/true);
  ASSERT_TRUE(put.has_value()) << put.error().message;
  EXPECT_EQ(put->path, path);
  const base::FilePath file =
      InDir(kAgent).Append("thư mục").Append("Ảnh đồ ăn.jpg");
  EXPECT_TRUE(base::PathExists(file));
  EXPECT_EQ(ReadHostFile(file), "jpeg-bytes");
  EXPECT_EQ(ModeOf(InDir(kAgent).Append("thư mục")), 0700u);
  EXPECT_EQ(ModeOf(file), 0600u);

  auto listed = ws.ListFiles(kAgent, std::nullopt);
  ASSERT_TRUE(listed.has_value());
  ASSERT_EQ(listed->size(), 1u);
  EXPECT_EQ((*listed)[0].path, path);
  EXPECT_EQ((*listed)[0].size, 10);
}

// --- read-file ----------------------------------------------------------------

TEST_F(FileWorkspaceTest, ReadFileRangesAndEof) {
  FileWorkspace ws(ProfilePath());
  ASSERT_TRUE(ws.PutFile(kAgent, "in/data.txt", 0, "0123456789",
                         /*final=*/true)
                  .has_value());

  FileResult<ReadResult> middle = ws.ReadFile(kAgent, "in/data.txt", 2, 4);
  ASSERT_TRUE(middle.has_value()) << middle.error().message;
  EXPECT_EQ(middle->path, "in/data.txt");
  EXPECT_EQ(middle->offset, 2);
  EXPECT_EQ(middle->data, "2345");
  EXPECT_EQ(middle->size, 10);
  EXPECT_FALSE(middle->eof);

  FileResult<ReadResult> tail = ws.ReadFile(kAgent, "in/data.txt", 8, 100);
  ASSERT_TRUE(tail.has_value());
  EXPECT_EQ(tail->data, "89");
  EXPECT_TRUE(tail->eof);

  FileResult<ReadResult> at_end = ws.ReadFile(kAgent, "in/data.txt", 10, 5);
  ASSERT_TRUE(at_end.has_value());
  EXPECT_TRUE(at_end->data.empty());
  EXPECT_TRUE(at_end->eof);

  FileResult<ReadResult> beyond = ws.ReadFile(kAgent, "in/data.txt", 100, 5);
  ASSERT_TRUE(beyond.has_value());
  EXPECT_TRUE(beyond->data.empty());
  EXPECT_TRUE(beyond->eof);

  FileResult<ReadResult> zero_len = ws.ReadFile(kAgent, "in/data.txt", 0, 0);
  ASSERT_TRUE(zero_len.has_value());
  EXPECT_TRUE(zero_len->data.empty());
  EXPECT_FALSE(zero_len->eof);

  // out/ files (downloads) are readable too.
  ASSERT_TRUE(ws.EnsureWorkspace(kAgent).has_value());
  WriteHostFile(OutDir(kAgent).Append("dl.bin"), "downloaded", 0600);
  FileResult<ReadResult> out_read = ws.ReadFile(kAgent, "out/dl.bin", 0, 100);
  ASSERT_TRUE(out_read.has_value()) << out_read.error().message;
  EXPECT_EQ(out_read->data, "downloaded");
  EXPECT_TRUE(out_read->eof);
}

TEST_F(FileWorkspaceTest, ReadFileErrorsAndLimits) {
  FileWorkspace ws(ProfilePath());
  ASSERT_TRUE(ws.PutFile(kAgent, "in/a.txt", 0, "abc", /*final=*/true)
                  .has_value());

  FileResult<ReadResult> missing = ws.ReadFile(kAgent, "in/nope.txt", 0, 10);
  ASSERT_FALSE(missing.has_value());
  EXPECT_EQ(missing.error().code, FileErrorCode::kFileNotFound);

  FileResult<ReadResult> missing_agent =
      ws.ReadFile("other-agent", "in/a.txt", 0, 10);
  ASSERT_FALSE(missing_agent.has_value());
  EXPECT_EQ(missing_agent.error().code, FileErrorCode::kFileNotFound);

  FileResult<ReadResult> bad_offset = ws.ReadFile(kAgent, "in/a.txt", -1, 10);
  ASSERT_FALSE(bad_offset.has_value());
  EXPECT_EQ(bad_offset.error().code, FileErrorCode::kInvalidPath);

  FileResult<ReadResult> bad_length = ws.ReadFile(kAgent, "in/a.txt", 0, -1);
  ASSERT_FALSE(bad_length.has_value());
  EXPECT_EQ(bad_length.error().code, FileErrorCode::kInvalidPath);

  FileResult<ReadResult> too_long = ws.ReadFile(
      kAgent, "in/a.txt", 0, static_cast<int64_t>(kMaxChunkBytes) + 1);
  ASSERT_FALSE(too_long.has_value());
  EXPECT_EQ(too_long.error().code, FileErrorCode::kFileTooLarge);

  FileResult<ReadResult> traversal =
      ws.ReadFile(kAgent, "in/../out/x", 0, 10);
  ASSERT_FALSE(traversal.has_value());
  EXPECT_EQ(traversal.error().code, FileErrorCode::kInvalidPath);

  // Group/world-writable file is refused on read.
  WriteHostFile(InDir(kAgent).Append("writable.txt"), "x", 0666);
  FileResult<ReadResult> writable =
      ws.ReadFile(kAgent, "in/writable.txt", 0, 10);
  ASSERT_FALSE(writable.has_value());
  EXPECT_EQ(writable.error().code, FileErrorCode::kInvalidPath);

  // A file above 2 GiB is file_too_large, checked from fstat.
  const base::FilePath huge_path = InDir(kAgent).Append("huge.bin");
  if (!CreateSparseFile(huge_path, kMaxFileBytes + 1)) {
    GTEST_SKIP() << "Sparse files unavailable: " << strerror(errno);
  }
  FileResult<ReadResult> huge = ws.ReadFile(kAgent, "in/huge.bin", 0, 10);
  ASSERT_FALSE(huge.has_value());
  EXPECT_EQ(huge.error().code, FileErrorCode::kFileTooLarge);
}

TEST_F(FileWorkspaceTest, ReadFileRefusesSymlinksAndHardLinks) {
  FileWorkspace ws(ProfilePath());
  ASSERT_TRUE(ws.PutFile(kAgent, "in/real.txt", 0, "content", /*final=*/true)
                  .has_value());
  const base::FilePath outside = temp_dir_.GetPath().Append("outside.txt");
  WriteHostFile(outside, "secret", 0600);

  const base::FilePath link_path = InDir(kAgent).Append("link.txt");
  ASSERT_EQ(0, symlink(outside.value().c_str(), link_path.value().c_str()))
      << strerror(errno);
  FileResult<ReadResult> symlink_read =
      ws.ReadFile(kAgent, "in/link.txt", 0, 10);
  ASSERT_FALSE(symlink_read.has_value());
  EXPECT_EQ(symlink_read.error().code, FileErrorCode::kInvalidPath);

  // A symlinked directory cannot be traversed.
  const base::FilePath dir_link = InDir(kAgent).Append("escape");
  ASSERT_EQ(0, symlink(ProfilePath().value().c_str(), dir_link.value().c_str()))
      << strerror(errno);
  FileResult<ReadResult> dir_symlink =
      ws.ReadFile(kAgent, "in/escape/real.txt", 0, 10);
  ASSERT_FALSE(dir_symlink.has_value());
  EXPECT_EQ(dir_symlink.error().code, FileErrorCode::kInvalidPath);

  const base::FilePath hard_path = InDir(kAgent).Append("hard.txt");
  if (link(InDir(kAgent).Append("real.txt").value().c_str(),
           hard_path.value().c_str()) != 0) {
    GTEST_SKIP() << "Hard links unavailable: " << strerror(errno);
  }
  FileResult<ReadResult> hard_read =
      ws.ReadFile(kAgent, "in/hard.txt", 0, 10);
  ASSERT_FALSE(hard_read.has_value());
  EXPECT_EQ(hard_read.error().code, FileErrorCode::kInvalidPath);
}

// --- list-files ---------------------------------------------------------------

TEST_F(FileWorkspaceTest, ListFilesBucketsFiltersAndSkipsLinks) {
  FileWorkspace ws(ProfilePath());
  // No workspace yet: an empty list, not an error.
  auto empty = ws.ListFiles(kAgent, std::nullopt);
  ASSERT_TRUE(empty.has_value());
  EXPECT_TRUE(empty->empty());

  ASSERT_TRUE(ws.PutFile(kAgent, "in/b.txt", 0, "bb", /*final=*/true)
                  .has_value());
  ASSERT_TRUE(ws.PutFile(kAgent, "in/a.txt", 0, "a", /*final=*/true)
                  .has_value());
  ASSERT_TRUE(ws.PutFile(kAgent, "in/sub/c.txt", 0, "ccc", /*final=*/true)
                  .has_value());
  ASSERT_TRUE(ws.EnsureWorkspace(kAgent).has_value());
  WriteHostFile(OutDir(kAgent).Append("dl.bin"), "1234", 0600);
  // Temp names, symlinks and hard links are skipped by listings.
  WriteHostFile(InDir(kAgent).Append(".shuttle-put-x.tmp"), "tmp", 0600);
  const base::FilePath outside = temp_dir_.GetPath().Append("outside.txt");
  WriteHostFile(outside, "secret", 0600);
  ASSERT_EQ(0, symlink(outside.value().c_str(),
                       InDir(kAgent).Append("link.txt").value().c_str()))
      << strerror(errno);
  const base::FilePath hard_path = InDir(kAgent).Append("hard.txt");
  if (link(InDir(kAgent).Append("a.txt").value().c_str(),
           hard_path.value().c_str()) != 0) {
    GTEST_SKIP() << "Hard links unavailable: " << strerror(errno);
  }

  auto all = ws.ListFiles(kAgent, std::nullopt);
  ASSERT_TRUE(all.has_value()) << all.error().message;
  // a.txt is hard-linked to hard.txt (nlink 2), so both are skipped.
  ASSERT_EQ(all->size(), 3u);
  EXPECT_EQ((*all)[0].path, "in/b.txt");
  EXPECT_EQ((*all)[0].size, 2);
  EXPECT_EQ((*all)[1].path, "in/sub/c.txt");
  EXPECT_EQ((*all)[1].size, 3);
  EXPECT_EQ((*all)[2].path, "out/dl.bin");
  EXPECT_EQ((*all)[2].size, 4);

  // Remove the extra hard link; a.txt becomes listable again.
  ASSERT_EQ(0, unlink(hard_path.value().c_str()));
  auto again = ws.ListFiles(kAgent, PathView("in"));
  ASSERT_TRUE(again.has_value());
  ASSERT_EQ(again->size(), 3u);
  EXPECT_EQ((*again)[0].path, "in/a.txt");
  EXPECT_EQ((*again)[1].path, "in/b.txt");
  EXPECT_EQ((*again)[2].path, "in/sub/c.txt");

  auto folder = ws.ListFiles(kAgent, PathView("out"));
  ASSERT_TRUE(folder.has_value());
  ASSERT_EQ(folder->size(), 1u);
  EXPECT_EQ((*folder)[0].path, "out/dl.bin");

  auto single = ws.ListFiles(kAgent, PathView("in/a.txt"));
  ASSERT_TRUE(single.has_value());
  ASSERT_EQ(single->size(), 1u);
  EXPECT_EQ((*single)[0].path, "in/a.txt");

  FileResult<std::vector<FileEntry>> missing =
      ws.ListFiles(kAgent, PathView("in/nope"));
  ASSERT_FALSE(missing.has_value());
  EXPECT_EQ(missing.error().code, FileErrorCode::kFileNotFound);

  FileResult<std::vector<FileEntry>> bad =
      ws.ListFiles(kAgent, PathView("../in"));
  ASSERT_FALSE(bad.has_value());
  EXPECT_EQ(bad.error().code, FileErrorCode::kInvalidPath);
}

// --- delete-file --------------------------------------------------------------

TEST_F(FileWorkspaceTest, DeleteFileRules) {
  FileWorkspace ws(ProfilePath());
  ASSERT_TRUE(ws.PutFile(kAgent, "in/a.txt", 0, "a", /*final=*/true)
                  .has_value());
  ASSERT_TRUE(ws.EnsureWorkspace(kAgent).has_value());
  WriteHostFile(OutDir(kAgent).Append("dl.bin"), "d", 0600);

  ASSERT_TRUE(ws.DeleteFile(kAgent, "in/a.txt").has_value());
  EXPECT_FALSE(base::PathExists(InDir(kAgent).Append("a.txt")));
  ASSERT_TRUE(ws.DeleteFile(kAgent, "out/dl.bin").has_value());
  EXPECT_FALSE(base::PathExists(OutDir(kAgent).Append("dl.bin")));

  FileResult<bool> missing = ws.DeleteFile(kAgent, "in/a.txt");
  ASSERT_FALSE(missing.has_value());
  EXPECT_EQ(missing.error().code, FileErrorCode::kFileNotFound);

  // A directory (or the bucket itself) is never deleted.
  ASSERT_TRUE(base::CreateDirectory(InDir(kAgent).Append("dir")));
  FileResult<bool> dir = ws.DeleteFile(kAgent, "in/dir");
  ASSERT_FALSE(dir.has_value());
  EXPECT_EQ(dir.error().code, FileErrorCode::kInvalidPath);
  EXPECT_TRUE(base::DirectoryExists(InDir(kAgent).Append("dir")));

  FileResult<bool> bucket = ws.DeleteFile(kAgent, "in");
  ASSERT_FALSE(bucket.has_value());
  EXPECT_EQ(bucket.error().code, FileErrorCode::kInvalidPath);

  const base::FilePath outside = temp_dir_.GetPath().Append("outside.txt");
  WriteHostFile(outside, "secret", 0600);
  const base::FilePath link_path = InDir(kAgent).Append("link.txt");
  ASSERT_EQ(0, symlink(outside.value().c_str(), link_path.value().c_str()))
      << strerror(errno);
  FileResult<bool> symlink_del = ws.DeleteFile(kAgent, "in/link.txt");
  ASSERT_FALSE(symlink_del.has_value());
  EXPECT_EQ(symlink_del.error().code, FileErrorCode::kInvalidPath);
  EXPECT_TRUE(base::PathExists(outside));

  // A hard link planted in the workspace is refused too (single-link rule).
  const base::FilePath hard_path = InDir(kAgent).Append("hard.txt");
  if (link(outside.value().c_str(), hard_path.value().c_str()) == 0) {
    FileResult<bool> hard_del = ws.DeleteFile(kAgent, "in/hard.txt");
    ASSERT_FALSE(hard_del.has_value());
    EXPECT_EQ(hard_del.error().code, FileErrorCode::kInvalidPath);
    EXPECT_TRUE(base::PathExists(hard_path));
    EXPECT_TRUE(base::PathExists(outside));
  }

  FileResult<bool> traversal = ws.DeleteFile(kAgent, "in/../out/x");
  ASSERT_FALSE(traversal.has_value());
  EXPECT_EQ(traversal.error().code, FileErrorCode::kInvalidPath);
}

// --- upload staging -----------------------------------------------------------

TEST_F(FileWorkspaceTest, StageForUploadCopiesPrivatelyAndIsImmutable) {
  FileWorkspace ws(ProfilePath());
  ASSERT_TRUE(ws.PutFile(kAgent, "in/doc.txt", 0, "original", /*final=*/true)
                  .has_value());
  const base::FilePath original = InDir(kAgent).Append("doc.txt");

  FileResult<StageResult> staged =
      ws.StageForUpload("session-1", kAgent, {"in/doc.txt"});
  ASSERT_TRUE(staged.has_value()) << staged.error().message;
  EXPECT_EQ(staged->staging_dir, StagingDir("session-1"));
  ASSERT_EQ(staged->files.size(), 1u);
  const StagedFile& file = staged->files[0];
  EXPECT_EQ(file.path, "in/doc.txt");
  EXPECT_EQ(file.basename, "doc.txt");
  EXPECT_EQ(file.size, 8);
  const base::FilePath staged_path(file.staging_path);
  EXPECT_TRUE(staged_path.IsAbsolute());
  EXPECT_EQ(staged_path.DirName().DirName().DirName(), StagingDir("session-1"));
  EXPECT_TRUE(base::PathExists(staged_path));
  EXPECT_EQ(ReadHostFile(staged_path), "original");
  EXPECT_EQ(ModeOf(staged_path), 0600u);
  EXPECT_EQ(ModeOf(staged_path.DirName()), 0700u);
  EXPECT_EQ(ModeOf(staged_path.DirName().DirName()), 0700u);
  EXPECT_EQ(ModeOf(StagingDir("session-1")), 0700u);

  // Later edits or replacement of the workspace file do not change the staged
  // copy: the copy was made from the opened descriptor into private staging.
  WriteHostFile(original, "changed-later-content", 0600);
  EXPECT_EQ(ReadHostFile(staged_path), "original");
  ASSERT_TRUE(ws.DeleteFile(kAgent, "in/doc.txt").has_value());
  EXPECT_EQ(ReadHostFile(staged_path), "original");
}

TEST_F(FileWorkspaceTest, StageForUploadMultipleFilesAndSameBasename) {
  FileWorkspace ws(ProfilePath());
  ASSERT_TRUE(ws.PutFile(kAgent, "in/a/same.txt", 0, "first", /*final=*/true)
                  .has_value());
  ASSERT_TRUE(ws.PutFile(kAgent, "in/b/same.txt", 0, "second", /*final=*/true)
                  .has_value());

  FileResult<StageResult> staged = ws.StageForUpload(
      "session-1", kAgent, {"in/a/same.txt", "in/b/same.txt"});
  ASSERT_TRUE(staged.has_value()) << staged.error().message;
  ASSERT_EQ(staged->files.size(), 2u);
  EXPECT_EQ(staged->files[0].basename, "same.txt");
  EXPECT_EQ(staged->files[1].basename, "same.txt");
  EXPECT_NE(staged->files[0].staging_path, staged->files[1].staging_path);
  EXPECT_EQ(ReadHostFile(base::FilePath(staged->files[0].staging_path)),
            "first");
  EXPECT_EQ(ReadHostFile(base::FilePath(staged->files[1].staging_path)),
            "second");
  EXPECT_EQ(staged->files[0].size, 5);
  EXPECT_EQ(staged->files[1].size, 6);
}

TEST_F(FileWorkspaceTest, StageForUploadErrors) {
  FileWorkspace ws(ProfilePath());
  ASSERT_TRUE(ws.PutFile(kAgent, "in/a.txt", 0, "a", /*final=*/true)
                  .has_value());
  ASSERT_TRUE(ws.EnsureWorkspace(kAgent).has_value());
  WriteHostFile(OutDir(kAgent).Append("dl.bin"), "d", 0600);

  FileResult<StageResult> missing =
      ws.StageForUpload("s1", kAgent, {"in/nope.txt"});
  ASSERT_FALSE(missing.has_value());
  EXPECT_EQ(missing.error().code, FileErrorCode::kFileNotFound);

  FileResult<StageResult> out_bucket =
      ws.StageForUpload("s1", kAgent, {"out/dl.bin"});
  ASSERT_FALSE(out_bucket.has_value());
  EXPECT_EQ(out_bucket.error().code, FileErrorCode::kInvalidPath);

  FileResult<StageResult> traversal =
      ws.StageForUpload("s1", kAgent, {"in/../in/a.txt"});
  ASSERT_FALSE(traversal.has_value());
  EXPECT_EQ(traversal.error().code, FileErrorCode::kInvalidPath);

  FileResult<StageResult> empty = ws.StageForUpload("s1", kAgent, {});
  ASSERT_FALSE(empty.has_value());
  EXPECT_EQ(empty.error().code, FileErrorCode::kInvalidPath);

  FileResult<StageResult> bad_session =
      ws.StageForUpload("../s1", kAgent, {"in/a.txt"});
  ASSERT_FALSE(bad_session.has_value());
  EXPECT_EQ(bad_session.error().code, FileErrorCode::kInvalidPath);

  std::vector<std::string> too_many;
  for (size_t i = 0; i < kMaxUploadFiles + 1; ++i) {
    too_many.push_back("in/f" + std::to_string(i));
  }
  FileResult<StageResult> many = ws.StageForUpload("s1", kAgent, too_many);
  ASSERT_FALSE(many.has_value());
  EXPECT_EQ(many.error().code, FileErrorCode::kInvalidPath);

  // A symlink to a private file is refused even if the target is private.
  const base::FilePath outside = temp_dir_.GetPath().Append("outside.txt");
  WriteHostFile(outside, "secret", 0600);
  const base::FilePath link_path = InDir(kAgent).Append("link.txt");
  ASSERT_EQ(0, symlink(outside.value().c_str(), link_path.value().c_str()))
      << strerror(errno);
  FileResult<StageResult> symlink_stage =
      ws.StageForUpload("s1", kAgent, {"in/link.txt"});
  ASSERT_FALSE(symlink_stage.has_value());
  EXPECT_EQ(symlink_stage.error().code, FileErrorCode::kInvalidPath);
}

TEST_F(FileWorkspaceTest, StageForUploadRefusesHardLinks) {
  FileWorkspace ws(ProfilePath());
  ASSERT_TRUE(ws.PutFile(kAgent, "in/a.txt", 0, "a", /*final=*/true)
                  .has_value());
  if (link(InDir(kAgent).Append("a.txt").value().c_str(),
           InDir(kAgent).Append("hard.txt").value().c_str()) != 0) {
    GTEST_SKIP() << "Hard links unavailable: " << strerror(errno);
  }
  FileResult<StageResult> hard =
      ws.StageForUpload("s1", kAgent, {"in/hard.txt"});
  ASSERT_FALSE(hard.has_value());
  EXPECT_EQ(hard.error().code, FileErrorCode::kInvalidPath);
}

// --- workspace lifecycle ------------------------------------------------------

TEST_F(FileWorkspaceTest, EnsureWorkspaceAndOutputDirectory) {
  FileWorkspace ws(ProfilePath());
  EXPECT_TRUE(ws.EnsureWorkspace(kAgent).has_value());
  EXPECT_TRUE(base::DirectoryExists(InDir(kAgent)));
  EXPECT_TRUE(base::DirectoryExists(OutDir(kAgent)));
  EXPECT_EQ(ModeOf(InDir(kAgent)), 0700u);
  EXPECT_EQ(ModeOf(OutDir(kAgent)), 0700u);

  EXPECT_TRUE(EnsureOutputDirectoryBlocking(ProfilePath(), "agent-2"));
  EXPECT_TRUE(base::DirectoryExists(OutDir("agent-2")));
  EXPECT_EQ(ModeOf(OutDir("agent-2")), 0700u);
  EXPECT_FALSE(base::DirectoryExists(InDir("agent-2")));

  EXPECT_FALSE(EnsureOutputDirectoryBlocking(ProfilePath(), "../evil"));
  EXPECT_FALSE(ws.EnsureWorkspace("bad/id").has_value());
}

TEST_F(FileWorkspaceTest, DeleteSessionStagingAndWorkspaceCleanup) {
  FileWorkspace ws(ProfilePath());
  ASSERT_TRUE(ws.PutFile(kAgent, "in/a.txt", 0, "a", /*final=*/true)
                  .has_value());
  FileResult<StageResult> s1 =
      ws.StageForUpload("session-1", kAgent, {"in/a.txt"});
  ASSERT_TRUE(s1.has_value());
  FileResult<StageResult> s2 =
      ws.StageForUpload("session-2", kAgent, {"in/a.txt"});
  ASSERT_TRUE(s2.has_value());
  EXPECT_TRUE(base::PathExists(StagingDir("session-1")));
  EXPECT_TRUE(base::PathExists(StagingDir("session-2")));

  // An invalid session id is a no-op.
  DeleteSessionStagingBlocking(ProfilePath(), "../session-1");
  EXPECT_TRUE(base::PathExists(StagingDir("session-1")));

  DeleteSessionStagingBlocking(ProfilePath(), "session-1");
  EXPECT_FALSE(base::PathExists(StagingDir("session-1")));
  EXPECT_TRUE(base::PathExists(StagingDir("session-2")));

  // Repeating it is harmless.
  DeleteSessionStagingBlocking(ProfilePath(), "session-1");

  DeleteWorkspaceBlocking(ProfilePath(), kAgent);
  EXPECT_FALSE(base::PathExists(WorkspaceDir(kAgent)));
  // Other agents' workspaces are untouched.
  ASSERT_TRUE(ws.EnsureWorkspace("agent-2").has_value());
  DeleteWorkspaceBlocking(ProfilePath(), kAgent);
  EXPECT_TRUE(base::PathExists(WorkspaceDir("agent-2")));
  DeleteWorkspaceBlocking(ProfilePath(), "../evil");
  EXPECT_FALSE(base::PathExists(ProfilePath().Append("evil")));
}

}  // namespace
}  // namespace shuttle
