// Copyright (c) 2026 QuanuX
// SPDX-License-Identifier: AGPL-3.0-only
#include "../src/columnar/stage.hpp"
#include "../src/directory.hpp"
#include "lake_internal.hpp"
#include "s3_http.hpp"

#include <algorithm>
#include <blake3.h>
#include <charconv>
#include <exception>
#include <fstream>
#include <mutex>
#include <sys/file.h>
#include <sys/stat.h>
#include <thread>
#include <utility>

#ifdef HIVEDB_S3_FAULT_TEST
namespace hivedb::testing {
void s3_step(std::string_view);
#ifdef HIVEDB_S3_REMOTE_TEST
void s3_payload(std::uint64_t ordinal);
void s3_manifest(std::uint64_t version, const std::filesystem::path &downloaded);
#endif
} // namespace hivedb::testing
#endif

namespace hivedb::lake::s3 {
namespace {
namespace fs = std::filesystem;
using U = std::uint64_t;
using Path = fs::path;
constexpr U max_manifest = 1024;
constexpr std::string_view format = "HIVEDB-LAKE-S3/1\n";

void require(bool ok, Errc err, const char *why) {
  if (!ok)
    throw Error(err, why);
}
void check(Pin pin) {
  require(pin.version && pin.version <= 1'000'000 && pin.digest != Digest{}, Errc::invalid_input,
          "invalid S3 lake pin");
}
std::string dataset(std::string_view prefix) {
  require(!prefix.empty() && prefix.size() <= 512 && prefix.back() != '/', Errc::invalid_input,
          "invalid S3 lake prefix");
  for (auto rest = prefix; !rest.empty();) {
    const auto slash = rest.find('/');
    const auto name = rest.substr(0, slash);
    require(!name.empty() && name != "." && name != ".." &&
                name.find_first_not_of(
                    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") ==
                    name.npos,
            Errc::invalid_input, "invalid S3 lake prefix segment");
    if (slash == rest.npos)
      break;
    rest.remove_prefix(slash + 1);
  }
  return std::string(prefix) + "/v1/";
}
void valid_range(Range range) {
  require(range.first && range.first <= range.last, Errc::invalid_input, "invalid arrival range");
}
struct Publisher {
  int fd;
  explicit Publisher(const Path &root) : fd(filesystem_detail::open_directory(root)) {
    while (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
      if (errno == EINTR)
        continue;
      const auto code = errno == EWOULDBLOCK ? Errc::busy : Errc::io;
      ::close(fd);
      throw Error(code, "cannot lock lake publisher");
    }
  }
  Publisher(const Publisher &) = delete;
  ~Publisher() { ::close(fd); }
};

// Count only canonical numeric slots. A gap, downgrade or sparse local
// history must not turn an update into an implicit repair or rollback.
U prefix_length(const Path &root, Pin target) {
  U count = 0, highest = 0;
  for (const auto &item : fs::directory_iterator(root)) {
    const auto leaf = item.path().filename().string();
    if (leaf.find_first_not_of("0123456789") != std::string::npos)
      continue;
    U ordinal{};
    const auto result = std::from_chars(leaf.data(), leaf.data() + leaf.size(), ordinal);
    require(result.ec == std::errc{} && ordinal && ordinal <= target.version &&
                leaf == std::to_string(ordinal) && fs::is_directory(item.symlink_status()),
            Errc::conflict, "invalid lake version or sync downgrade");
    ++count;
    highest = std::max(highest, ordinal);
  }
  require(count == highest, Errc::conflict, "missing local version in sync prefix");
  return highest;
}

struct Scratch {
  Path path;
  Scratch() {
    auto pattern = (fs::temp_directory_path() / "hive-s3-XXXXXXXX").string();
    require(::mkdtemp(pattern.data()), Errc::io, "cannot create private transfer directory");
    path = pattern;
  }
  ~Scratch() {
    std::error_code ignored;
    fs::remove_all(path, ignored);
  }
};
void sync_file(const Path &path, bool dir = false) {
  const auto fd = dir ? filesystem_detail::open_directory(path)
                      : ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  require(fd >= 0, Errc::io, "cannot open staged S3 file for sync");
  int rc;
  do {
    rc = ::fsync(fd);
  } while (rc && errno == EINTR);
  const int closed = ::close(fd);
  require(!rc && !closed, Errc::io, "cannot sync staged S3 file");
}
std::string small(const Path &file) {
  const auto n = fs::file_size(file);
  require(n && n <= max_manifest, Errc::corrupt, "invalid manifest length");
  std::string s(n, '\0');
  std::ifstream in(file, std::ios::binary);
  require(bool(in.read(s.data(), static_cast<std::streamsize>(n))), Errc::io,
          "cannot read manifest");
  return s;
}
// Freeze the version bytes before the first service write. A lengthy transfer
// must never commit a manifest different from the independently supplied pin.
std::string pinned_bytes(const Path &source, Pin pin) {
  const auto bytes = small(source);
  blake3_hasher hash;
  blake3_hasher_init(&hash);
  blake3_hasher_update(&hash, bytes.data(), bytes.size());
  Digest digest;
  blake3_hasher_finalize(&hash, digest.data(), digest.size());
  require(digest == pin.digest, Errc::stale_head, "manifest differs from requested pin");
  return bytes;
}
std::string freeze(const Path &source, const Path &staged, Pin pin) {
  const auto bytes = pinned_bytes(source, pin);
  std::ofstream out(staged, std::ios::binary);
  out << bytes;
  out.close();
  require(bool(out), Errc::io, "cannot stage pinned manifest");
  return bytes;
}
void matches(const Path &file, const Partition &p) {
  std::ifstream in(file, std::ios::binary);
  require(in && fs::file_size(file) == p.bytes, Errc::corrupt, "S3 object length differs");
  blake3_hasher hash;
  blake3_hasher_init(&hash);
  std::array<char, 65536> buf;
  for (U left = p.bytes; left;) {
    const auto n = std::min<U>(left, buf.size());
    require(bool(in.read(buf.data(), static_cast<std::streamsize>(n))), Errc::io,
            "short S3 readback");
    blake3_hasher_update(&hash, buf.data(), n);
    left -= n;
  }
  Digest digest;
  blake3_hasher_finalize(&hash, digest.data(), digest.size());
  require(digest == p.digest, Errc::corrupt, "S3 payload differs from local manifest");
}
} // namespace

struct Store::Impl {
  const std::string base;
  detail::Http http;
  const U max_parallel_gets;
  Path current;
  std::unique_ptr<Session> session;
  bool conditional = false;
  ReadStats reads{};
  U cache_limit{};
  using History = lake::detail::ManifestCache;
  History cached;
  const pid_t owner_pid = ::getpid();
  bool delivering = false;

