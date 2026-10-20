# Geodepot-API: Hardened Consumer Runtime For The CityJSON Corpus

## Summary

`geodepot-api` is the lightweight consumer runtime for CityJSON corpus
releases. Consumer CI installs a prebuilt `geodepot-get` executable, runs one
`prepare` step against a pinned lock file, and reads an ordinary filesystem
tree of verified corpus cases. No C++ compilation, Python, GDAL, PROJ, or PDAL
is required in consumer CI.

The library surface already exists:

- `geodepot::prepare(const PrepareOptions&)` in
  `include/geodepot/geodepot.h`.
- `geodepot::ErrorCode` with codes `cli=2`, `missing=3`, `network=4`,
  `integrity=5`, `metadata=6`, `cache=7`.
- A hardened implementation in `src/geodepot/geodepot.cpp` covering HTTP(S)
  retrieval with timeouts, redirect limits, bounded retries, atomic
  temp-file-then-rename downloads, SHA-256 verification, safe extraction, and
  per-artifact POSIX `flock` locking.

This plan specifies the consumer contract, the remaining hardening and
portability work, the test rework, and the release workflow that ships static
`geodepot-get` binaries.

## Consumer Contract

### Lock File

The corpus release publishes `cityjson-corpus.lock`:

```json
{
  "version": "1.2.0",
  "remote": "https://data.3dgi.xyz/corpora/cityjson/releases/v1.2.0",
  "index_sha256": "…"
}
```

`prepare` reads the lock, treats `remote` as the release root, and expects the
Geodepot repository at `<remote>/.geodepot` with `index.geojson` and
`cases/<case-id>/payload.tar`. The index digest is mandatory: a remote index
that does not match `index_sha256` is an integrity failure, never a silent
update.

### Suites

`PrepareOptions::suite` selects one of the release suites defined in
`release.json`:

- `correctness`: checked-in conformance, invalid, and operation cases.
- `workloads`: generated workload cases.
- `all`: the union of both.

The suite is resolved from the release manifest; the tool never invents case
lists itself.

### CLI

```text
geodepot-get prepare --lock FILE --suite NAME --cache DIR [--offline]
```

- Prints exactly the prepared root path to stdout; all diagnostics go to
  stderr. Scripts capture stdout and use it directly.
- Exit codes come from `ErrorCode`:

| Code | Meaning |
|------|---------|
| 0 | Success |
| 2 | CLI usage error |
| 3 | Missing artifact or case |
| 4 | Network failure or offline-mode cache miss |
| 5 | Integrity or extraction failure |
| 6 | Invalid repository or lock metadata |
| 7 | Cache or locking failure |

### Cache Layout

```text
<cache>/<sha256(normalized-remote)>/<index_sha256>/
├── index.geojson
└── cases/<case-id>/payload/…
```

- Namespacing by remote identity and index digest means different remotes and
  different releases never collide, and a pinned digest always maps to one
  immutable cache entry.
- First run downloads and verifies the selected suite. Later runs reuse the
  verified cache without network access.
- Offline mode (`--offline`) performs no HTTP at all: a fully cached suite
  succeeds; any miss fails with `network` and a clear message naming the
  missing item.

## Hardened Retrieval Specification

The implementation in `src/geodepot/geodepot.cpp` must keep these properties,
and tests must pin them:

- HTTP(S) only; reject other schemes.
- At most 5 redirects; reject cross-scheme or credential-bearing redirects.
- 10-second connect timeout; abort transfers slower than 1 KiB/s after 30
  seconds; honor the index `archive_size` as a maximum download size.
- At most 3 download attempts per artifact; retry only connection failures,
  408, 429, and 5xx. Never retry after a hash mismatch.
- Download to a temporary file in the destination filesystem, validate size and
  SHA-256, then atomically rename. A partial or corrupt file is never visible
  at a final path.
- Per-artifact locks (`flock` on POSIX, `LockFileEx` on Windows) so parallel
  test processes cannot download or extract the same item concurrently.
- Safe extraction with libarchive: reject absolute paths, `..` traversal,
  escaping symlinks, hardlinks to outside targets, devices, and FIFOs; reject
  unexpected top-level members; enforce a maximum expanded size derived from
  the index `data_size` to prevent decompression bombs.
- Verify extracted content against the index `data_sha256` before the atomic
  move into the cache. The corpus and Geodepot share the directory digest
  definition: sorted UTF-8 relative POSIX paths, each prefixed by its
  eight-byte big-endian path length and followed by its eight-byte big-endian
  file size and file bytes.
- Validate HTTP status codes and surface useful errors including remote URL,
  case, artifact, and the failing check.

## Remaining Work

1. **Windows locking.** Replace the current POSIX-only no-op with
   `LockFileEx`-based per-artifact locking so concurrent Windows processes are
   actually serialized.
2. **Test rework.** The current tests (`tests/test_geodepot.cpp`,
   `tests/test_sandbox.cpp`) are thin. Extend them to cover:
   - Pinned index retrieval and rejection of a changed remote index.
   - Archive layout round trip including directory payloads.
   - Corruption: truncated archive, hash mismatch, unexpected archive member.
   - Traversal and symlink rejection during extraction.
   - Interrupted download leaves no final-path artifact and succeeds on retry.
   - Offline mode: cache hit succeeds, cache miss fails with `network`.
   - Two concurrent `prepare` invocations produce one valid cache entry.
   - Exit codes for each `ErrorCode` value.
3. **Release workflow.** Replace the stale `.github/workflows/release.yaml`
   (which still ships `geodepot-cmake/GeoDepot.cmake`) with a workflow that
   builds and publishes static `geodepot-get` binaries for:
   - Linux x86-64
   - Windows x86-64
   - macOS x86-64
   - macOS arm64

   Attach each binary and a SHA-256 checksum file to the GitHub release. Pin
   the toolchain and actions; do not resolve `latest`.
4. **Cross-platform CI.** Build and test on all four targets on every push and
   pull request, not only on release tags.
5. **README cleanup.** Remove references to the removed Python and CMake
   bindings; document `prepare`, the lock contract, the cache layout, offline
   mode, and the exit codes.
6. **Smoke test against a real release.** Once the corpus publishes its first
   Geodepot release, run `geodepot-get prepare --suite all` from an empty cache
   against the public immutable URL in CI as an acceptance test.

## Test Plan

- Adapt `tests/test_geodepot.cpp` and `tests/test_sandbox.cpp` rather than
  adding new test files.
- Build test fixtures with the updated Geodepot release tooling so the corpus
  payload contract (`<case-id>/payload` with directory data items) is exercised
  end to end.
- Keep unit tests hermetic: local fixture repository, no network. Cover the
  network paths with a loopback HTTP server or injected transport stub.
- The publication workflow's staged `prepare --suite all` run in
  `cityjson-corpus` is the required end-to-end acceptance test; this repository
  only needs the smoke test above.

## Out Of Scope

- Installers, code signing, and package-manager distribution.
- Cache pruning commands.
- Additional language bindings.
- Whole-repository prefetch beyond named suites.

## Assumptions

- The corpus release layout and lock contract are fixed by the synthesized
  corpus plan: `<release-root>/{release.json, cityjson-corpus.lock,
  .geodepot/{index.geojson, cases/<case-id>/payload.tar}}`.
- Geodepot's index provides `data_sha256`, `data_size`, `archive_sha256`, and
  `archive_size` for every data item, and both projects share the directory
  digest definition.
- Consumers pin immutable version URLs and index digests; `latest.json`-style
  mutable channels are never used in reproducible CI.
- Static binaries are acceptable for consumer CI; dynamic library distribution
  is not required.
