// Copyright (c) 2026 QuanuX
// SPDX-License-Identifier: AGPL-3.0-only
#include <hivedb/lake_s3.hpp>
#include <cstdlib>
#include <filesystem>
#include <string>

namespace fs = std::filesystem;

int main() {
  using namespace hivedb;
  using namespace hivedb::lake;
  s3::Config cfg{"https://127.0.0.1:1", "us-east-1", "test-bucket", "test",
                 "test-access", "test-secret", {}};
  s3::Store store(cfg);
  for (const char *bad : {"http://127.0.0.1:18337", "http://storage.invalid",
                          "https://127.0.0.1:0", "https://user@host", "https://host/path"}) {
    cfg.endpoint = bad;
    try {
      s3::Store rejected(cfg);
      return 1;
    } catch (const Error &e) {
      if (e.code() != Errc::invalid_input)
        return 1;
    }
  }

  // An unsafe destination must fail before S3 is contacted.
  std::string work = "lake-s3-consumer-XXXXXX";
  if (!::mkdtemp(work.data()))
    return 1;
  struct Workspace {
    fs::path root;
    ~Workspace() {
      std::error_code ignored;
      fs::remove_all(root, ignored);
    }
  } lab{work};
  const auto child = lab.root / "real" / "child";
  fs::create_directories(child);
  fs::create_directory_symlink("real", lab.root / "alias");
  Pin pin{1, {}};
  pin.digest.front() = 1;
  try {
    (void)store.sync(child / ".." / "child", pin);
    return 1;
  } catch (const Error &e) {
    if (e.code() != Errc::invalid_input)
      return 1;
  }
  try {
    (void)store.sync(lab.root / "alias" / "child", pin);
    return 1;
  } catch (const Error &e) {
    if (e.code() != Errc::io)
      return 1;
  }
  return fs::is_empty(child) ? 0 : 1;
}