  void check_idle() const {
    require(owner_pid == ::getpid(), Errc::invalid_input, "cannot reuse S3 store after fork");
    require(!delivering, Errc::busy, "cannot reenter S3 store from a visitor");
  }

  // Move evidence out before touching the service. Only a successful
  // operation can put it back, and callbacks cannot invalidate its iterators.
  History begin_read() {
    check_idle();
    reads = {};
    return std::exchange(cached, History{});
  }

  Session &local(const Path &path) {
    if (!session || current != path) {
      session = std::make_unique<Session>(path);
      current = path;
    }
    return *session;
  }

  explicit Impl(const Config &cfg)
      : base(dataset(cfg.prefix)), http(cfg), max_parallel_gets(cfg.max_parallel_gets) {}
  std::string manifest(U v) const { return base + "versions/" + std::to_string(v) + "/manifest"; }
  std::string object(const Partition &p) const {
    return base + "objects/" + hex(p.digest) + ".parquet";
  }

  void qualify(const Path &work) {
    if (conditional)
      return;
    // Probe with the same harmless marker twice. Never attempt a publication
    // when a server silently ignores the no-replace header.
    const auto key = base + "format";
    const auto marker = work / "marker";
    std::ofstream out(marker, std::ios::binary);
    out << format;
    out.close();
    require(bool(out), Errc::io, "cannot stage S3 format marker");
    if (http.put(key, marker, false))
      require(!http.put(key, marker, false), Errc::unsupported_feature,
              "S3 endpoint ignored conditional create");
    http.get(key, work / "format", format.size());
    require(small(work / "format") == format, Errc::conflict, "S3 dataset format differs");
    conditional = true;
  }

  void metadata(U version, const Path &file) {
    http.get(manifest(version), file, max_manifest);
    ++reads.manifests;
    reads.manifest_bytes += fs::file_size(file);
#ifdef HIVEDB_S3_REMOTE_TEST
    testing::s3_manifest(version, file);
#endif
  }

