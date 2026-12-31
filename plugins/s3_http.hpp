// Copyright (c) 2026 QuanuX
// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <hivedb/lake_s3.hpp>

namespace hivedb::lake::s3::detail {
// Keys are already prefixed. The caller verifies every publication by GET,
// including a conditional conflict or a retry after an uncertain reply.
class Http {
  Config config_;

public:
  explicit Http(const Config &config);
  [[nodiscard]] bool fetch(std::string_view key, const std::filesystem::path &new_file,
                           std::uint64_t max_bytes) const;
  void get(std::string_view key, const std::filesystem::path &new_file,
           std::uint64_t max_bytes) const;
  [[nodiscard]] bool put(std::string_view key, const std::filesystem::path &file,
                         bool allow_multipart);
};
} // namespace hivedb::lake::s3::detail
