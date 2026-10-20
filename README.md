# Geodepot API

Geodepot helps to organize data into test cases, share them, and provide
integration to some of the test frameworks for ease of use.

This repository contains the consumer runtime for accessing a Geodepot
repository from tests and CI:

- `geodepot::prepare(const PrepareOptions&)` in
  `include/geodepot/geodepot.h` — a hardened C++20 library for retrieving and
  verifying corpus releases.
- `geodepot-get` — a small command line tool that wraps `prepare` for use in
  scripts and CI pipelines.

With the [Geodepot command line tool](https://github.com/3DBAG/geodepot) it is
possible to create and manage a Geodepot repository. This repository is solely
meant for accessing the data in an existing repository.

## Documentation

https://innovation.3dbag.nl/geodepot

## Usage

```text
geodepot-get prepare --lock FILE --suite NAME --cache DIR [--offline]
```

- Prints exactly the prepared root path to stdout; all diagnostics go to
  stderr. Scripts capture stdout and use it directly.
- `--lock FILE` points at a corpus lock file such as
  `cityjson-corpus.lock`:

  ```json
  {
    "version": "1.2.0",
    "remote": "https://data.3dgi.xyz/corpora/cityjson/releases/v1.2.0",
    "index_sha256": "…"
  }
  ```

  `remote` is treated as the release root; the Geodepot repository is expected
  at `<remote>/.geodepot` with `index.geojson` and
  `cases/<case-id>/payload.tar`. The index digest is mandatory: a remote index
  that does not match `index_sha256` is an integrity failure, never a silent
  update.

- `--suite NAME` selects one of the release suites defined in `release.json`
  (for the CityJSON corpus: `correctness`, `workloads`, or `all`). The suite
  is resolved from the release manifest; the tool never invents case lists
  itself.

- `--cache DIR` selects the cache directory:

  ```text
  <cache>/<sha256(normalized-remote)>/<index_sha256>/
  ├── index.geojson
  └── cases/<case-id>/payload/…
  ```

  Namespacing by remote identity and index digest means different remotes and
  different releases never collide, and a pinned digest always maps to one
  immutable cache entry. The first run downloads and verifies the selected
  suite; later runs reuse the verified cache without network access.

- `--offline` performs no HTTP at all: a fully cached suite succeeds; any
  miss fails with exit code 4 and a clear message naming the missing item.

### Exit codes

| Code | Meaning |
|------|---------|
| 0 | Success |
| 2 | CLI usage error |
| 3 | Missing artifact or case |
| 4 | Network failure or offline-mode cache miss |
| 5 | Integrity or extraction failure |
| 6 | Invalid repository or lock metadata |
| 7 | Cache or locking failure |

### Example

```shell
curl -fsSL https://data.3dgi.xyz/corpora/cityjson/releases/v1.2.0/cityjson-corpus.lock -o corpus.lock
root="$(geodepot-get prepare --lock corpus.lock --suite all --cache cache)"
```

## Prebuilt binaries

Static `geodepot-get` binaries for Linux x86-64, Windows x86-64, macOS x86-64,
and macOS arm64 are attached to every [GitHub
release](https://github.com/3DBAG/geodepot-api/releases), together with a
`SHA256SUMS` file. Consumer CI installs the binary for its platform and runs
one `prepare` step; no C++ compilation, Python, GDAL, PROJ, or PDAL is
required.

## Building from source

Requires CMake 3.20+, a C++20 compiler, and [just](https://just.systems/)
for the convenience recipes. Dependencies (CURL, OpenSSL, nlohmann_json,
LibArchive) are found with `find_package`; missing ones are fetched with CPM.
On Windows, or for fully static builds, use
[vcpkg](https://vcpkg.io) manifest mode (`vcpkg.json`):

```shell
cmake --preset windows-release-static   # or: dev, release
cmake --build --preset dev
just test
```

## Testing

- Hermetic Catch2 unit tests with a local fixture repository, no network:

  ```shell
  just test-unit
  ```

- Docker-backed remote integration test against a real Geodepot server
  (requires the sibling `geodepot` producer repository):

  ```shell
  just test-integration
  ```

- CI builds and tests all four release targets on every push and pull request,
  and a weekly smoke test runs `prepare --suite all` from an empty cache
  against the public corpus release.

## Security properties

- HTTP(S) only; redirects are limited and cross-scheme or credential-bearing
  redirects are rejected.
- Bounded connect timeouts, transfer-speed floors, download-size limits, and
  retry counts; never retried after a hash mismatch.
- Downloads go to a temporary file, are verified by size and SHA-256, and are
  then atomically renamed; a partial or corrupt file is never visible at a
  final path.
- Safe extraction with libarchive: absolute paths, `..` traversal, escaping
  symlinks, outside hardlinks, devices, and FIFOs are rejected, as are
  decompression bombs beyond the index-declared data size.
- Extracted content is verified against the index `data_sha256` before the
  atomic move into the cache.
- Per-artifact locks (`flock` on POSIX, `LockFileEx` on Windows) so parallel
  processes cannot download or extract the same item concurrently.

## 3DBAG organisation

This software is part of the 3DBAG project. For more information visit the
[3DBAG organisation](https://github.com/3DBAG).