  // One cursor over contiguous, authenticated partitions. Only the HTTP
  // transfers run concurrently. Each easy handle streams to its own stage.
  // All workers have joined before verification, callbacks or publication.
  template <class Directory>
  void retrieve(const Catalog &catalog, U first, U end, Directory directory) {
    if (first == end)
      return;
    const auto get = [&](U i) {
      const auto &part = catalog.partitions[i];
      const Path file = directory(i) / "part.parquet";
#ifdef HIVEDB_S3_REMOTE_TEST
      testing::s3_payload(i + 1);
#endif
      http.get(object(part), file, part.bytes);
      return fs::file_size(file);
    };
    const U count = std::min(max_parallel_gets, end - first);
    if (count == 1) {
      reads.peak_parallel_gets = 1;
      for (auto i = first; i < end; ++i) {
        reads.payload_bytes += get(i);
        ++reads.objects;
      }
      return;
    }

    std::mutex mutex;
    U next = first, active = 0;
    std::exception_ptr failure;
    const auto worker = [&] {
      for (;;) {
        U i;
        {
          std::lock_guard lock(mutex);
          if (failure || next == end)
            return;
          i = next++;
          reads.peak_parallel_gets = std::max(reads.peak_parallel_gets, ++active);
        }
        try {
          const auto size = get(i);
          std::lock_guard lock(mutex);
          --active;
          reads.payload_bytes += size;
          ++reads.objects;
        } catch (...) {
          std::lock_guard lock(mutex);
          --active;
          if (!failure)
            failure = std::current_exception();
          return;
        }
      }
    };
    // Count the caller as one worker. If a thread cannot be started, stop
    // assigning work and drain every outstanding request before unwinding.
    std::vector<std::thread> threads;
    threads.reserve(count - 1);
    try {
      for (U i = 1; i < count; ++i)
        threads.emplace_back(worker);
      worker();
    } catch (...) {
      std::lock_guard lock(mutex);
      if (!failure)
        failure = std::current_exception();
    }
    for (auto &thread : threads)
      thread.join();
    if (failure)
      std::rethrow_exception(failure);
  }

  static void persist(const Path &dir, bool downloaded, bool manifest_synced = false) {
    if (!manifest_synced)
      sync_file(dir / "manifest");
    if (downloaded)
      sync_file(dir / "part.parquet");
    sync_file(dir, true);
  }

  enum class Read { verify, restore, subset, scan };
  Catalog inspect(const Path &dir, Pin pin, History *prior) {
    const auto stage = [&](U i) {
      const Path d = dir / std::to_string(i);
      require(!::mkdir(d.c_str(), 0700), Errc::io, "cannot create version directory");
      metadata(i, d / "manifest");
      return d;
    };
    if (!prior || pin.version > cache_limit)
      return lake::detail::inspect_extension(pin, stage);
    if (pin.version < prior->catalog.pin.version)
      *prior = {};
    const U retained = prior->catalog.pin.version;

    if (pin.version == retained) {
      // Never satisfy a scan (even an empty one) from memory alone.
      (void)pinned_bytes(stage(pin.version) / "manifest", pin);
      require(prior->catalog.pin == pin, Errc::stale_head, "different pin at cached version");
      reads.manifest_hits = retained - 1;
      return std::move(prior->catalog);
    }
    // inspect_extension authenticates the suffix and compares its exact
    // parent pin to prior before checking continuity and file IDs.
    auto next = lake::detail::inspect_extension(pin, stage, *prior);
    reads.manifest_hits = retained;
    return next;
  }

