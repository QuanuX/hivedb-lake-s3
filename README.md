<div align="center">
  <a href="https://quanux.org/HiveDB"><img src="assets/hivedb-hero-terminal.svg" width="100%" alt="QuanuX HiveDB · S3 storage · Read selected arrivals from a remote lake."></a>
  <img src="assets/hivedb-pillars-matrix.svg" width="100%" alt="Selection · 1,001–1,250 · 250 arrival positions → Fetch · Whole partitions · Only intersecting objects → Scan · Matching rows · Stream results as TSV">
  <img src="assets/hivedb-formal-specs.svg" width="100%" alt="HiveDBLakeS3 · HiveDB::lake_s3 · CMake 3.31+   /   POSIX">
</div>

<div align="center">

# QuanuX HiveDB · S3 storage

**How much of an archive must an investigator fetch?**

[Worked example](#worked-example) · [Install](#rolling-install) · [Build from source](#build-from-source) · [HiveDB core](https://github.com/QuanuX/HiveDB) · [Downloads](https://quanux.org/HiveDB#install)

</div>

Select a lake version and an inclusive range before downloading. A scan returns the requested rows. A fetch retains the manifests and whole intersecting Parquet partitions for offline work. Bound concurrent downloads to fit the client and object store.

## Worked example

For a trusted version covering at least 1,250 arrivals, compare a remote scan with an offline selection. Here `4` limits concurrent Parquet downloads. The default is one and the supported range is 1–16.

```sh
work=$(mktemp -d)
export HIVEDB_S3_MAX_PARALLEL_GETS=4
hive-lake-s3 scan ticks "$version" "$pin" 1001 1250 > "$work/range.tsv"
hive-lake-s3 fetch "$work/selection" "$version" "$pin" 1001 1250
```

[Storage API](plugins/include/hivedb/lake_s3.hpp) · [Connection settings](tools/lake_s3.cpp)

Set `HIVEDB_S3_ENDPOINT` to an HTTPS origin. The installed library and CLI require a verified certificate and TLS 1.2 or later. Configure `HIVEDB_S3_REGION`, `HIVEDB_S3_BUCKET` and `HIVEDB_S3_PREFIX`. Inject `HIVEDB_S3_ACCESS_KEY_ID`, `HIVEDB_S3_SECRET_ACCESS_KEY` and any `HIVEDB_S3_SESSION_TOKEN` through the environment. Keep the version and digest independently. A partial fetch only covers the selected partitions.

Use a stable, trusted directory for local transfers. Supply a path without parent traversal or symlink components. The S3 sync lock opens each directory component relative to its parent.

## Rolling install

This selection builds **HiveDBLakeS3 0.2.0** in the HiveDB rolling distribution. The RC4 bundle pairs the 0.2.0 extensions with the 0.1.0 native SDK. On Linux or macOS, provide CMake 3.31+, a C++26 toolchain and the [prerequisites below](#build-from-source).

```sh
conda create -n hivedb --override-channels -c QuanuX/label/rolling hivedb
conda activate hivedb
hive-plugins install --plugin lake_s3
export PATH="$CONDA_PREFIX/opt/hivedb/0.2.0rc4/bin:$PATH"
```

The installer includes HiveDB dependencies. Supply external development libraries separately. Use the paths printed by the installer if your prefix or release changes. To select this frozen beta in a fresh environment, use `-c QuanuX/label/beta hivedb=0.2.0rc4` in place of the rolling channel and package above.

## Build from source

This component requires HiveDBLake 0.2.0 EXACT CONFIG, Threads, CURL 8.5, OpenSSL 3 COMPONENTS Crypto, LibXml2, POSIX. Use `prerequisites` for the installed prefixes separated by semicolons and `prefix` for a new installation directory.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$prefix" -DCMAKE_PREFIX_PATH="$prerequisites"
cmake --build build --parallel
cmake --install build
```

Import the installed target in a project with an existing `review` executable.

```cmake
find_package(HiveDBLakeS3 0.2.0 EXACT CONFIG REQUIRED)
target_link_libraries(review PRIVATE HiveDB::lake_s3)
```

Keep this prefix separate from earlier combined HiveDBPlugins installations. Use a consistent core mode and compatible toolchain across linked packages.

## Local transport fixture

For a disposable HTTP server, configure a separate build with `-DHIVEDB_S3_BUILD_LOOPBACK_TEST=ON`. Build the `hive-lake-s3-loopback` and `loopback-policy` targets. Run `ctest --test-dir build -R s3_loopback_policy` to check the endpoint rules without making network requests.

The test CLI lives under `build/loopback/hive-lake-s3`. It accepts only numeric IPv4 loopback with an explicit port. Use disposable signing credentials and leave the session token unset. The fixture and its library stay out of the installation.

## Ownership and license

**Copyright © 2026 QuanuX.** QuanuX develops and maintains HiveDB and does not accept outside contributions.

QuanuX licenses this component under the [GNU Affero General Public License, version 3 only](LICENSE) (`AGPL-3.0-only`). See [NOTICE](NOTICE) for attribution.
