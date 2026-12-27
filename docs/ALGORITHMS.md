# Algorithms and metadata

This reference describes the CB1 processing contracts listed in [CIRCUITS.md](CIRCUITS.md). Equations describe the implemented processing
contract, not a certified reproduction of Dolby's proprietary display mapper.

## Pipeline and ownership

1. The player decodes and supplies GPU images, frame identity and FFmpeg metadata.
2. CB1 reconstructs the source, including matched applicable FEL residuals.
3. The selected circuit processes pixels, metadata, or both.
4. The player presents the result through the validated HDR10 or DV driver path.

Audio, subtitles, demuxing and playback timing remain player-owned. Metadata is
bound to stream, picture, policy revision and timestamp. Preparing a candidate
is not presentation: the corresponding state is committed after submission
through the presentation transaction. Seeks and mode changes invalidate stale
work rather than reusing metadata from a different picture.

## Variables and units

| Symbol | Meaning |
| --- | --- |
| `P(L)` | Normalized ST 2084 PQ value for luminance `L` in nits |
| `E(q)` | PQ EOTF returning nits from normalized PQ |
| `q` | A 12-bit metadata value, 0 to 4095 |
| `T` | Manual display-reference peak in nits |
| `M` | Source reference: DV source-max PQ decoded to nits, or HDR10 mastering maximum for AI Adaptive; not measured scene maximum |
| `S` | Scene-dependent strength multiplier |
| `Y` | Luminance in the current working gamut |
| `w` | Bounded interpolation weight between compatible anchors |
| `clamp(x)` | Clamp to the interval 0 to 1 |
| `H(x)` | Smoothstep polynomial `x*x*(3 - 2*x)` after clamping |

`H(a,b,x)` below means `H(clamp((x-a)/(b-a)))`. Unless specified otherwise,
`round` means nearest integer with positive half-way values rounded upward;
`round_even` uses ties-to-even. Code words and normalized PQ are distinct.

ST 2084 uses `m1=2610/16384`, `m2=2523/32`, `c1=3424/4096`,
`c2=2413/128`, `c3=2392/128`:

```text
p = (L / 10000)^m1
P(L) = ((c1 + c2*p) / (1 + c3*p))^m2
metadata code = round(4095 * P(L))
v = q^(1/m2)
E(q) = 10000 * (max(v-c1,0)/(c2-c3*v))^(1/m1)
```

Runtime float arithmetic and final integer quantization are separate stages.
libplacebo's linear working unit is 203 nits; this is a unit conversion, not a
display peak or an output brightness cap.

## Metadata use

| Metadata | Dolby Vision Reference | HDR10 conversion | Authored Dolby Vision Adaptive HDR Mapping |
| --- | --- | --- | --- |
| RPU reconstruction data | Reconstruct source pixels | Reconstruct before conversion | Same reconstruction as Reference |
| L1 min/max/average | Transport | Maximum/average guide scene mapping; minimum validated and retained | Guide expansion; transform authored scene descriptors through the applied curve |
| L3 offsets | Transport | Valid maximum/average offsets guide scene mapping | Fold once; emit neutral offsets when the block is present |
| L2 CM2.9 trims | Transport | HDR10 LLDV Reference applies compatible primary controls | Guide luminance retention and color protection |
| L5 active area | Transport and mask borders | Preserve active-area geometry | Output geometry; full-raster signalling while overlays are visible |
| L6 HDR mastering | Transport | Source reference and static HDR descriptors | Retained if present; not relabelled as measured output |
| L8 CM4 trims | Transport | Applicable pointwise HDR controls; L2 compatibility otherwise | Guide luminance retention and color protection |
| L9 mastering primaries | Transport | Resolve indices 0–8 and validated signed xy (255) on the same grid, including white | Retained; no output signal-gamut override |
| L10 target descriptions | Transport | Resolve eligible HDR trim targets | Resolve source anchors; retained if present |

Raw and parsed CM4 fields must agree. Optional-field presence follows the raw
block length, not whether the value is nonzero. Unknown targets are not assigned
invented peak, black-level or transfer values. Duplicate or inconsistent data
is not presented as valid processing.

L1-only authored DV does not acquire fabricated L2/L8 trims. The selected Adaptive
path can expand it using neutral trim retention. Missing usable scene analysis
still preserves the source image/metadata pair; missing optional creative trims
alone does not disable reconstruction or expansion.

## Dolby Vision Reference

**Purpose.** Play Dolby Vision on a TV-led display with full applicable FEL reconstruction and less GPU work than Master Reference.

BL samples are reshaped using the RPU's piecewise polynomial or MMR mapping.
For applicable Profile 7 FEL, the timestamp-matched EL contributes the decoded
residual before color reconstruction. The LINEAR_DZ code-space residual uses:

```text
residual = 0                                      if rr == 0
residual = sign(rr) * ((abs(rr)-0.5)*scale+threshold) / 2^denom
```

The source YCC transform, offsets and linear color transform then reconstruct
the image. Applicable FEL is not treated as optional BL-only success.
MEL does not contribute a full enhancement residual.

The reconstructed image and display-management metadata are packed into the
DV HDMI transport. RGB8 is the byte container, not a reduction of the video to
ordinary 8-bit SDR. Scanout must preserve the packed bytes; color transforms,
range changes and dithering cannot be applied to that container as ordinary RGB.
The TV performs final TV-Led display mapping.

