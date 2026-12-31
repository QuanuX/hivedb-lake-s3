// Copyright (c) 2026 QuanuX
// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <hivedb/lake.hpp>
#include <memory>
#include <string>

namespace hivedb::lake::s3 {
struct Config {
  std::string endpoint, region, bucket, prefix, access_key, secret_key, session_token;
  std::uint64_t part_bytes = 16ULL << 20;
  std::uint32_t max_parallel_gets = 1; // 1..16 concurrent Parquet downloads per read
};

// Successful response bodies for the last read operation. Byte counts omit
// request headers, signing and TLS. Reused files were verified locally.
struct ReadStats {
  std::uint64_t manifests{}, manifest_bytes{}, objects{}, payload_bytes{}, reused{};
  std::uint64_t manifest_hits{};      // previously authenticated links used without a GET
  std::uint64_t peak_parallel_gets{}; // maximum simultaneous payload tasks, zero on a no-op
};

struct Transfer {
  Pin pin;
  std::uint64_t bytes; // one verified Parquet object, excluding manifests and protocol traffic
  bool created;        // this call won the version slot
};

// One explicit, trusted, path-style S3 endpoint and immutable dataset prefix.
// Supply versions in order. Each push validates the local pin, checks the
// preceding remote manifest and transfers only the selected version.
// Use one caller in one process. Do not reenter a Store from its visitors.
// A Store keeps a local lake::Session. Discard it for an uncached local read.
class Store {
public:
  explicit Store(const Config &config);
  ~Store();
  Store(const Store &) = delete;
  Store &operator=(const Store &) = delete;
  [[nodiscard]] Transfer push(const std::filesystem::path &local, Pin pin);
  // Authenticate and decode the complete remote history through pin.
  [[nodiscard]] Catalog verify(Pin pin);
  // As above, then publish a complete local lake to a new destination.
  [[nodiscard]] Catalog pull(const std::filesystem::path &destination, Pin pin);
  // Extend an existing private directory (possibly empty). Never replace a
  // version. A retry can resume from the last complete published partition.
  [[nodiscard]] Catalog sync(const std::filesystem::path &local, Pin pin);
  // Opt in to reusing one authenticated catalog for fetch and scans on this
  // Store. Setting the limit clears the cache. Zero (default) disables reuse.
  // Larger histories bypass the cache. Each query still downloads the head
  // and selected payloads. Use verify() for live checks of historical objects.
  void set_manifest_cache_limit(std::uint64_t entries);
  // Materialize a new offline view with the entire catalog and only the
  // whole Parquet files intersecting the inclusive arrival range.
  [[nodiscard]] Catalog fetch(const std::filesystem::path &destination, Pin pin, Range range);
  // Authenticate all manifest links, retrieve intersecting partitions and
  // deliver just the selected arrivals. Record payloads are borrowed.
  void scan_ticks(Pin pin, const TickVisitor &visit, Range range = {});
  void scan_records(Pin pin, const RecordSnapshot::Visitor &visit, Range range = {});
  [[nodiscard]] ReadStats stats() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
} // namespace hivedb::lake::s3
