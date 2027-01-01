![CB1 Engine — Dolby Vision Master Reference, HDR10+, LLDV and HDR to Dolby Vision](docs/images/cb1-engine-banner.svg)

# CB1 v2.6

<p>
  <a href="https://ko-fi.com/croquemr">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="docs/images/donate-cb1.svg">
      <img src="docs/images/donate-cb1-light.svg" alt="Donate to CB1 via Ko-fi" width="278" align="middle">
    </picture>
  </a>
</p>

CB1 reconstructs Dolby Vision pictures, converts between SDR and HDR formats
and prepares output metadata. The player links `dvbridge_core`, a C11 static
library, directly into its render path.

**CB1 2.6** powers [LibreELEC × CB1 R3.0.0](https://github.com/CroqueMr/libreelec-CB1).
[R2.3.0](https://github.com/CroqueMr/libreelec-CB1/releases/tag/R2.3.0) ships CB1 2.4 from [commit `ae84f13`](https://github.com/CroqueMr/CB1/tree/ae84f1361b85356af8ea18fb46f244723da0f602).
Player Info shows the engine version and a separate [version for the active circuit](docs/CIRCUITS.md).

## What's new in R3.0.0

Signal Analyzer samples the active source region for TV-led profiles, including Master Reference when the shader output dimensions are unavailable. Circuit version numbers remain independent of the engine version.

## Changes in R2.3.1

- **Dolby Vision LLDV Reference** and **HDR10 LLDV Reference** (1.7) correctly
  apply authored L3 midtone adjustments, including under highlight compression.
- Improved Profile 7 MEL/FEL playback and enhancement-layer admission.

## What's new in R2.3.0

- **Dolby Vision LLDV Reference** and **HDR10 LLDV Reference** (1.6) apply CMv4.0
  colour trims more accurately in shadows and saturated areas. Dark greys stay
  neutral. The tone curve is unchanged. The colour processing costs more GPU time.
- **HDR10 LLDV Reference** adds 10-bit YCbCr 4:2:2 alongside 12-bit 4:2:2.
  Kodi lists compatible formats under **HDMI formats by circuit**.
- **[Dolby Vision Profile 20](https://github.com/CroqueMr/libreelec-CB1/blob/R2.3.0/docs/cb1/3D.md#dolby-vision-profile-20)** supports playback in 2D and stereoscopic 3D.
- **[Video Analyzer](https://github.com/CroqueMr/libreelec-CB1/blob/R2.3.0/docs/cb1/RELEASE-R2.3.0.md#video-analyzer-in-kodi)** shows brightness and colour during playback. In Kodi, press **O** then **OK**.
  Switch views with **Left** and **Right**. With TV-led Dolby Vision, the display
  performs the final mapping, so the analyzer shows only the input.

## Dolby Vision profiles

| Profile | Support |
| --- | --- |
| 5 | Yes |
| 7 MEL | Yes |
| 7 FEL | Yes, including enhancement-layer reconstruction |
| 8.1 | Yes |
| 8.2 | Yes |
| 8.4 | Yes |
| 10 | Yes |
| 20.0 and 20.4 | One view in Dolby Vision TV-Led or LLDV (up to 30 fps for LLDV). Both views in stereoscopic 3D without Dolby Vision signalling. |
| 9, legacy profiles | No |

CM2.9 and CM4 metadata are supported. Profile support does not imply that every
source contains creative trims or that every output mode applies every field.
[Algorithms and metadata](docs/ALGORITHMS.md) explains the processing rules.

## Conversions

| Source | Mode | Output | Result |
| --- | --- | --- | --- |
| Dolby Vision | Dolby Vision Reference | Dolby Vision, TV-Led | Prioritize performance with small reconstruction differences and final TV mapping |
| Dolby Vision | Dolby Vision Master Reference | Dolby Vision, TV-Led | Reference reconstruction, aiming for bit-perfect playback within the supported contract |
| Dolby Vision | Dolby Vision Adaptive HDR Mapping (Legacy) | Dolby Vision, TV-Led | Metadata-guided highlight expansion to the display profile |
| Dolby Vision | HDR10 Rendering | HDR10 | Play Dolby Vision content in HDR10 without a manual TV profile |
| Dolby Vision | HDR10 LLDV Reference | HDR10 | Map to the selected peak, black floor and gamut with compatible L8 or L2 trims |
| Dolby Vision | Dolby Vision LLDV Reference | Dolby Vision, Low Latency | Use the display target from its Dolby Vision EDID |
| Dolby Vision | HDR10+ Conversion | HDR10+ | Reconstruct the source and generate frame-associated statistics and representable luminance guidance |
| HDR10 | Dolby Vision Rendering | Dolby Vision, TV-Led | Generate scene metadata without an enhancement grade |
| HDR10 | Dolby Vision Adaptive HDR Mapping (Legacy) | Dolby Vision, TV-Led | Adapt HDR10 highlights and colors to the display profile for Dolby Vision output |
| HDR10+ | Dolby Vision Rendering | Dolby Vision, TV-Led | Preserve source pixels; use compatible source statistics and labelled estimates when incomplete |
| Dolby Vision, HDR10, HDR10+ or plain HLG | SDR Conversion | SDR | Map to a BT.709 display target |
| Plain HLG | Dolby Vision Rendering | Dolby Vision, TV-Led | Normalize the HLG picture before conversion |
| SDR | HDR10 Conversion | HDR10 | Expand SDR luminance and convert to BT.2020 |
| SDR | Dolby Vision Rendering | Dolby Vision, TV-Led | Expand SDR luminance and generate fixed L1 guidance |
| SDR, HDR10, HDR10+ or plain HLG | Dolby Vision LLDV Rendering | Dolby Vision, Low Latency | Map the converted picture for player-led output |

See [rendering modes and algorithms](docs/ALGORITHMS.md) and the
[SDR and HLG contracts](docs/SDR-HLG.md).

Adaptive HDR Mapping requires a manual display profile. AI conversion uses the
included [CB1-L1L3 0.1 LightGBM model](models/l1l3/README.md).
Native HDR10, HLG and SDR remain the player's responsibility.
Native HDR10+ preserves the source picture and its authored dynamic metadata
through the player's supported output path. [HDR10+ processing](docs/HDR10PLUS.md).

Master Reference offers YCbCr or IPT-PQc2 output, with YCbCr selected by default.
Profile 5 keeps the shared direct IPT path in both Master variants. Reference uses
the dedicated, performance-oriented P5 IPT path.

## Dolby Vision output accuracy

[DMDreview independently measured](https://www.youtube.com/watch?v=-9wbVaEgMX8)
Dolby Vision Master Reference on LibreELEC × CB1 R1.0.0 Beta5 using the same
synthetic grayscale pattern on CB1, AM6B+ and Dune. On the CB1 route,
**97.78% of intensity samples and 99.96% of samples in each chroma component
matched the reference exactly**. The chart also shows the range of nonzero
differences in 12-bit code values.

[![DMDreview grayscale comparison: Dolby Vision Master Reference, AM6B+ and Dune](docs/images/dolby-vision-grayscale-comparison-studio.svg)](https://www.youtube.com/watch?v=-9wbVaEgMX8)

These results describe the tested TV-led path and build, not current-release
measurements or a claim about every circuit or display.
[Chart source and context](https://github.com/CroqueMr/libreelec-CB1#dolby-vision-output-accuracy).

## CB1 Studio profiles and dynamic tone mapping

In Kodi, open **Settings → Player → CB1 Profiles & Studio** to enable the
browser editor. Choose the profile route (SDR → SDR, SDR → HDR, HDR → SDR or
HDR → HDR) and a base mapping. Under **Circuit Profiles**, assign the profile
to the effective playback circuit. **Fixed** uses one profile. **By mastering
peak** selects one when playback starts. Live Edit previews changes on
compatible routes. The Onscreen browser preview is SDR.

Dynamic tone mapping (DTM) can continue adjusting the picture within the
selected profile. **CB1 Compression** and **Libplacebo Compression** fit
highlights to a target. HDR → HDR also offers **CB1 Expansion** and
**CB1 Adaptative HDR**. The renderer tracks scene brightness and uses the
profile's adaptation speed. Kodi can measure upcoming frames for compression
on eligible native HDR10 paths. See the [Studio guide](https://github.com/CroqueMr/libreelec-CB1/blob/main/docs/cb1/STUDIO.md)
and [look-ahead requirements](https://github.com/CroqueMr/libreelec-CB1/blob/main/docs/cb1/DTM-LOOKAHEAD.md).

## Documentation

- [Algorithms and metadata](docs/ALGORITHMS.md): pipeline, equations, ratios and coefficients.
- [Circuits](docs/CIRCUITS.md): independently versioned end-to-end paths.
- [Build](docs/BUILD.md) and [API](docs/API.md): dependencies and integration.
- [Licensing](docs/LICENSING.md): licenses and source attribution.

## Repository layout

| Path | Content |
| --- | --- |
| `src/` | Processing library and native API |
| `patches/` | Historical patches already represented in the source forks |
| `config/` | Pinned dependencies, source hashes and license manifests |
| `models/l1l3/` | LightGBM model, normalization and runtime contract |
| `tests/` | Regression and numerical controls |
| `tools/` | Source verification helpers |
| `docs/` | Technical and integration documentation |
| `LICENSES/` | Retained license texts and notices |

## Source ownership

| Repository | What to change | Starting points |
| --- | --- | --- |
| [CB1](src/) | Circuit identities, reconstruction, frame analysis, curve selection and output metadata | `src/cb1_circuit.c`, `src/dvbridge_render.c`, `src/dvbridge_policy.c` |
| [Kodi](https://github.com/CroqueMr/xbmc/tree/main) | Playback, timing, profile storage and assignments, native look-ahead and presentation | Under `xbmc/cores/VideoPlayer/` see `CB1ToneCurveLibrary.h`, `CB1ProfileRules.h` and `VideoRenderers/NativePeakLookahead.h` |
| [Studio in Kodi](https://github.com/CroqueMr/xbmc/tree/main/system/cb1-studio) | Browser editor, Live Edit and HTTP handlers | `system/cb1-studio/`, `xbmc/cores/VideoPlayer/CB1StudioLiveEdit.h`, `xbmc/network/httprequesthandler/HTTPStudioHandler.cpp` |
| [libplacebo](https://github.com/CroqueMr/libplacebo/tree/main) | GPU rendering, scene statistics and tone mapping functions | `src/include/libplacebo/cb1_processing.h`, `src/tone_mapping.c`, `src/shaders/colorspace.c` |
| [FFmpeg](https://github.com/CroqueMr/FFmpeg) | Demuxing and decoded Dolby Vision metadata | `libavcodec/dovi_rpudec.c`, `libavutil/dovi_meta.h` |
| [LibreELEC](https://github.com/CroqueMr/libreelec-CB1/tree/main) | Pin the matching archives, package the player and integrate device support | `packages/multimedia/cb1-engine/package.mk`, `packages/mediacenter/kodi/package.mk`, `projects/Generic/` |

The [dependency manifest](config/dependencies.json) identifies the exact
FFmpeg and libplacebo archives for this engine. See [Build](docs/BUILD.md)
for source and header checks.

## Integration limits

- Visible menus and heavy conversions can exceed the capacity of lower-powered GPUs.
- Adaptive HDR Mapping remains subject to visual refinement.
- Interface screenshots do not establish HDR/Dolby Vision HDMI output fidelity.

Check [hardware support](https://github.com/CroqueMr/libreelec-CB1/blob/main/docs/cb1/HARDWARE.md)
and the [R2.3.0 release notes](https://github.com/CroqueMr/libreelec-CB1/releases/tag/R2.3.0).
Include the CPU, GPU, display, connection chain and build version in
[playback reports](https://github.com/CroqueMr/libreelec-CB1/issues).

Test media and training datasets are excluded. No affiliation with or certification
by Dolby, Intel or AMD.