## Dolby Vision to HDR10 Rendering

**Purpose.** Play Dolby Vision on an HDR10 display. Reconstruct the source and adapt its brightness using the mastering information and scene metadata.

HDR10 Rendering reconstructs the source, then uses libplacebo's spline tone mapper and
perceptual gamut mapper. Valid L1 maximum/average values guide scene processing;
otherwise the mapper uses static HDR descriptors. The reference derives from
valid source mastering metadata, not a manual TV peak.

Inverse tone mapping is disabled. A dim scene is not forced to reach the
mastering peak. The output is BT.2020/PQ with player-managed HDR10 signaling.
Source MaxCLL/MaxFALL are not relabeled as measured output statistics.

### Fixed libplacebo policy

| Parameter group | Values |
| --- | --- |
| Gamut | Perceptual; colorimetric gamma 1.8; soft-clip knee 0.70; desaturation 0.35; deadzone 0.30; strength 0.80 |
| Tone knee | Adaptation 0.4; minimum 0.1; maximum 0.8; default 0.4; offset 1.0 |
| Tone shape | Slope tuning 1.5; slope offset 0.2; spline contrast 0.5; exposure 1.0 |
| LUTs | Tone 256 entries; gamut 48 x 32 x 256; contrast smoothness 3.5 |

These are rendering coefficients, not user calibration measurements.

<a id="dolby-vision-to-lldv-reference--hdr10-output"></a>

## Dolby Vision to HDR10 LLDV Reference

**Purpose.** Render Dolby Vision for a manually calibrated HDR10 screen using its configured peak, black level and gamut.

The frame-owned plan binds reconstruction, source descriptors, explicit tone
mapping, target gamut, compatible L2 controls and HDR10 signaling. Required FEL
must be paired; source metadata remains immutable.

For uncropped, one-to-one FEL pictures with supported enhancement grids, both
player-led outputs reconstruct the authored codes before linear decoding.
HDR10 keeps its own target, trim selection and single mapping stage. Its
4:2:2 packer receives BT.2020 PQ and skips the linear-to-PQ conversion.
Both outputs filter R′−G′ and B′−G′ at the same 1–2–1 phase before deriving
Cb and Cr. Equal components give zero chroma exactly. Center luma around
half PQ and add integer range offsets after rounding at the selected depth.
Disable L2 excludes L2 from either plan without suppressing authored L8.