  Catalog download(const Path &dir, Pin pin, Read mode, Range range = {},
                   std::optional<Capture> expected = {}, History *prior = nullptr) {
    check(pin);
    valid_range(range);
    auto catalog = inspect(dir, pin, prior);
    require(!expected || catalog.partitions.front().kind == *expected, Errc::invalid_input,
            "wrong remote projection");
    require(mode != Read::subset || range.first <= catalog.partitions.back().last,
            Errc::invalid_input, "empty remote selection");
    const bool durable = mode == Read::restore || mode == Read::subset;
    if (mode == Read::subset && reads.manifest_hits)
      lake::detail::restore_prefix(dir, catalog, reads.manifest_hits);
    const U first = lake::detail::first_partition(catalog, range);
    const U end = std::upper_bound(catalog.partitions.begin(), catalog.partitions.end(), range.last,
                                   [](U last, const Partition &p) { return last < p.first; }) -
                  catalog.partitions.begin();
    const auto hits = reads.manifest_hits;
    retrieve(catalog, first, end, [&](U i) {
      const Path d = dir / std::to_string(i + 1);
      if (mode == Read::scan && i < hits)
        require(!::mkdir(d.c_str(), 0700), Errc::io, "cannot stage selected partition");
      return d;
    });
    // scan_staged preflights the complete selection before any visitor runs.
    if (mode == Read::scan)
      return catalog;
    for (U i = 0; i < catalog.partitions.size(); ++i) {
      const auto d = dir / std::to_string(i + 1);
      const bool selected = i >= first && i < end;
      if (selected)
        lake::detail::verify_staged(d, catalog.partitions[i]);
      if (durable)
        persist(d, selected, i < hits);
    }
    if (durable)
      sync_file(dir, true);
    return catalog;
  }

  void scan(Pin pin, Range range, const TickVisitor &ticks,
            const RecordSnapshot::Visitor &records) {
    auto prior = begin_read();
    require(ticks || records, Errc::invalid_input, "missing lake visitor");
    const Scratch scratch;
    auto catalog = download(scratch.path, pin, Read::scan, range,
                            ticks ? Capture::ticks : Capture::records, &prior);
    struct Delivery {
      bool &active;
      ~Delivery() { active = false; }
    } delivery{delivering};
    delivering = true;
    lake::detail::scan_staged(scratch.path, catalog, range, ticks, records);
    if (pin.version <= cache_limit) {
      prior.catalog = std::move(catalog);
      cached = std::move(prior);
    }
  }

  Catalog materialize(const Path &destination, Pin pin, Read mode, Range range = {}) {
    auto prior = begin_read();
    check(pin);
    valid_range(range);
    // Check every ancestor before Stage creates its first private sibling.
    const auto parent = destination.has_parent_path() ? destination.parent_path() : Path(".");
    ::close(filesystem_detail::open_directory(parent));
    columnar::detail::Stage stage(destination);
    require(!::mkdir(stage.path().c_str(), 0700), Errc::io, "cannot stage restored lake");
    auto catalog =
        download(stage.path(), pin, mode, range, {}, mode == Read::subset ? &prior : nullptr);
    if (mode == Read::subset && pin.version <= cache_limit) {
      // Copy for the caller before publishing. An allocation failure must
      // not leave a visible destination or a partially populated cache.
      auto result = catalog;
      stage.publish();
      prior.catalog = std::move(catalog);
      cached = std::move(prior);
      return result;
    }
    stage.publish();
    return catalog;
  }

