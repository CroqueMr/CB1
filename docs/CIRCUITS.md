# Engine and circuits

**CB1 2.5** is the engine for [LibreELEC × CB1 R2.3.1](https://github.com/CroqueMr/libreelec-CB1/releases/tag/R2.3.1).
Use the source format and the active circuit in Player Info to find its identifier.
Kodi displays the same legacy circuit name for Dolby Vision modes 4 and 6.

| Source | Playback circuit | Engine identifier |
| --- | --- | --- |
| Dolby Vision | Dolby Vision Reference | `CB1-DVDVR.1.2` |
| Dolby Vision | Dolby Vision Master Reference (YCbCr) | `CB1-DVDVMR.1.2` |
| Dolby Vision | Dolby Vision Master Reference (IPT-PQc2) | `CB1-DVDVMRI.1.3` |
| Dolby Vision | HDR10 Rendering | `CB1-DVHDR10B.1.1` |
| Dolby Vision | HDR10 LLDV Reference | `CB1-DVHDR10X.1.7` |
| Dolby Vision | Dolby Vision LLDV Reference | `CB1-DVLLDV.1.7` |
| Dolby Vision | HDR10+ Conversion | `CB1-DVHDR10P.1.1` |
| Dolby Vision | SDR Conversion | `CB1-DVSDR.1.0` |
| Dolby Vision | Dolby Vision Adaptive HDR Mapping (Legacy), mode 4 | `CB1-DVDVA.1.0` |
| Dolby Vision | Dolby Vision Adaptive HDR Mapping (Legacy), mode 6 | `CB1-DVDVAB.1.0` |
| HDR10 | Dolby Vision Rendering | `CB1-HDR10DVR.1.1` |
| HDR10 | Dolby Vision LLDV Rendering | `CB1-HDR10LLDV.1.3` |
| HDR10 | Dolby Vision Adaptive HDR Mapping (Legacy) | `CB1-HDR10DVA.1.1` |
| HDR10+ | Dolby Vision Rendering | `CB1-HDR10PDVR.1.1` |
| HDR10+ | Dolby Vision LLDV Rendering | `CB1-HDR10PLLDV.1.3` |
| HDR10 and HDR10+ | SDR Conversion | `CB1-HDR10SDR.1.0` |
| HLG | SDR Conversion | `CB1-HLGSDR.1.0` |
| HLG | Dolby Vision Rendering | `CB1-HLGDVR.1.1` |
| HLG | Dolby Vision LLDV Rendering | `CB1-HLGLLDV.1.3` |
| SDR | HDR10 Conversion | `CB1-SDRHDR10.1.0` |
| SDR | Dolby Vision Rendering | `CB1-SDRDVR.1.1` |
| SDR | Dolby Vision LLDV Rendering | `CB1-SDRLLDV.1.3` |

Identifiers are defined in [`src/cb1_circuit.c`](../src/cb1_circuit.c).
A circuit revision changes when its processing contract or rendered result changes.
Player UI and driver-only changes do not require a circuit revision.

## LLDV Reference

Both variants use the same player-led tone curve and creative trims. Version 1.7 corrects the L3 midtone response under compression.
**Dolby Vision LLDV Reference** reads the target from the display's Dolby Vision
EDID and signals low-latency Dolby Vision. **HDR10 LLDV Reference** uses the
configured peak, black floor and gamut and signals HDR10. In R2.3.0, Kodi can
send the HDR10 output in 10-bit or 12-bit YCbCr 4:2:2 when the HDMI chain
supports the chosen format at the active resolution and refresh rate.

## SDR to HDR10 and TV-led Dolby Vision

Both conversions decode the source matrix, range and transfer before mapping
linear color to BT.2020. Their shared fixed curve maps a neutral 90% BT.1886
signal to 203 cd/m². The highlight roll-up reaches 1000 cd/m² for HDR10 or
600 cd/m² for TV-led Dolby Vision at 109% input. Saturated colors retain their
linear RGB ratios when a channel reaches the ceiling. HDR10 reports the target
peak and leaves content-light measurements unspecified.

TV-led output uses fixed L1 guidance for SDR conversion: black, a 100 cd/m²
reference level and the 600 cd/m² ceiling. Picture statistics are still
measured across the source raster before scaling and GUI composition. L3
uses neutral offsets. The transport identifies the converted frame by stream, picture,
revision and timestamp. These circuits generate no creative trims.

## Rendering behaviour

Adaptive expands valid L1/L3
scene highlights without requiring creative trims. Resolved HDR L8 anchors take
priority over L2. Trims guide the expansion and remain in the output metadata;
they are not applied twice. Missing or invalid analysis retains the safety path.
The circuit protects blacks and uses the existing temporal slew limit.
It uses an FP16 reconstruction intermediate; the curve and metadata model retain
their existing precision.

Each mode owns one fixed rendering recipe. Reference and conversions retain their
qualified performance filters; Master retains its exact reconstruction. Optional
Master-to-Reference recovery is off by default. Transport, GUI and supported FEL
upscaling optimizations are automatic.

HDR10 Adaptive uses the same scene-guided expansion curve and temporal limit as DV Adaptive.
Predicted L1, adjusted by predicted L3, guides the curve without invented creative
trims. Output L1 follows that curve rather than instantaneous frame extrema.
The inference model and HDR10 Reference AI circuit are unchanged.

HDR10+ Dolby Vision Rendering preserves source pixels. Single-window MaxSCL and
weighted PQ percentiles provide descriptive statistics without GPU analysis when
usable. Missing statistics use explicitly labelled estimates; content minimum
is zero without image analysis. HDR10+ target
display luminance is not the source peak. Authored tone curves and saturation
adjustments are not translated or applied to pixels. Unsupported source metadata
does not reuse an earlier frame's RPU.

HDR10 Rendering, HDR10 LLDV Reference and Adaptive process the source-sized picture before final
enlargement. Reconstruction, creative guidance and intermediate precision follow
the circuit policy, not the input dimensions. Adaptive's final enlargement retains
the declared luminance envelope before GUI composition and transport packing.
Reference preserves admitted source-domain transport when fitting smaller or
cropped pictures. Master Reference and the Reference P5 recipe are unchanged.

Input-chroma recipes are shared by Intel and AMD. Intel ADL-N's validated scaler
cache and AMD's eligible presentation-edge rule remain independent backend
optimizations, not user-selectable quality variants.

The integration image has an independent release version and records the exact
CB1 source revision. Standard HDR10/SDR playback remains owned by the player.

[SDR and HLG contracts](SDR-HLG.md) define the independent BT.709 target,
complete DV reconstruction, reference HLG normalization and qualification limits.

[Master Reference](MASTER-REFERENCE.md) defines its admitted representations,
integer reconstruction and deterministic spatial contract. The saved FEL scaler
preference does not affect this circuit.
