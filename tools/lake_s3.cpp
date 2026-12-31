// Copyright (c) 2026 QuanuX
// SPDX-License-Identifier: AGPL-3.0-only
#include "lake_tsv.hpp"
#include <charconv>
#include <cstdlib>
#include <hivedb/lake_s3.hpp>
#include <iostream>

namespace {
using namespace hivedb;
using namespace hivedb::lake;
using namespace std::string_view_literals;
constexpr auto help =
    "hive-lake-s3 push LOCAL VERSION PIN_HEX\n"
    "hive-lake-s3 pull NEW_LOCAL VERSION PIN_HEX\n"
    "hive-lake-s3 verify VERSION PIN_HEX\n"
    "hive-lake-s3 sync EXISTING_DIR VERSION PIN_HEX\n"
    "hive-lake-s3 fetch NEW_DIR VERSION PIN_HEX FIRST LAST\n"
    "hive-lake-s3 scan ticks|records VERSION PIN_HEX FIRST LAST\n"
    "FIRST and LAST are inclusive global arrivals. Fetch keeps every manifest and\n"
    "whole intersecting partitions. Scan writes only matching rows as TSV.\n"
    "Set HIVEDB_S3_ENDPOINT, HIVEDB_S3_REGION, HIVEDB_S3_BUCKET, HIVEDB_S3_PREFIX,\n"
    "HIVEDB_S3_ACCESS_KEY_ID and HIVEDB_S3_SECRET_ACCESS_KEY. Optional HIVEDB_S3_SESSION_TOKEN.\n"
    "Optional HIVEDB_S3_MAX_PARALLEL_GETS limits concurrent Parquet downloads (1-16, default 1).\n";

std::uint64_t number(std::string_view text) {
  std::uint64_t value{};
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size() || !value)
    throw Error(Errc::invalid_input, "expected a positive decimal number");
  return value;
}

void print_stats(const s3::ReadStats &stats) {
  std::cout << " manifests=" << stats.manifests << " manifest_bytes=" << stats.manifest_bytes
            << " objects=" << stats.objects << " payload_bytes=" << stats.payload_bytes
            << " reused=" << stats.reused;
}

std::string env(const char *key) {
  if (const auto *s = std::getenv(key))
    return s;
  return {};
}
} // namespace
int main(int argc, char **argv) try {
  if (argc == 2 && argv[1] == "--help"sv) {
    std::cout << help;
    return 0;
  }
  const bool push = argc == 5 && argv[1] == "push"sv;
  const bool pull = argc == 5 && argv[1] == "pull"sv;
  const bool verify = argc == 4 && argv[1] == "verify"sv;
  const bool sync = argc == 5 && argv[1] == "sync"sv;
  const bool fetch = argc == 7 && argv[1] == "fetch"sv;
  const bool scan = argc == 7 && argv[1] == "scan"sv;
  if (!push && !pull && !verify && !sync && !fetch && !scan) {
    std::cerr << help;
    return 2;
  }
  const auto index = verify ? 2 : 3;
  const Pin pin{number(argv[index]), parse_digest(argv[index + 1])};
  const auto range = fetch || scan ? Range{number(argv[5]), number(argv[6])} : Range{};
  if (range.first > range.last)
    throw Error(Errc::invalid_input, "invalid arrival range");
  if (scan && argv[2] != "ticks"sv && argv[2] != "records"sv)
    throw Error(Errc::invalid_input, "expected ticks or records");
  s3::Config config{env("HIVEDB_S3_ENDPOINT"),      env("HIVEDB_S3_REGION"),
                    env("HIVEDB_S3_BUCKET"),        env("HIVEDB_S3_PREFIX"),
                    env("HIVEDB_S3_ACCESS_KEY_ID"), env("HIVEDB_S3_SECRET_ACCESS_KEY"),
                    env("HIVEDB_S3_SESSION_TOKEN")};
  if (const auto *text = std::getenv("HIVEDB_S3_MAX_PARALLEL_GETS")) {
    const auto count = number(text);
    if (count > 16)
      throw Error(Errc::invalid_input, "expected at most 16 concurrent S3 downloads");
    config.max_parallel_gets = static_cast<std::uint32_t>(count);
  }
  s3::Store store(config);
  if (scan) {
    if (argv[2] == "ticks"sv)
      store.scan_ticks(pin, tsv::tick, range);
    else
      store.scan_records(pin, tsv::record, range);
    return std::cout.flush() ? 0 : 1;
  }
  if (push) {
    const auto report = store.push(argv[2], pin);
    std::cout << "created=" << report.created << " bytes=" << report.bytes;
  } else if (fetch) {
    (void)store.fetch(argv[2], pin, range);
    const auto stats = store.stats();
    std::cout << "selected_files=" << stats.objects;
    print_stats(stats);
  } else {
    const auto catalog = sync   ? store.sync(argv[2], pin)
                         : pull ? store.pull(argv[2], pin)
                                : store.verify(pin);
    std::cout << "partitions=" << catalog.partitions.size()
              << " rows=" << catalog.partitions.back().last;
    if (sync)
      print_stats(store.stats());
  }
  std::cout << " version=" << pin.version << " pin=" << hex(pin.digest) << '\n';
  return std::cout.flush() ? 0 : 1;
} catch (const std::exception &e) {
  std::cerr << "hive-lake-s3: " << e.what() << '\n';
  return 1;
}
