// Copyright (c) 2026 QuanuX
// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <hivedb/lake.hpp>
#include <unordered_set>

namespace hivedb::lake::detail {
// Fetch new manifest directories newest-first and authenticate each before
// proceeding. The derived parent pin must verify against the exact retained prefix.
using StageManifest = std::function<std::filesystem::path(std::uint64_t)>;
struct ManifestCache {
  Catalog catalog{};
  std::unordered_set<std::uint64_t> file_ids;
};
[[nodiscard]] Catalog inspect_extension(Pin target, const StageManifest &stage,
                                        std::uint64_t retained = 0, Session *local = nullptr);
// Consume a trusted prefix and extend its uniqueness index in place. The
// caller discards the entire working set on failure.
[[nodiscard]] Catalog inspect_extension(Pin target, const StageManifest &stage,
                                        ManifestCache &prior);
// These helpers take only complete, already-authenticated catalogs.
[[nodiscard]] std::size_t first_partition(const Catalog &catalog, Range range);
void restore_prefix(const std::filesystem::path &root, const Catalog &catalog, std::uint64_t count);
void scan_staged(const std::filesystem::path &root, const Catalog &catalog, Range range,
                 const TickVisitor &ticks, const RecordSnapshot::Visitor &records);
void verify_staged(const std::filesystem::path &dir, const Partition &part);
} // namespace hivedb::lake::detail
