# Build

Use Linux and CMake 3.22 or later. Download each fork archive from `source_url`
in [the dependency manifest](../config/dependencies.json) and check its SHA-256
against `archive_sha256` before extracting it. Build both forks as supplied.
The libplacebo archive incorporates all 14 patches recorded under
`overlay_provenance`. That record and the files under `patches/` document
source history. Applying them again would patch the same code twice.

Set `FFMPEG` and `LIBPLACEBO` to the extracted source directories. To check
the engine and the files listed under `modified_sources`, run

```sh
python3 tools/verify.py --ffmpeg-source "$FFMPEG" --libplacebo-source "$LIBPLACEBO"
```

Required dependencies: FFmpeg, libplacebo, GLESv2, EGL and libdrm. Headers and
libraries must come from the same modified build.

CB1 requires matched private processing ABI 10 and reference contract 1.
Set `PREFIX` to the installation prefix containing both forks.

```sh
python3 tools/verify.py --prefix "$PREFIX"
cmake -S . -B build -DCMAKE_PREFIX_PATH="$PREFIX"
cmake --build build -j2
```

Output: the `dvbridge_core` static library. The player links it and supplies its
graphics context and video resources.

## Source ownership

Use the [source map](../README.md#source-ownership) to choose the repository
for a change. When updating a fork, record the new revision, archive digest
and affected source hashes in the manifest. Link the LibreELEC package update
to the source change and pin the verified archive in the package recipe.

## Tests

Tests require the matching dependency sources and retained reference fixtures:

```sh
cmake -S . -B build-tests -DCMAKE_PREFIX_PATH="$PREFIX" \
  -DCB1_BUILD_TESTS=ON -DCB1_ENABLE_SANITIZERS=ON \
  -DCB1_FFMPEG_SOURCE="$FFMPEG" -DCB1_FFMPEG_STOCK_SOURCE="$STOCK_FFMPEG" \
  -DCB1_CUMULATIVE_SOURCE="$KODI" -DCB1_REFERENCE="$REFERENCE" \
  -DCB1_SOURCE_COMMIT="$CB1_COMMIT"
cmake --build build-tests -j2
ctest --test-dir build-tests --output-on-failure
```

These tests do not replace physical GPU/HDMI qualification. Retain and report
failing numerical controls.

## Optional AI conversion

`CB1_ENABLE_HDR10_AI=ON` uses the included `models/l1l3/` bundle and its native
contract. Install the pinned LightGBM C API and library recorded in
`config/hdr10-ai-dependencies.json`.

```sh
cmake -S . -B build-ai -DCMAKE_PREFIX_PATH="$PREFIX" -DCB1_ENABLE_HDR10_AI=ON
cmake --build build-ai -j2
```

The player loads `models/l1l3/data/` at runtime. LibreELEC installs it under
`/usr/share/cb1/l1l3/`. No Python runtime is used during playback.
Training and evaluation datasets are excluded.
