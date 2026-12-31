// Copyright (c) 2026 QuanuX
// SPDX-License-Identifier: AGPL-3.0-only
#include <hivedb/lake_s3.hpp>

int main() {
  using namespace hivedb::lake::s3;
  const Config local{"http://127.0.0.1:18337", "us-east-1", "test-bucket", "test",
                     "fixture", "fixture", {}};
  Store accepted(local);
  const auto rejected = [](const Config &config) {
    try {
      Store blocked(config);
      return false;
    } catch (const hivedb::Error &e) {
      return e.code() == hivedb::Errc::invalid_input;
    }
  };
  for (const char *url : {"http://localhost:18337", "http://127.0.0.1:0",
                          "http://127.0.0.1:65536", "http://127.0.0.1:18337@remote",
                          "http://127.0.0.1:18337/path", "https://storage.invalid"}) {
    auto bad = local;
    bad.endpoint = url;
    if (!rejected(bad))
      return 1;
  }
  auto temporary = local;
  temporary.session_token = "fixture";
  return rejected(temporary) ? 0 : 1;
}