  Catalog synchronize(const Path &local_dir, Pin target) {
    check_idle();
    reads = {};
    check(target);
    const Publisher lock(local_dir);
    const auto root = fs::absolute(local_dir);
    const U retained = prefix_length(root, target);
    auto &owner = local(root);
    if (retained == target.version) {
      // Even when no payloads are needed, confirm remote access and bind
      // the service's current copy of the requested version to the pin.
      const Scratch scratch;
      const auto file = scratch.path / "manifest";
      metadata(target.version, file);
      (void)pinned_bytes(file, target);
      auto catalog = owner.verify(target);
      reads.reused = retained;
      sync_file(root, true); // reconcile a lost post-rename acknowledgement
      return catalog;
    }

    // Stage the suffix on the destination filesystem. Every manifest and
    // object passes verification before the first new version can appear.
    using Stage = columnar::detail::Stage;
    std::vector<std::unique_ptr<Stage>> pending;
    auto catalog = lake::detail::inspect_extension(
        target,
        [&](U version) {
          auto &stage =
              pending.emplace_back(std::make_unique<Stage>(root / std::to_string(version)));
          require(!::mkdir(stage->path().c_str(), 0700), Errc::io, "cannot create sync stage");
          metadata(version, stage->path() / "manifest");
          return stage->path();
        },
        retained, &owner);
    reads.reused = retained;
    retrieve(catalog, retained, target.version, [&](U i) {
      // Stages were created in reverse version order during authentication.
      return pending[target.version - i - 1]->path();
    });
    U i = retained;
    for (auto it = pending.rbegin(); it != pending.rend(); ++it) {
      const auto &dir = (*it)->path();
      const auto &p = catalog.partitions[i++];
      lake::detail::verify_staged(dir, p);
      persist(dir, true);
    }
#ifdef HIVEDB_S3_FAULT_TEST
    testing::s3_step("sync_prepared");
#endif
    // Ascending exclusive renames preserve a complete contiguous prefix
    // even after an interruption. Retry authenticates that prefix again.
    for (auto it = pending.rbegin(); it != pending.rend(); ++it) {
      (*it)->publish();
#ifdef HIVEDB_S3_FAULT_TEST
      testing::s3_step("sync_published");
#endif
    }
    return catalog;
  }
};

Store::Store(const Config &config) : impl_(std::make_unique<Impl>(config)) {}
Store::~Store() = default;

Transfer Store::push(const Path &local, Pin pin) {
  auto &s = *impl_;
  s.check_idle();
  s.reads = {};
  check(pin);
  const auto path = fs::absolute(local);
  const auto catalog = s.local(path).verify(pin);
  const auto &p = catalog.partitions.back();
  const auto dir = path / std::to_string(pin.version);
  const auto slot = s.manifest(pin.version);
  const auto key = s.object(p);
  const Scratch scratch;
  const auto &work = scratch.path;
  const auto frozen = work / "pinned";
  const auto canonical = freeze(dir / "manifest", frozen, pin);
  s.qualify(work);
  if (pin.version > 1) {
    s.http.get(s.manifest(pin.version - 1), work / "parent", max_manifest);
    require(small(work / "parent") == small(path / std::to_string(pin.version - 1) / "manifest"),
            Errc::conflict, "S3 parent differs");
  }
  const auto occupied = s.http.fetch(slot, work / "stored", max_manifest);
  if (occupied)
    require(small(work / "stored") == canonical, Errc::conflict, "S3 version already occupied");
  else
    require(!s.http.fetch(s.manifest(pin.version + 1), work / "next", max_manifest), Errc::conflict,
            "S3 version missing below a successor");

  // Retry after a lost reply or a completed upload with no manifest. Reuse
  // only exact bytes. A published version with a missing object is damage.
  const auto readback = work / "payload";
  if (!s.http.fetch(key, readback, p.bytes)) {
    require(!occupied, Errc::corrupt, "published S3 partition missing");
    (void)s.http.put(key, dir / "part.parquet", true);
    s.http.get(key, readback, p.bytes);
  }
  matches(readback, p);
  if (occupied)
    return {pin, p.bytes, false};

  // The conditional manifest create is the only commit point. A competing
  // writer may leave an unused immutable payload, never a mixed version.
#ifdef HIVEDB_S3_FAULT_TEST
  testing::s3_step("uploaded");
#endif
  const bool created = s.http.put(slot, frozen, false);
#ifdef HIVEDB_S3_FAULT_TEST
  testing::s3_step("committed");
#endif
  s.http.get(slot, work / "published", max_manifest);
  require(small(work / "published") == canonical, Errc::conflict, "S3 publication conflict");
  return {pin, p.bytes, created};
}
Catalog Store::verify(Pin pin) {
  (void)impl_->begin_read();
  const Scratch scratch;
  return impl_->download(scratch.path, pin, Impl::Read::verify);
}
Catalog Store::pull(const Path &destination, Pin pin) {
  return impl_->materialize(destination, pin, Impl::Read::restore);
}
Catalog Store::fetch(const Path &destination, Pin pin, Range range) {
  return impl_->materialize(destination, pin, Impl::Read::subset, range);
}
Catalog Store::sync(const Path &local, Pin pin) { return impl_->synchronize(local, pin); }
void Store::set_manifest_cache_limit(U entries) {
  impl_->check_idle();
  impl_->cache_limit = entries;
  impl_->cached = {};
}
void Store::scan_ticks(Pin pin, const TickVisitor &visit, Range range) {
  impl_->scan(pin, range, visit, {});
}
void Store::scan_records(Pin pin, const RecordSnapshot::Visitor &visit, Range range) {
  impl_->scan(pin, range, {}, visit);
}
ReadStats Store::stats() const { return impl_->reads; }
} // namespace hivedb::lake::s3