A legal 4:2:0 edge can produce nonlinear components outside the PQ signal
domain after chroma reconstruction and the source matrix. Bound each of these
components to [0, 1] before the source EOTF on both player-led outputs.
The [PQ input domain in BT.2100, Table 4](https://www.itu.int/dms_pubrec/itu-r/rec/bt/R-REC-BT.2100-3-202502-I%21%21PDF-E.pdf#page=6)
applies to the reconstructed signal. Linear working RGB and intermediate
PQ operations retain their existing headroom.

A Studio point curve grades display light after the creative trims and
before the remaining profile processing. For a capped target, locate the
knots on the fixed ST 2094-10 response and interpolate output luminance
directly between adjacent knots in linear light. This preserves a flat
segment and the first step above its knee. The first and last authored
outputs bound the adjusted luminance, with the physical floor and peak
applied. A lower authored white remains lower. An unresolvable profile
fails the frame without disabling the output hook for a subsequent edit.

Peak `T` (50–10000 nits), black floor `B` and gamut are independent from other
circuits' TV profiles. Black presets are OLED 0, LCD/Mini-LED 0.005 and projector
0.05 nit, or a custom 0–0.5 nit value. Presets estimate black; they do not measure it.
Disable the TV's additional dynamic tone mapping when using this player-led mapping.

### Tone and creative controls

Both player-led outputs resolve the authored CM 4.0 minimum, maximum and
average once in PQ12. Each L3 word contributes
`(word - 2048) * 4095 / 2048` to its L1 statistic. Bound the mean by the
resolved endpoints before rounding. After L8 Clip, cap the pivot at the
adjusted scene maximum. The same pivot drives compression and L8 Mid
Contrast. Equivalent encodings of the same scene select the same LUT.
A synthetic carrier, an isolated trim or compatibility L2 does not opt a
legacy analysis into CM 4.0 adaptation.

For compression, normalize input and output linear light from the same
display floor B to the scene and display peaks S and T. The ST 2094-10
rational is `f(x) = a*x / (1 + (a - 1)*x)`. A knee determines a by the
ratio of its output and input odds, where `odds(x) = x / (1 - x)`.

CB1 selects this coefficient using the resolved mean. Let t be the ratio
of mean PQ to scene peak PQ. The automatic knees at minimum, default d
and maximum h provide three log coefficients. The low and default values
can be out of order. Average those two in log space to get M, and keep the
high value H as the shoulder anchor. With `L = log((S-B)/(T-B))` use

```text
s = min(L-M, H, M-H)
z = clamp((t-d)/(h-d), 0, 1)
log(a) = M - s*(t-d) + (H-M+s*(h-d))*z^3*(4-3*z)
```

If the anchors do not satisfy `L > M > H > 0` and `h > d`, use
`log(a) = (1-t)*L`. The adaptation stays ordered beyond the knee window.
A higher mean cannot lift the base curve. Both endpoints remain fixed.
At a fixed mean, increasing S must also preserve midtone order. For each
compressed PQ12 peak up to S, compute the physical black tangent
`G = a*(T-B)/(S-B)`. Use the lowest G through the current peak and recover
`a = G*(S-B)/(T-B)` for that peak. This preserves the rational and its
endpoints even where the unconstrained tangent would increase.
For a raised display black, the default knee can leave its upper bound
as the target increases. At each source peak, take the larger physical
gain at the target and at that transition before applying the envelope
over source peaks. Use the transition only below the target, with a
minimum target of 50 nits.
Only the CPU evaluator uses double precision for these PQ conversions.
Scenes within the target retain the native clip path.

In compression, let `u = PQ(S)`, `v = PQ(T)` and `b = PQ(B)`. The normalized
shadow shift in the lowest quarter of the LUT is proportional to
`(1-v/u)*max(0, PQ(scene_min)-b)/(u-b)`. This reaches its maximum at
`u = v + sqrt(v*(v-b))`. Hold that strength at larger peaks. The shift is
limited to half the affected span and vanishes as compression disappears.
Missing/unusable L1 uses static descriptors from the same frame.
Malformed or contradictory metadata is rejected.

The native ST2094-10 curve compresses when the scene exceeds `T`; otherwise native
clip avoids inverse expansion. Both use the display-adapted range `PQ(B)..PQ(T)`.
FP32 tone LUTs have 1024 entries for compression or 4096 for shaped clip.
Unshaped clip with matching bounds preserves neutral linear light directly
within the display limits. Under unshaped ST 2094-10 compression, compare
neutral input light with the source ceiling before restoring the display
peak. An input at the lower display peak still goes through compression.
The physical black floor is independent of the gamut LUT's signal minimum.
Both player-led outputs use the same analytic
ST 2084 encoder, with the 203-nit normalization in the log domain. The
Dolby Vision transport uses the same peak scale for normalization and
packing. This keeps fractional FEL values intact until code rounding.

Compatible L2 anchors bracket `T` and interpolate by PQ distance. With no upper
anchor the existing resolver can use a neutral mastering anchor. With no usable
L2, base mapping remains active. The three primary words shape the tone LUT:

```text
s = (c0-2048)/2048; o = (c1-2048)/2048; g = (c2-2048)/2048
x = (q-PQ(B))/(PQ(T)-PQ(B))
F(x) = x + x*x*(1-x)*(1-x) * (o*(1-x) + s*x - 4*g*x*(1-x))
q_out = PQ(B) + (PQ(T)-PQ(B))*F(x)
```

This signed curve fixes both endpoints and their unit tangents. Neutral controls
bypass it; no linear RGB SOP remains. Chroma uses bounded linear target-gamut RGB
and that gamut's luminance weights. Zero channels/luminance are guarded.

Both player-led routes use libplacebo’s relative colorimetric gamut mapping to
preserve separation of bright saturated patches. Compatible HDR L8 pointwise
controls supersede L2. A matching HDR gamut takes priority. When no exact gamut matches,
both transports can use an anchor from the other wide gamut (P3-D65 or
BT.2020). The anchor identifies the grade. Evaluate its colour controls and
headroom on the full pixel in the display gamut. Clipping to a narrower
grading gamut before applying the trim can reverse its chroma response.
A validated L10 can identify the grading primaries and PQ bounds
without declaring a transfer. Both player-led outputs use the indexed
primaries when all eight explicit signed coordinates, including white,
match an L10 index (0 to 2) on the 32767 grid. This keeps equivalent
descriptions independent of their order and leaves the RPU intact.
If no eligible HDR target remains, a single custom target may match the
display at VSVDB v1/v2 precision. Its six RGB coordinates must round to
the reported 1/256 grid values. White must still match at L10 precision.
At the same PQ peak, this grade occupies the display position on the
colour axis. At other peaks the original L10 coordinates still determine
its projection. Unknown targets, conflicting trims or multiple candidate
matches disable this fallback.
Explicit non-PQ transfers remain excluded. L8 Highlight Clipping moves the effective L1/L3 scene
maximum by the signed clip word in PQ12 before the tone LUT is generated.
The adjusted maximum keeps one code above the effective scene minimum
where possible and never exceeds 4095. The player retains the original scene analysis. An invalid
scene leaves the fallback mapping alone.

L8 Mid Contrast uses the signed derivative change (word - 2048) / 4096.
Interpolate that value between anchors. In source PQ, measure the signed
distance d from the bounded scene pivot. Let r be the distance from the
average to the scene minimum on the dark side or to the adjusted scene
maximum on the bright side. Inside that interval add
`bias * d * (1 - abs(d)/r)^2` to the mapped PQ sample before SOP.
Moving the pivot moves this contrast adjustment across the picture.
The correction and its derivative vanish at either bound. If a pair of LUT
samples would reverse order, limit the overall contrast to the largest
non-reversing strength. The scene interval belongs to the LUT cache key,
even when two scenes fit the display and use the same identity mapper.
A mean on either boundary keeps the nonempty side of the contrast curve.
With Mid alone, neutral samples on the black and white plateaus retain
the physical display bounds. Compression reaches white at the input
peak, while Clip reaches it at the display peak. For a positive display
floor, profiles starting at or below it preserve the floor. A higher
first point remains in effect.
Only missing scene analysis uses the half-light fallback. A measured zero
and an absent mean therefore require distinct cache entries.

For L8 SOP, let x be normalized output PQ after contrast. Apply the words as
`v = (slope * x + offset - 2048) / 2048` and
`y = max(v, 0) ^ (power / 2048)` with zero preserved for nonpositive v.
For brightening, h = x(1-x)/2 protects black and the display ceiling.
For dimming, h = x/2 protects shadows without forcing the peak to white.
The transform is exact up to |y - x| = h. Beyond h, the displacement
magnitude becomes `h * (2 - h / |y - x|)`. A coupled lift already carries
its own slope compensation. The shoulders are a CB1 output policy.
All these operations share one LUT. The remaining
player-led colour controls use the full linear RGB pixel in display primaries.
The grading primaries identify the selected trim. Compatibility L2 uses
the original L1 scene statistics without reapplying L3 offsets. On CM4, a
signed L3 average beyond valid PQ endpoints saturates at the nearest endpoint.
A measured L1 average of zero remains distinct from missing scene analysis. A player-led L3 maximum above full scale
saturates at 4095 before the average is bounded. A maximum within half a
code below black rounds to zero with or without a neutral L8. Crossed
endpoints retain the L1 fallback. Both outputs report L3 when its effective
controls affect the curve, including the mean inside the generic ST knee
window. A change fully absorbed by a clamp does not count on its own.
For a decoded CM4 scene (L254 mode 0, version 2 or 3) with valid L3 and
no L8, both player-led outputs retain the analysis and skip compatibility
L2 including spatial detail. Appended carrier defaults keep the source
L2 behavior. An unresolved L8 still follows the compatibility path.

CB1 interpolates luminance controls between eligible targets in PQ. Above
the highest eligible trim the other endpoint is neutral at the mastering
peak, if higher. Adding an unrelated 100-nit home reference cannot change
the weight of a lower HDR anchor already selected. An exact HDR
match wins. The SDR transfer, secondary vectors and reference spatial detail
are excluded from the HDR display curve.

For player-led L8 Chroma Weight and Saturation Gain, project each eligible
HDR target, the reported display and the master separately. Transform the
red primary at its peak through the white-normalized LMS matrix and PQ.
For `a = L' - M'` and `b = S' - M'`, use
`Ct = (6610a + 7003b) / 8192` and `Cp = (35866a - 1086b) / 8192`.
The interpolation coordinate is
`X = |PQ(peak) - (L' + M')/2| + |Ct| + |Cp|`.

Include the home reference even when it is the only eligible trim. The
neutral master uses L9 primaries, with P3-D65 as a fallback for this point
only. An explicit grade at the same primaries and peak PQ code replaces
the controls at this same position, using the decoded master PQ for both
representations. Other presets use their nominal peaks. Preserve exact
target matches across PQ rounding. BT.709 and unavailable projections
keep the PQ fallback.

A preset leaves the target minimum unspecified. A matching L10 with an
explicit minimum and identical HDR controls represents the same grade.
Keep its nominal preset position once. Conflicting explicit minima or
HDR controls at the same rank and peak disqualify that group.
For distinct targets at exactly equal X, prefer the closer gamut match,
then the smaller target ID. This is a deterministic CB1 choice. Any
nonzero separation retains its ordinary interpolation order.

Blend the signed controls between points bracketing the display on X,
holding the nearest endpoint outside the interval. Use
`((1 - w) * (lo - 2048) + w * (hi - 2048)) / 4096` for each control.
An implicit mastering endpoint contributes 2048. Equal and opposite trims
cancel at the midpoint on the selected axis.

For Chroma Weight `u` and Saturation Gain `v`, measure `S = hypot(Ct, Cp)` from the decoded source
pixel before tone mapping, using the source container primaries. Apply the
result in display IPT after tone mapping. Use `t = u * S`, scale I by `1 + 4t` and
the two opponent components by `g(S) * (1 + 3t)`.

Keep the authored master for anchor selection. For the native player-led
curve, measure the red primary radius `R` in the mastering gamut (P3-D65 if
unspecified) at the effective scene peak after L1, L3 and L8 Clip. Missing
or unusable analysis falls back to the source peak. Measure the display
radius `D` at its target peak. Both radii use the same Ct/Cp coordinates.

Project that scene red onto the tone mapper's intensity axis,
`I = 0.4 L' + 0.4 M' + 0.2 S'`, and sample its native PQ LUT at `I` to get
`J`. This includes the native shadow, slope, offset, power and midpoint
controls before user corrections. With `F(x) = 1 - (1 - x)^3`, the ceiling
is `L = (D / R) * F(I) / F(J)`. Unshaped matching PQ peaks keep unity
compensation. A black scene or a zero mapped intensity leaves the gain
uncapped. If Studio replaces the base curve, keep the master radius and
`L = D / R` so bypassed native adjustments cannot influence the result.
For `w = min(S / R, 1)^3` and `G = 1 + v`, the relative gain is
`g(S) = mix(G, min(G, L), w) / mix(1, min(1, L), w)`.

The shader interpolates the numerator difference before adding unity.
Apply the resulting change in LMS to the original RGB. This preserves a
zero channel at unity and a small nonzero response under a weak trim.

This normalizes the trim against the neutral response on the same display.
It preserves unity at zero trim, limits increases near a saturated primary
and lets a wider display retain available colour headroom. It models the
radial shape independently of the proprietary intensity curve. No display
or hue correction factors enter the calculation. The colour-dependent
factors follow the second stage of equations 12–17 in the
[public display management model](https://patents.google.com/patent/US20220164931A1/en).
The player uses its own gamut selection, PQ curve and peak protection.
The neutral axis bypasses these colour adjustments.

For negative weights, limit `t` to at least `-1/8`, where intensity along
a ray of constant S/I would start to reverse. For positive weights, let M
be the highest display component, including any larger value from Saturation
Gain alone. At the peak, positive weight has no remaining headroom.
With `h = max(0, (PQ(peak) - PQ(M)) / (4 * PQ(M)))`, retain the linear
adjustment up to `h/2`. Above that, probe the trim at `h`, independently of
the requested weight. A weak channel approaching zero in that probe
calls for the conservative shoulder `h * (1 - h/(4t))`.

Otherwise reserve the differential between the intensity and opponent
slopes (4 minus 3) across the mapped LMS-PQ span `D = max(q) - min(q)`.
For `m = (PQ(peak) - PQ(M)) / (4 * PQ(M) + D)`, keep the requested weight
through `3m/4`, then use `m * (1 - m/(16t - 8m))`. The two pieces meet
with unit slope and approach the budget without a hard knee.
Blend the two **weights** before reconstructing RGB. With SG-only colour
`B` and probe `E`, use the smoothstep of the smallest channel ratio
`min(B, E) / max(B, width)` over [0,1] as the share of the later shoulder.
With `e = M/8192`, use `width = max(e, sqrt(e * mean(abs(B - E))))`
to keep the blend stable when the probe travels far and grazes zero.
Only blend the positive excess over the conservative weight. Otherwise
a weak channel regaining headroom can pull the highlight response down.

Evaluate signed weight and saturation together before testing the lower
RGB faces. A negative weight may bring an oversaturated pixel back into
gamut. For a negative component in the requested display RGB vector D,
let B be the nonnegative input RGB scaled by
`EOTF(I * (1 + 4t)) / EOTF(I)` (unity for saturation alone).
For negative t, contract B toward the neutral at the requested intensity
by the same fraction `-3t` as the opponent contraction. This keeps the
anchor from undoing a negative trim at a vanishing component. Intersect
the segment from D towards B with the lower faces. For delta = B - D,
take the largest `-D[i] / max(delta[i], s)` over negative channels.
Apply this one fraction to all channels and bound residual negative
values at zero. For grazing intersections, s is the geometric mean of
the mean absolute displacement and the cancellation threshold
`max(abs(B), abs(D)) / 8192` across all components. This bounds the
movement as a channel crosses zero even when it started at zero.
Searching for the largest admissible radius at fixed IPT hue instead
can jump between disconnected intervals.

If the resulting vector V exceeds the display peak P, release the linked
channel reductions toward the pre-trim colour A bounded to [0,P]. For
`d = A - V`, use the largest `(V[i] - P) / max(-d[i], s)` over channels
above P, with the same grazing rule using A and V. Call this fraction f.
Return `min(P, V + f * max(d, 0))`. With a flat peak, a falling secondary
component can otherwise reverse luminance. Pulling the colour toward a
neutral of equal luminance would bleach saturated highlights.

The offline CM4 reference keeps its original intensity-dependent exponent.

The player reports an applied trim family only for non-neutral controls that
reach the selected stages. Player-led L8 coverage records active controls after interpolation
and clipping. A field that was present but neutral stays preserved. In particular, L2 Chroma Weight enters the saturation power term
and is inactive at neutral saturation. A neutral CM4 decision still excludes
compatibility L2. During compression, a signed HDR L8 or eligible [L2 detail trim](CREATIVE-MAPPING.md#l2-detail-resolution)
changes local highlight contrast on the finished film, before output coding
and overlays. Its common RGB gain is limited by the nearest four pixels'
per-channel range and the target peak. Exact zero, uniform areas and untrimmed
frames keep the original response. An explicit replacement of the principal
tone curve leaves the native L3 floor and L2/L8 tone controls inactive, including
Tone Detail, Mid Contrast and Highlight Clipping. L8 Chroma Weight and
Saturation Gain can still affect the mapped colours. These are CB1
rendering policies; their pixel response has not been qualified against Dolby
CM4. These routes preserve secondary SDR trims without applying them.

### Output

Kodi's native spatial scaling and final BT.2020/PQ carrier remain in place,
without a second scene tone map. The movie ceiling is rounded down to the accepted
integer output grid before GUI composition; it does not cap GUI brightness.
L5 bands retain nominal black. HDR10 metadata describes the virtual target
peak/black/gamut, not measured MaxCLL/MaxFALL; unknown content light levels are zero.
A target above the source does not automatically brighten the entire film.

This is an open player-led mapping, not the proprietary Dolby content mapper or
a claim of certified LLDV equivalence. The R2.3.0 implementation is in
`src/cb1_hdr10_expert.c` and the matched libplacebo tone-LUT patch.

## Authored Dolby Vision Adaptive HDR Mapping

**Purpose.** Give Dolby Vision highlights and selected midtones more room on the configured display while keeping source metadata involved in the mapping.

`cb1-dve-pixel-v1` processes reconstructed linear BT.2020 pixels, then updates
scene L1/L5. Kodi and the engine expose one Adaptive HDR Mapping mode.
The equations here describe the supported metadata-guided expansion model,
not the licensed Dolby mapper. Native and HDR10 conversion
retain their separate contracts; AI Adaptive reuses the same scene-guided curve
with predicted guidance and no authored trims, as specified below.

### Source guidance

`M=E(source_max_pq/4095)` is the source bound; `T` is the configured display
reference. The stable output envelope is `max(M,T)`, not a measured panel peak.
Effective L1 applies normalized L3 once:
`round(L1+(L3-2048)*4095/2048)`.

Eligible L8 anchors take precedence over L2. Targets must resolve through known
presets or L10, use HDR PQ and match the configured gamut. Unknown extras do not
erase usable anchors. Missing controls stay absent. Two bracketing anchors use
PQ-distance weights; endpoints use the nearest anchor without extrapolation.
L2 has no authored gamut descriptor. Its scalar guidance uses the established
BT.2020 evaluation domain without rejecting P3-D65 or BT.709 display profiles.
Explicit L8 targets still require matching gamuts. Signal primaries stay BT.2020.

Each anchor is decoded and sampled in its own peak/gamut domain. Achromatic
slope/offset/power and present L8 midtone/clipping controls produce a retention
response `r(u)` bounded to [0.5,1.15]. Responses, not raw words, are blended.
Color-control magnitudes constrain added light; their signed creative grade,
global saturation and Tone Detail are not applied again.

For anchor peak `Ta`, weight `wa`, knot `u[k]=k/256` and a neutral-axis trim
operator with colour/detail controls disabled:

```text
x[k] = (10+(M-10)*u[k])/M
v[a,k] = trim_at_anchor((x[k]*Ta, x[k]*Ta, x[k]*Ta)).R
r[k] = sum_a(wa * clamp(v[a,k]/(Ta*max(x[k],1e-6)), 0.5, 1.15))
```

CM2.9 uses its primary trim operator; CM4 additionally uses present midtone
and clipping controls. `r[k]` is a guidance ratio, not a second creative pass
applied to the image.

### Expansion

For `u[k]=k/256`, build 257 knots. With `H` denoting clamped smoothstep:

```text
high = E(effective_L1_max/4095)
mid = E(effective_L1_average/4095)
S = H(100,400,high) * (1 - 0.5*H(0.04,0.30,mid/max(high,1e-9)))
C[0] = 0
exponent = 2 + 2*H(0.04,0.30,mid/max(high,1e-9))
C[k] = C[k-1] + (u[k]^exponent-u[k-1]^exponent) * (r[k-1]+r[k])/2
reference = min(M,max(100,high))
normalization = max(1e-9,lookup(C,(reference-10)/(M-10)))
A[k] = H(100,400,high) * max(T-reference,0) * min(1,C[k]/normalization)
B[k] = (1-H(M,1.5*M,T)) * S * 0.12*(M-10)
       * 16*u[k]^2*(1-u[k])^2*r[k]
extra[k] = A[k] + B[k]
```

The pixel shader linearly interpolates this table at
`u=clamp((Y-10)/(M-10),0,1)`. Highlights can expand when the display peak is
below the mastering bound but above the authored scene peak.
Dark scenes do not automatically reach T.
Missing usable L1 preserves the original image/metadata pair. With valid L1 and
no creative anchors, retention is one and trim-derived color restraint is neutral.
HDR10 AI uses this scene-guided curve with neutral retention.

Two global color coefficients and 65 circular hue samples restrain expansion
using original trim magnitudes and target-domain hue centers. An IPT/PQ chroma
gate preserves neutral grays. Restraint is bounded to [0.65,1]; no independent
hue rotation or saturation boost is applied. One RGB multiplier preserves
linear chromaticity. In IPT/PQ, let `I,Ct,Cp` be intensity/opponent channels:

```text
z = clamp(I/P(M))
gate = H(0,0.15, hypot(Ct,Cp)/I)             # zero if I<=0
severity = c0*abs(2*z-1) + c1 + hue_lookup(atan2(Cp,Ct))
restraint = max(0.65, 1/(1+0.5*gate*severity))
extra = interpolated_extra * restraint
```

`c0` and `c1` are weighted absolute log2 magnitudes of decoded anchor chroma
and saturation gains. Hue lookup combines the weighted absolute log2 secondary
saturation and absolute rotation divided by `pi/12`, using the CM4 circular
weights. Neutral grays bypass this colour restraint.

A continuous common-channel shoulder reserves headroom
above 90% of available gain. For positive luminance and peak channel, after
colour restraint:

```text
delta = extra/Y
h = max(0,T/max(R,G,B)-1)
knee = 0.9*h
width = 0.1*h
if delta > knee:
    tail = delta-knee
    delta = knee + width*tail/(width+tail)
RGB_out = RGB_in*(1+delta)
```

The BT.2020 luminance weights are
`(0.262700212011267,0.677998071518871,0.059301716469862)`.
Luminance <=10 nits and pixels outside L5 bypass expansion. The output shoulder
limits added light to T without reducing source values already above T.
The declared envelope remains `max(M,T)`. Transfer lookup/re-encoding may
still differ by the qualified one-code tolerance described below.

A whole-picture GPU guard selects identity if active luminance exceeds M
or any channel exceeds the envelope, allowing 0.01% plus 0.001 nit for FP32 PQ
decode error. Invalid/nonfinite source samples fail preparation. There is no
per-pixel mixture of expanded and unexpanded content.

### Temporal state and output metadata

Curve/color change shares a budget of
`0.5*dt*max(abs(T-M),0.12*(M-10))`. Only successfully presented matching
pictures advance state. Cancelled work and paused redraws do not advance it;
stream, display-profile and seek discontinuities reset it. Source-metadata revisions
do not bypass the authored curve's change budget. Metadata refresh flags alone
are not treated as scene cuts.

Authored-DV output uses `cb1-authored-scene-curve-v1`. Effective authored L1,
including L3 once, is transformed through the applied curve's neutral axis.
For an eligible effective 12-bit descriptor `c`:

```text
c_out = min(4095, c + max(0,round(4096*(P(curve(E(c/4095)))-c/4095))))
```

Descriptors at or below 10 nits and above the source mastering bound remain
unchanged; average is bounded by the updated minimum and maximum. Constant
authored guidance and an unchanged curve produce constant output L1, independent
of individual frame extrema. The average is a scene-descriptor approximation,
not an exact average of the nonlinearly transformed scene.
Emitted L3 is neutral after folding, preventing duplicate offsets. Authored
L2/L8 and other compatible metadata blocks remain intact. L5 describes the
output raster. Residual reconstruction is complete before this stage.
The declared processing envelope is `max(M,T)`, bounding the applied transform;
it is not a measurement of content or panel peak. Original source range,
transformed scene L1 and measured output remain safety floors.
Dense paired GPU statistics validate the pixels and source-bound guard; they do
not drive authored scene L1 frame by frame. The measured peak remains a safety
floor for the declared envelope; source-bound identity retains original metadata.
This scene model does not claim
equivalence to Dolby's proprietary analysis or guarantee TV panel brightness.
HDR10 AI Adaptive HDR Mapping retains its separate absolute-output analysis below.
The source-bound identity branch retains the original metadata/candidate and
recovers canonical PQ without expansion.
Expansion, source validation and dense statistics share one pass. Eight pixels
per lane amortize reduction barriers without subsampling. Any bound violation
discards the entire transformed scratch image before presentation. The changed
sum order is qualified to one logical 12-bit PQ code against the scalar mean.
Existing 4096-point FP32 transfer textures replace repeated PQ powers when
linear float sampling is available. The encoder uses fourth-root coordinates;
unsupported formats retain analytic PQ. Pixel/statistic differences are qualified
to one logical 12-bit PQ code. A 0.001-nit tolerance protects the 10-nit shadow
boundary from lookup roundoff.
Identity-size 4K reconstruction stays linear through expansion, normalized to
10000 nits. The selected Adaptive recipe uses an FP16 reconstruction intermediate
and FP32 expansion calculations. This removes the intermediate PQ encode/decode pair.
Explicit intermediate luminance prevents SDR inference. A bound rejection alone
re-encodes the unexpanded image. PQ recovery and protected-shadow re-encoding
are qualified within one logical 12-bit code, not byte-for-byte PQ identity.
The identity-size 4K path also prepares exact RGB8 transport bytes alongside
expansion. GUI is composed after content statistics. Resolve copies these bytes
and patches only metadata-covered rows; it does not re-read the full FP32 image.
Late GUI changes and guarded identity output retain ordinary composition/packing.
Full-raster transport comparison covers metadata repetition, ordinary chroma
LSBs, both orientations, SDR/PQ GUI and partial alpha.
GUI and subtitles are composed after analysis and use existing full-raster L5
visibility signaling. Unresolved Adaptive HDR Mapping frames accept updated GUI descriptors
without restarting content analysis. Visibility changes refresh the outgoing L5
candidate, including source-bound identity output.

The GPU uses compact reductions, bounded reconstruction/output resources and
asynchronous completion. Both RGB and packed preparation may return Pending. No image buffer
is downloaded to the CPU. This numerical qualification does not establish TV
appearance, Dolby equivalence or Intel/AMD hardware throughput.

## HDR10 to Dolby Vision: AI-assisted

This path estimates L1/L3 from HDR10 images. It does not recover original
authored DV metadata or invent creative CM2.9/CM4 trims.

### Analysis and model

GPU analysis emits 35 global and 38 spatial descriptors plus a 24 x 24 x 3
motion thumbnail. Compact descriptors feed a 222-feature calibrated vector.
A single versioned bundle contains normalization data and six LightGBM output
heads. Reference and Adaptive HDR Mapping share this bundle.

```text
feature_normalized[i] = (feature[i] - mean[i]) / scale[i]
residual[j] = model_head[j](feature_normalized) * bundle_strength
L1_candidate[i] = round_even(base[i] + residual[i]*4095)
L3_candidate[i] = round_even(2048 +
    (base[i]/4095 + residual[i+3] - L1[i]/4095)*2048)
```

Model and baseline arrays use **min, average, max** order; public L1 structures
use named fields. The fitted model's projection bounds are L1 min 0..12,
max 2081..4095, and average 819..max-1. Maximum also covers the measured peak.
L3 words are bounded to 0..4095. These are this model's research constraints,
not general DV parser rules. Strength and normalization belong to the pinned
model contract, not a user brightness slider.

The temporal path uses one second of lookahead. Scene cuts use motion and shape
changes while rejecting simple exposure changes, with confirmation over at
least 0.2 seconds. Seeks, discontinuities and policy changes reset the relevant
identity/window. Native LightGBM inference uses one CPU thread; decoded images
remain on the GPU and no Python runtime is used during playback.

Future candidate cuts stop the current scene's statistical window before
confirmation. The model's calibration prefix retains the confirmed-cut rule.
Simple exposure changes retain their measured peaks and are not scene cuts.

### Reference output

**Purpose.** Convert HDR10 to TV-led Dolby Vision by estimating scene metadata for the original grade.

HDR10 pixels retain their source color interpretation without an enhancement
grade. Conversion and quantization into the DV transport still occur; source
storage is not promised bit-identical. Generated L1/L3 and active-area metadata
accompany the frame. This is an AI-assisted DV representation of HDR10, not a
recovered studio DV grade or an established improvement on every display.

### Adaptive HDR Mapping output

**Purpose.** Convert HDR10 to TV-led Dolby Vision and expand eligible highlights for the configured display.

HDR10 AI Adaptive HDR Mapping shares the authored-DV pixel expansion, dense LMS/PQ output
analysis and temporal transaction. Input guidance uses the reconstructed L1
with signed-normalized L3 applied once. It supplies no creative anchors:
retention is one and trim-derived color severity is zero. L2/L8 trims are not
invented or applied. The model, feature extraction and calibration are unchanged.

Source reference M is the valid HDR10 mastering maximum, not MaxCLL or the
configured display reference T. Unknown mastering remains unknown, using a
conservative 10000-nit internal envelope. RC3 uses the same scene-guided exponent,
normalization, highlight expansion and midtone term described for DV above, with
retention one and color severity zero. `T<=M` does not by itself disable expansion
when scene highlights have headroom below `T`.

The 257 knots are linearly interpolated per pixel, with the same common-channel
shoulder and temporal limit. Luminance at or below 10 nits stays protected.
Equal effective scene guidance gives the same curve as DV without trims; this
does not mean AI recovers an authored Dolby Vision grade.

HDR10 uses the Reference path's native BT.2020 PQ conversion, without synthetic
Dolby reshaping or the former spline/display-mapping pass. The shared executor
uses FP32 pixel calculations, without an additional UNORM image. Capable GPUs
fuse conversion, expansion, all-pixel statistics and RGB8 transport. Four-pixel
statistic records quantize PQ to 16 bits; native-recovery and GUI PQ caches may
use half-float. The directly packed movie does not pass through those caches.
Movie-only direct output retains native recovery but omits the expanded GUI
cache. Metadata insertion then updates only covered transport rows in place.
Transformed output is analyzed before overlays;
L1 transformed through the scene curve and fresh L5 replace input L3. Identity retains the original AI image/metadata
pair. A source-bound rejection applies to the whole frame, not individual
pixels. Final display mapping remains TV-Led.

### HDR10+ Dolby Vision Rendering

The selected picture supplies an immutable, validated single-window HDR10+
snapshot. Its maximum MaxSCL channel is normalized linear light, with 1 equal
to 10000 nits. Convert that value through ST.2084 and quantize to 12-bit L1 max.
Targeted-system-display luminance is not a source peak.

HDR10+ AverageMaxRGB is not mean PQ. Valid percentiles estimate mean PQ by
weighted PQ trapezoids adapted from AVDVPlus HistogramPlus. Linear AverageMaxRGB
validates distribution consistency; the full distribution is not assumed known.
Missing/unusable percentiles retain supplied AI estimates, with signed L3 folded
once; otherwise PQ(AverageMaxRGB) is a labelled estimate. Minimum defaults to zero
without analysis. Output L3 is neutral. Zero MaxSCL requires a supplied AI estimate;
it is not reported as source-translated.

Authored Bezier curves and saturation mappings remain untranslated; no extra
pixel pass is added. Multi-window, invalid or mismatched source snapshots are
rejected without reusing an earlier RPU. This mode does not reconstruct a studio
Dolby Vision grade. The existing HDR10 Reference movie path and model are reused.

## Source map

| Implementation | Responsibility |
| --- | --- |
| `src/dvbridge_placebo.c` and dependency patches | Source representation and reconstruction |
| `src/dvbridge_creative.c` | Metadata resolution, CM controls and bounded Adaptive HDR Mapping fit |
| `src/cb1_dv_enhanced.c` and `src/cb1_dv_enhanced_shader.h` | Shared pixel expansion, curve/colour guidance, temporal state and authored scene-L1 transform |
| `src/dvbridge_render.c` | Rendering graph, creative hooks and DV/HDR10 output preparation |
| `src/dvbridge_core.c` | Metadata serialization and transport transaction |
| `src/cb1_hdr10_*.c` | GPU descriptors and temporal HDR10 analysis |
| `src/cb1_l1l3_model.c` | Native model inference and bounded L1/L3 projection |
| `src/cb1_hdr10plus_dovi.c` | Descriptive HDR10+ source peak and explicit estimate provenance |
| `src/cb1_circuit.c` | Engine and circuit identities |

[Creative-source attribution](CREATIVE-MAPPING.md) and
[licensing](LICENSING.md) identify the retained public references and notices.
