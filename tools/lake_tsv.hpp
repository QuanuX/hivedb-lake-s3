// Copyright (c) 2026 QuanuX
// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <hivedb/lake.hpp>
#include <iostream>

namespace hivedb::lake::tsv {
inline void tick(std::uint64_t seq, const Row &r) {
  std::cout << seq << '\t' << r.arrival_seq << '\t' << r.ingress_ns << '\t' << r.exchange_ns << '\t'
            << r.value << '\n';
}
inline void record(std::uint64_t seq, const Record &r) {
  std::cout << seq << '\t' << (r.kind == RecordKind::fix ? "fix" : "wide") << '\t' << r.ingress_ns
            << '\t';
  if (r.exchange_ns)
    std::cout << *r.exchange_ns;
  std::cout << '\t';
  constexpr auto digits = "0123456789abcdef";
  for (char byte : r.payload) {
    const auto c = static_cast<unsigned char>(byte);
    std::cout << digits[c >> 4] << digits[c & 15];
  }
  std::cout << '\n';
}
} // namespace hivedb::lake::tsv
