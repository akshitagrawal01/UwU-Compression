# Bitstream Specification

Status: Draft v3 — describes what the code in `cpp/` reads and writes. Files of release `v2.0.0` and earlier are not accepted. Where a detail is not written out here, the C++ source is the reference.

All multi-byte integer and IEEE-754 floating-point fields are **little-endian (LE)** unless explicitly noted otherwise.

Every file has the extension **`.uwu`** (MIME type `image/x-uwu`), starts with `UWU1` and is a container (section 4). The container holds one or more **payloads**, each written by one of the codecs below and recognised by its first four bytes. A payload on its own is not a valid file. `cpp/codec_payload.hpp` lists the payload magics.

1. Section 1: the lossy codec
2. Section 2: the lossless codec for 8-bit images
3. Section 3: `LLJ4`, packed JPEG files
4. Section 4: the `UWU1` container: still images, alpha, tiles, animation, preview, metadata
5. Section 5: `UHB1`, the lossless codec for gray planes and for 9 to 16 bits per sample

---

## 1. `V6F5` — Lossy Image Format

Source: `cpp/codec6.cpp`, `codec6_coder.hpp`, `codec6_kernels.hpp`, `codec6_pipeline.hpp`, `codec6_tables.hpp`, `codec6_ctx.hpp`, `codec6_dct_data.hpp`.
There is one version. Streams with any other magic (also the earlier development formats) are refused.

### 1.1 Safety Limits & Constants

- `MAX_DIM_V6 = 65535`, `MAX_PIXELS_V6 = 134217728` (`2^27`), CTU size `64`.
- Square block sizes by level `si = 0..4`: `64, 32, 16, 8, 4`. Rectangular blocks `scan_id = 5..10` (`H×W`): `32×16, 16×32, 16×8, 8×16, 8×4, 4×8`.
- `TXMAX = 16`, `IBC_REACH = 48`, `BAND_ROWS = 4`, `AQ_MAX_DQP = 12`.
- All pixel arithmetic of the decoder is IEEE-754 float32, rounded to nearest, without fused multiply-add. The order of the operations below is part of the format, so every build gives the same image.
- Only 8-pixel sums written as `hsum8(v)` have a special order: `t[i] = v[i] + v[i+4]`, then `(t0 + t2) + (t1 + t3)`.

### 1.2 Header (little endian)

| Offset | Size | Type | Field | Rule |
| ---: | ---: | --- | --- | --- |
| 0 | 4 | bytes | magic | `"V6F5"` |
| 4 | 2 | `u16` | `W` | `1..65535` |
| 6 | 2 | `u16` | `H` | `1..65535`, `W*H <= MAX_PIXELS_V6` |
| 8 | 4 | `f32` | `Q` | luma quantizer step, `0 < Q <= 1000` |
| 12 | 2 | `u16` | `tools` | see 1.3 |
| 14 | 1 | `u8` | `min_blk` | low nibble `log2(min_luma)`, high nibble `log2(min_chroma)`, each `2..6` |
| 15 | 1 | `u8` | `qm` | slope of the luma quantizer matrix, 1/16 |
| 16 | 1 | `u8` | `qm_c` | the same for chroma |
| 17 | 1 | `u8` | `chroma_q` | chroma step relative to `Q`, 1/64, not 0 |

If `tools` has `LOSSLESS`, the header ends after 14 bytes and the rest is one complete `codec_ll` stream of the same size.

### 1.3 `tools`

| Bit | Tool | Meaning |
| ---: | --- | --- |
| 0 | `C444` | chroma at full resolution (otherwise 4:2:0) |
| 1 | `LOSSLESS` | the payload is a `codec_ll` stream |
| 2 | `AQ` | quantizer step per luma CTU |
| 3 | `CDEF` | directional deringing filter |
| 4 | `ALF` | adaptive Wiener filter |
| 5 | `BT` | binary splits of 32×32 and 16×16 luma blocks |
| 6 | `MTS` | DST-VII for blocks up to 16×16 |
| 7 | `WPP` | one band per CTU row with context hand-over |
| 8 | `SCC` | block copy and palette, only valid with `C444` |
| 9 | `FINE` | cubic interpolation and edge blending in the intra prediction (1.10) |

Bits 10–15 must be 0; a decoder refuses them as "newer version". A decoder built with `V6_CONSERVATIVE_ONLY` contains only bits 0–3 and refuses streams that set any of bits 4–9.

### 1.4 Payload after the 18-byte header

1. `side_len` (varint), then `side_len` bytes of side information (1.12).
2. For each plane `Y, Cb, Cr`: `nbands` varint lengths, then the band streams in order.

Varint = 7 bits per byte, lowest bits first, bit 7 set when another byte follows, at most 5 bytes.
`nbands` is not stored: `rows = ceil(plane_height / 64)`; with `WPP` it is `rows`, otherwise `ceil(rows / BAND_ROWS)`.
The stream must end exactly after the last `Cr` band.

### 1.5 Color Space & Padding

- Each plane is padded to a multiple of `64` by repeating the last column and row.
- Forward RGB → YCbCr uses BT.601 full-range (`FWD_BT601`) with `Y` shifted by `-128.0`:
  - `Y  =  0.299 R + 0.587 G + 0.114 B - 128.0`
  - `Cb = -0.168735892 R - 0.331264108 G + 0.5 B`
  - `Cr =  0.5 R - 0.418687589 G - 0.081312411 B`
- Inverse: `y = Y + 128.5`, `R = y + Cr*RV`, `G = (y + Cb*GU) + Cr*GV`, `B = y + Cb*BU` with the float32 constants `INV_BT601` (`codec6_tables.hpp`); each is clamped to `[0, 255]` and cut to an integer.
- 4:2:0 chroma is enlarged for output by a centred bilinear filter, rows first: `0.75 * nearer row + 0.25 * farther row`, then the same between columns; the picture border is repeated.
- 4:2:0: chroma is `ceil(W/2) × ceil(H/2)`; the CfL luma `Lds` is the 2×2 mean of the **final** (filtered) padded luma plane, repeated at the right and bottom edge. 4:4:4: the final luma plane itself.

### 1.6 Bands and Contexts

- With `WPP` a band is one CTU row. Row `r > 0` starts with the contexts row `r - 1` had after its CTU number `min(1, n_cols - 1)` (0-based). Prediction may use all rows above.
- Without `WPP` a band is `BAND_ROWS` CTU rows (the last one may be shorter), coded like a plane of its own: no contexts and no pixels from other bands, and coordinates start at 0 in every band.
- `prev_cbf` is 0 at the start of every band. Each band has its own range coder.
- Start contexts: `p1 = p2 = 128 * CTX_START[b][i]`, `n = CTX_START_COUNT`, with `b = 0..3` for a plane step (`Q`, or `Q * chroma_q / 64`) below `8.5`, `17`, `34`, and above. The table (`codec6_ctx.hpp`) was measured on photo crops that are not used in any reported test.

### 1.7 Adaptive Binary Range Coder

State: `range = 0xFFFFFFFF`, `code` = first 4 bytes (big endian). Bytes past the end of a band read as 0. While `range < 2^24`: `range <<= 8`, `code = (code << 8 | next byte) mod 2^32`.

**Adaptive bit** with context `(p1, p2, n)`, probabilities of a 0 bit in 1/32768:
- `p = clamp((p1 + p2) >> 1, 64, 32704)`, `bound = (range >> 15) * p`.
- `s = 1 + bit_len(n + 1)`, `n = min(n + 1, 255)`, `r1 = min(4, s)`, `r2 = min(7, s)`.
- `code < bound`: bit 0, `range = bound`, `p1 += (32768 - p1) >> r1`, `p2 += (32768 - p2) >> r2`.
- Else bit 1, `code -= bound`, `range -= bound`, `p1 -= p1 >> r1`, `p2 -= p2 >> r2`. The start values and shifts keep `p` inside the clamp, and `n` has no more effect from 31 on, so an implementation may leave out the clamp and stop counting there.

**Bypass bit (`bypass()`):** `bound = range >> 1`, split equally, no probability update, call `norm()`.

**Unary-Exp-Golomb unsigned (`e_uint` / `d_uint` at `base`):**
- Let `n = bit_len(v + 1) - 1`. Encode `n` ones then one zero using adaptive context `base + min(k, 14)` (decoder caps loop at `n < 22`).
- Encode the remaining `n` bits of `(v + 1) - (1 << n)` MSB-first via `bypass()`.

**Signed (`e_sint` / `d_sint` at `base`):**
- Adaptive bit at `base`: `is_nz = (v != 0)`. If `0`, return `0`.
- Adaptive bit at `base + 1`: `is_neg = (v < 0)`.
- Unsigned magnitude `|v| - 1` via `e_uint` / `d_uint` at `base + 2`.

**Encoder end:** any value in `[low, low + range)` is a valid end. The encoder picks the one with the most trailing zero bytes, drops the first byte (always 0) and all trailing zero bytes.

### 1.8 Context Offsets (`NCTX = 10482`)

`kt = pid*5 + si`.

| Offset | Count | Purpose |
| --- | ---: | --- |
| `O_SPLIT = 0` | 12 | QT split flag (`pid*4 + lv`) |
| `O_SP = 12` | 15 | CfL flag (`pid*5 + si`) |
| `O_MPM = 27` | 3 | Mode is in MPM[0..2] (`pid`) |
| `O_MI0 = 30` | 3 | MPM index > 0 (`pid`) |
| `O_MI1 = 33` | 3 | MPM index == 2 (`pid`) |
| `O_RM = 36` | 15 | Non-MPM mode 5-bit code (`pid*5 + b`) |
| `O_RMX = 51` | 3 | Non-MPM remainder LSB for `r >= 31` (`pid`) |
| `O_CFA = 54` | 51 | CfL alpha `d_sint` (`pid*17`) |
| `O_TX = 105` | 270 | Transform type (`((pid*5 + si)*6 + mclass(m))*3`) |
| `O_CBF = 375` | 30 | Coded Block Flag (`kt*2 + prev_cbf`) |
| `O_LC = 405` | 195 | Last-nonzero-pos `bit_len(L)` unary (`kt*13`) |
| `O_LB = 600` | 1560 | Last-nonzero-pos top 3 bits (`(kt*13 + c)*8 + pre`) |
| `O_LBK = 2160` | 2340 | Last-nonzero-pos remaining bits (`(kt*13 + c)*12 + k`) |
| `O_DCS = 4500` | 3 | Sign of the coefficient at scan position 0 (`pid`); other signs are bypass bits |
| `O_SIG = 4503` | 540 | Significance flag (`kt*36 + pc*6 + min((s+1)>>1, 5)`) |
| `O_G1 = 5043` | 720 | `abs > 1` (`kt*48 + pc*8 + min(s, 7)`) |
| `O_G2 = 5763` | 360 | `abs > 2` (`kt*24 + min(pc,3)*6 + min(s,10)>>1`) |
| `O_REM = 6123` | 4050 | `abs - 3` via `d_uint` (`kt*270 + (min(pc,2)*6 + min(bit_len(s2),5))*15`) |
| `O_BT = 10173` | 12 | BT split flag (`pid*4 + lv`) |
| `O_BTD = 10185` | 12 | BT direction `is_vert` (`pid*4 + lv`) |
| `O_SCC = 10197` | 15 | SCC mode flag (`pid*5 + lv`) |
| `O_SCC_T = 10212` | 15 | SCC type `0`=IBC, `1`=Palette (`pid*5 + lv`) |
| `O_IBC_DY = 10227` | 60 | IBC `dvy` `d_sint` (`pid*20`) |
| `O_IBC_DX = 10287` | 60 | IBC `dvx` `d_sint` (`pid*20`) |
| `O_PAL_K = 10347` | 9 | Palette size (`pid*3`) |
| `O_PAL_V = 10356` | 102 | Palette entry 0 `d_sint` (`+0`), delta `d_uint` (`+17`) |
| `O_PAL_EQ = 10458` | 12 | Palette index copy flags (`pid*4`) |
| `O_PAL_IDX = 10470` | 12 | Palette explicit index (`pid*4`) |

### 1.9 CTU Syntax

CTUs in raster order; in each a depth-first walk from `(lv = 0, N = 64)`:

1. If `N > min_blk` of the plane: `split` at `O_SPLIT + pid*4 + lv`.
2. If `split`:
   - With `BT`, luma, `N` 32 or 16: `is_bt` at `O_BT + pid*4 + lv`. If set, `is_vert` at `O_BTD + pid*4 + lv`, then two rectangular leaves with `si = lv + 1`, side by side (`scan_id = 5 + (lv-1)*2`) or one above the other (`6 + (lv-1)*2`).
   - Otherwise four quadrants in Z order at `lv + 1`.
3. Else a square leaf with `si = scan_id = lv`.

**Square leaf**

1. `mpm[3]` from the mode left of the bottom-left pixel and the mode above the top-right pixel (0 outside the band).
2. Chroma: `sp` at `O_SP + pid*5 + si`. If 1: CfL with `cfa = d_sint(O_CFA + pid*17)`; go to 5.
3. With `SCC` and `N` 8 or 16: `scc` at `O_SCC + pid*5 + si`. If 1, `type` at `O_SCC_T + pid*5 + si`:
   - 0, block copy: `dvy = d_sint(O_IBC_DY + pid*20)`, `dvx = d_sint(O_IBC_DX + pid*20)`. The source block must have `-IBC_REACH <= dvy <= 0`, start inside the plane, and end at or before column `min(plane width, CTU left edge + 128)`; an invalid vector gives zeros. Pixels not decoded yet read as 0, also those of the same CTU row; the block is copied pixel by pixel in raster order.
   - 1, palette: size at `O_PAL_K + pid*3` (`0` → 2, `10` → 3, `11` → 4). `pal[0] = clamp(d_sint(O_PAL_V + pid*34), ±255)`, `pal[j] = clamp(pal[j-1] + d_uint(O_PAL_V + pid*34 + 17), ±255)`. Per pixel, `li`/`ti` = index left/above (0 outside): `copy` at `O_PAL_EQ + pid*4`. If 1: `li`, or if `li != ti` a bit at `+1` selects `ti`. If 0: size 2 → `1 - li`; size 3 → `0`, `10` → 1, `11` → 2; size 4 → two bits (`O_PAL_IDX + pid*4`, `+1`).
   - Both leave mode 0 for later MPMs and `prev_cbf = 0`, and end the leaf.
4. Intra mode `d_mode`.
5. With `MTS` and `N <= 16`: transform `tx` (`0` → 0, `11` → 3, `100` → 1, `101` → 2); otherwise 0.
6. Coefficients `d_coefs`; `prev_cbf` = block has coefficients. Dequantize, inverse transform, add the prediction. CfL blocks count as mode 0 for MPMs.

**Rectangular leaf:** steps 1, 4, 5, 6 (`tx` if both sides are `<= 16`).

### 1.10 Intra Prediction

- **Reference line `a`** of an `Hb×Wb` block, `ml = Hb + Wb`: `a[0]` is the corner, `a[1..ml]` the row above from left to right, `a[-1..-ml]` the column to the left from top to bottom. `T[c] = a[1+c]`, `L[r] = a[-1-r]`, `C = a[0]`.
  - The first `Wb` pixels above exist if `y > 0`, the first `Hb` on the left if `x > 0` (`y` counts from the top of the band without `WPP`).
  - The other `Hb` pixels above are used if `x + ml <= plane width` and the pixels at `T[Wb]` and `T[ml-1]` are decoded; otherwise `T[Wb-1]` is repeated.
  - The other `Wb` pixels on the left are used if `(y mod 64) + ml <= 64` and the pixels at `L[Hb]` and `L[ml-1]` are decoded; otherwise `L[Hb-1]` is repeated.
  - Only above: corner and left side are `T[0]`. Only left: corner and upper side are `L[0]`. Neither: all 0.
  - `a[ml+1] = a[ml]`, `a[-ml-1] = a[-ml]`. The smoothed line is `0.25 * ((a[i-1] + 2*a[i]) + a[i+1])` for `|i| < ml`, its ends are copied.
- **MPM fill (`mpm_fill(A, B)`):**
  - If `A == B >= 3`: `{A, 3 + (A-4) mod 33, 3 + (A-2) mod 33}`.
  - If `A == B < 3`: `A` followed by first two distinct modes from `{0, 1, 27, 2}`.
  - If `A != B`: `{A, B}` followed by first mode not in `{A, B}` from `{1, 0, 27}`.
- **Modes `0..35`:**
  - `0` = DC (mean of the first `Wb` pixels above, summed first, and the first `Hb` on the left, if they exist; `0.0` without both).
  - `1` = Planar (`0.5 * (((1-wh)*L[r] + wh*T[Wb-1]) + (T[c]*(1-wv) + wv*L[Hb-1]))`, `wh = (c+1)*(1/Wb)`, `wv = (r+1)*(1/Hb)`).
  - `2` = Paeth predictor on `(T[c], L[r], C)` with `b = T[c] + L[r] - C`: `L` if it is at least as close to `b` as both others, else `T` if at least as close as `C`, else `C`.
  - `3..35` = 33 angular modes using `ANG[m-3]` (`{32,26,21,17,13,9,5,2,0,-2,...,-32}`), 1/32-pixel linear interpolation, optional 3-tap `[1,2,1]/4` reference smoothing when `min(|(m-1)-26|, |(m-1)-10|) > THR_ARR[si]` (`{0,0,1,7,99}`; `s[pos>>5]*(1-f) + s[(pos>>5)+1]*f`, `f = (pos mod 32)/32`), and negative-angle side extension via `INV_ARR = {2→4096, 5→1638, 9→910, 13→630, 17→482, 21→390, 26→315, 32→256}`.
- **With `FINE`:**
  - Angular modes whose line is not smoothed interpolate with four pixels when `f > 0`: `((s[i-1]*g0 + s[i]*g1) + s[i+1]*g2) + s[i+2]*g3`, `i = pos>>5`, `t2 = f*f`, `t3 = t2*f`, `g0 = -0.5*((t3 - 2*t2) + f)`, `g1 = (1.5*t3 - 2.5*t2) + 1`, `g3 = -0.5*(t2 - t3)`, `g2 = ((1 - g0) - g1) - g3`. The side extension covers one more pixel (`k >= ((rows*ANG) >> 5) - 1`).
  - Afterwards modes `0`, `1`, `11` and `27` are blended with the pixels next to the block. `w[k] = (32 >> ((k<<1) >> s)) / 64` for `k < 3 << s`, else 0, with `s = (log2(Hb) + log2(Wb) - 2) >> 2`.
    - Modes 0 and 1: `p = (((1 - w[c]) - w[r])*p + w[c]*L[r]) + w[r]*T[c]`. Mode 27: `p += w[c]*(L[r] - C)`. Mode 11: `p += w[r]*(T[c] - C)`.
- **CfL:** `pred = dc + cfa/16 * (Lds - lbnd)`; `dc` is the mean of the chroma pixels directly above and left, `lbnd` the mean of `Lds` at the same places (block mean if neither exists).

### 1.11 Dequantization & Transforms

- Plane step `S = Q` for luma, `Q * chroma_q / 64` for chroma. Coefficient `(r, c)` of an `Hb×Wb` block has the step `S * (1 + slope * sqrt(0.5 * ((r/Hb)^2 + (c/Wb)^2)))`, `slope = qm / 16` or `qm_c / 16`, multiplied by `2^(dqp/12)` of the CTU for luma with `AQ` (table `AQ_SCALE_LUT`).
- **Transform type `tx ∈ {0, 1, 2, 3}` (for dim `≤ 16`):**
  - Vertical axis uses `DST-VII` if `tx & 1`, else `DCT-II`.
  - Horizontal axis uses `DST-VII` if `tx & 2`, else `DCT-II`.
- **Inverse 2D transform (`inv_tx`):** `out = Tv^T * c * Th` in float32, columns first, then rows. Every sum starts at 0 and adds the products by ascending frequency.
  - DCT-II columns of any size, and DCT-II rows of 16 pixels and more, use the symmetry: `e` sums the even and `o` the odd frequencies of output `i < N/2`; output `i` is `e + o` and output `N-1-i` is `e - o`.
  - DST-VII, and rows of 4 and 8 pixels, are plain sums over all frequencies.
  - Coefficients that are 0 may be skipped: this changes nothing in the result.
- **Frozen Basis Constants (`codec6_dct_data.hpp`):** stored as IEEE-754 double and rounded to float32 before use.
  - `DCT4_BITS[16]`, `DCT8_BITS[64]`, `DCT16_BITS[256]`, `DCT32_BITS[1024]`, `DCT64_BITS[4096]` (DCT-II).
  - `DST4_BITS[16]`, `DST8_BITS[64]`, `DST16_BITS[256]` (DST-VII frozen exact IEEE-754 `uint64_t` bit patterns via `std::bit_cast<double>` to avoid cross-platform `libm` drift).
  - First/last examples for verification: `DST4_BITS[0] = 0x3fcd2f8b460d6546`, `DST8_BITS[0] = 0x3fb6d1543eb88245`, `DST16_BITS[0] = 0x3fa0f1bb4fcb6a61`.
- **Zig-zag scan (`SCAN`):** Sorted by ascending `r + c`; within each anti-diagonal, even `r + c` sorts by ascending `c`, odd `r + c` sorts by ascending `r`. `pc = 0` (`d=0`), `1` (`d<2`), `2` (`d<4`), `3` (`d<7`), `4` (`d<12`), `5` (`d>=12`).

### 1.12 Side Information & Loop Filters

One range-coded stream with its own contexts (start `p1 = p2 = 16384`, `n = 0`). A flag map of `cols` columns uses the context `base + left + above` (0 outside).

1. `AQ`: for each luma CTU in raster order `dqp = ((left + above) >> 1) + d_sint(128)`; a missing neighbour is replaced by the other one, or 0. `|dqp| <= 12`.
2. For each plane `pid`:
   - `CDEF`: flag map of the 32×32 blocks, base `pid*3`.
   - `ALF`: `any` at `18 + pid`; if 0 the plane has no filter. Else for the 18 classes `use` at `21 + pid`, followed by `nf` taps `d_sint(24 + pid*20)` if set (`nf` = 12 for luma, 6 for chroma); then the flag map of the 64×64 blocks, base `9 + pid*3`.

Filter order per plane: CDEF, then ALF. `Q` below is the plane step `S` (AQ does not change it); `alf radius` is 3 for luma, 2 for chroma.
Both filters read up to 4 pixels outside the plane, where its border pixels are repeated. Each reads only the finished output of the step before.

**CDEF (`cdef_block8`):**
- `pri_s = clamp(0.40 * Q, 1.0, 12.0)`, `sec_s = 0.45 * pri_s`.
- Per `8×8` block inside flagged `32×32` blocks: pick direction `d ∈ 0..7` from `(CDEF_DY, CDEF_DX) = {(0,1),(1,2),(1,1),(2,1),(1,0),(2,-1),(1,-1),(1,-2)}` minimizing `sum |rec[y,x] - rec[y+dy, x+dx]|` (`hsum8` of the column sums, the first minimum wins).
- Secondary perpendicular direction: `sy = clamp(-dx, -1, 1)`, `sx = clamp(dy, -1, 1)`.
- Constraint: `constrain(d, s) = 0` if `|d| >= 2*s`, else `sign(d) * min(|d|, s - 0.5*|d|)`.
- Output: `c + ((A*4 + B*2) + E) / 16`; `A`, `B`, `E` are each the sum of `constrain(p - c, s)` for the pixel in the direction and the one opposite: `A` at distance 1 and `B` at distance 2 with `pri_s`, `E` in the secondary direction with `sec_s`.

**ALF (`AlfFilter`):**
- Classification (`alf_classes`), one class per 4×4 cell: `gx = sum |p[y,x+1] - p[y,x-1]|` and `gy = sum |p[y+1,x] - p[y-1,x]|` over the 8×8 pixels from 2 before to 2 after the cell. They are summed as four 4×4 parts `((UL + UR) + (LL + LR))`; in a part the rows are added first, then the columns as `(0 + 2) + (1 + 3)`. `act = gx + gy`; `a ∈ 0..5` counts the thresholds `{32, 96, 224, 480, 960}` that `act` reaches. `d = 1` if `gx > 2*gy`, `2` if `gy > 2*gx`, else `0`. Class `c = 3*a + d ∈ 0..17`.
- Symmetric diamond taps `(dy, dx)` with `dy >= 0`, `|dy|+|dx| <= rad`, excluding `(0,0)` and `(0, dx<0)`. Weights are `w[j] = wq[c*nf + j] / 64.0`.
- For flagged `64×64` blocks where `use_c[c] == 1`: `out = rec[y,x] * (1 - sum(wq)/32)`, plus `(rec[y+dy,x+dx] + rec[y-dy,x-dx]) * w[j]` for `j = 0, 1, ...` in this order.

---

## 2. `LLF7`: Lossless Image Format

8-bit RGB. All integers are little-endian. Any other magic is refused, including `LLF2`-`LLF6`.
This format is locked since 2026-12-31: it changes only if a fault is found.

### 2.1 Header

| Offset | Size | Field | Allowed |
| ---: | ---: | --- | --- |
| 0 | 4 | magic | `"LLF7"` |
| 4 | 1 | `mode` | 0 Photo, 1 Match, 2 Screen |
| 5 | 1 | `n`, number of stripes | 1..64 and `n <= ceil(H/16)`; 1 for Screen |
| 6 | 1 | `rct`, colour transform | 0..11; 0..10 for Match; 0 for Screen |
| 7 | 1 | flags | bit 0: the photo model remembers colours (2.4); 0 for the other modes |
| 8 | 4 | `H` | 1..65535 |
| 12 | 4 | `W` | 1..65535, `W*H <= 2^27`; `W*H <= 2^25` for Match |
| 16 | 4(n-1) | byte length of stripes 0..n-2 | the last stripe takes the rest of the data |

With `g = ceil(H/16)`, stripe `k` holds rows `min(H, 16*floor(g*k/n))` to `min(H, 16*floor(g*(k+1)/n)) - 1`.
It is decoded without any other stripe. Modes 0 and 1 with `W*H > 65536` are refused if the bytes after the
header times 1024 are fewer than `W*H`. The encoder uses `n = clamp(floor(W*H / 2^19), 1, min(g, 64))`, or
`2^20` instead of `2^19` for Match. `n` never depends on the number of CPUs.

### 2.2 Colour transforms (`rct`)

`a, b, d` are channels 0, 1, 2; `>>` rounds down. The encoder tries 1, 3, 0, 7 and 11; decoders support all.

| rct | a | b | d |
| ---: | --- | --- | --- |
| 0 | `t + (d >> 1)`, `t = B + (b >> 1)` | `R - B` | `G - t` |
| 1 | G | `R - G` | `B - G` |
| 2 | R | `G - R` | `B - R` |
| 3 | B | `R - B` | `G - B` |
| 4 | G | `R - G` | `B - ((R + G) >> 1)` |
| 5 | G | `B - G` | `R - ((B + G) >> 1)` |
| 6 | R | `G - R` | `B - ((R + G) >> 1)` |
| 7 | R | `B - R` | `G - ((R + B) >> 1)` |
| 8 | B | `G - B` | `R - ((B + G) >> 1)` |
| 9 | B | `R - B` | `G - ((B + R) >> 1)` |
| 10 | R | G | B |

| 11 | Y | `Cb - 128` | `Cr - 128` |

For 0..10, a decoded R, G or B outside 0..255 means damaged data.

`rct` 11 is for pictures that were once JPEG files: a JPEG decoder can produce only about a quarter of all
colours. With `clip` to 0..255:

```
R = clip(a + ((91881*d + 32768) >> 16))
G = clip(a + ((-22554*b - 46802*d + 32768) >> 16))
B = clip(a + ((116130*b + 32768) >> 16))
```

A stripe with `rct` 11 starts with the pixels that do not fit: a varint (7 bits per byte, lowest first, high bit
set when more follow) with their count, then for each a varint with the distance in pixels, in row order, from
the one before (the first: from the start of the stripe), and its R, G and B. They replace the decoded pixels.

### 2.3 Photo stripe (mode 0): order and entropy coder

Rows are coded in groups of 16 (the last group may have fewer). A group has `W + 45` steps. Step `s` codes
the pixels `x = s - 3k` of rows `k = 0..15`, skipping those outside the picture: first channel 0 of all rows,
then channel 1, then channel 2. So each row is three pixels behind the row above it.

A block is `max(1, floor(2^18 / (48W)))` groups (the last one may be shorter): 32 `u32` rANS states, then one
stream of `u16` words shared by all. States 0..15 hold the tokens of rows 0..15, states 16..31 their signs and
low bits. The lower bound of a state is 65536; when a state falls below it, it takes one word:
`x = (x << 16) | word`. At the end of a block all states must be 65536, and at the end of the stripe all bytes
must be used.

One channel of one step is read in three passes over the rows:

1. Token (15-bit probabilities): `v = x & 32767`, `t` = largest token with `cum[t] <= v`,
   `x = freq * (x >> 15) + v - cum[t]`, then refill.
2. Only if `t > 0`: `eb[t]` raw bits from the bottom of the state, then a sign with 10-bit probability
   (negative first), then refill.
3. Only for token 15: 5 more raw bits (bits 5-9 of the value), then refill.

Residual size = `base[t] + raw`. The sample is `prediction + residual`, limited to -256..255.

| t | 0-6 | 7 | 8 | 9 | 10 | 11 | 12 | 13 | 14 | 15 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| base | 0-6 | 7 | 9 | 11 | 15 | 19 | 27 | 43 | 75 | 139 |
| eb | 0 | 1 | 1 | 2 | 2 | 3 | 4 | 5 | 6 | 5 (+5) |

### 2.4 Photo stripe: model

The exact arithmetic, start values and update order are defined by `codec_ll_photo.cpp` and
`codec_simd16.hpp`, which are normative. Float operations are IEEE single precision, in the written order, round
to nearest even, without fused multiply-add; no maths library function affects the result. In outline:

1. Prediction in 1/8 steps from four experts, blended by about 1/error^4 of their recent errors:
   four fixed predictors (`N+W-NW`, `W+NE-N`, `1.5N-0.5NN`, `1.5W-0.5WW`) blended by about 1/error^2; an NLMS
   filter with its own weights for each of the 16 rows; an NLMS filter with one set of weights for all rows; and a
   least-squares filter, fitted for each 64 steps to the group above. The filters use 16 neighbours of
   the same channel and 4 of each earlier channel, relative to W.
2. The token distribution is the average of two adaptive 16-entry `u16` tables with the contexts (a) error
   energy (32 levels) and size of the earlier channels' residuals, and (b) quantised gradients (365).
   With flag bit 0, channels 1 and 2 add a third table, whose weight grows with the trust in a remembered value.
   The final table is `mix + 4k`, so no token has probability 0.
3. The remembered value comes from a 2^14-entry table of the last value seen with the same earlier channels.
4. The adaptive filters, tables and sign models use only values from earlier steps and earlier channels.

### 2.5 Match stripe (mode 1)

For screenshots with many colours. Pixels are coded in row order.

A stripe is a series of blocks of `max(1, floor(65536 / (3W)))` rows (the last one may be shorter). A block is
six `u32` rANS states (token states of channels 0, 1, 2, then sign states of channels 0, 1, 2) followed by one
stream of `u16` words shared by all six. The lower bound of a state is 65536; when a state falls below it, it
takes one word: `x = (x << 16) | word`. At the end of a block all six states must be 65536, and at the end of
the stripe all bytes must be used.

Within a row, step `i = -2 .. W-1` codes channel 0 at `x = i+2`, channel 1 at `x = i+1` and channel 2 at
`x = i`, skipping positions outside the row. All three tokens come first (channels 0, 1, 2), then for each
channel its sign and low bits. The adaptive models of a step use only values from earlier steps.

- Token (15-bit probabilities): `s = x & 32767`, `t` = largest token with `cum[t] <= s`,
  `x = freq * (x >> 15) + s - cum[t]`, then refill. `cum` is the mix described below.
- Sign and low bits, only if `t > 0`: take `eb[t]` raw bits from the bottom of the state, then a sign with
  10-bit probability (negative first), then refill. Token 15 then takes 5 more raw bits (bits 5-9 of the
  value) and refills again.
- Residual size = `base[t] + raw`. The sample is `prediction + residual`, limited to -256..255.

`base` and `eb` are those of 2.3. The model is defined by `codec_ll_match.cpp`: eight fixed predictors and two
NLMS filters are blended, and one of four adaptive tables expects the sample that followed the same surroundings
earlier in the stripe.

## 3. `LLJ4` — Lossless JPEG Repackaging Format

Reference files: `codec_jpeg_ll.cpp` (JPEG reading and writing), `codec_jpeg_ctx.hpp` (coefficient coder), `codec_jpeg_model.hpp` (trained tables).

Safety cap: `MAX_JPG_BYTES = 268435456` (256 MB).

### 3.1 Top-Level Framing

| Offset | Size | Type | Field | Description |
| ---: | ---: | --- | --- | --- |
| 0 | 4 | bytes | `magic` | `"LLJ4"` (`0x4C 0x4C 0x4A 0x34`) |
| 4 | 1 | `u8` | `mode` | `0` = raw/aux fallback, `1` = DCT-domain recompressed, `2` = progressive (3.6) |

- **`mode == 0`:** followed immediately by one `aux` stream holding the entire original JPEG byte sequence. Used for lossless/arithmetic JPEGs, malformed Huffman reconstructions, or whenever `mode == 1` is not smaller than `9 + len`.
- **`mode == 1`:**
  1. `aux` stream: `hdr` — original JPEG bytes `[0 .. ecs_start)` (includes SOI, APPn, DQT, SOF, DRI, DHT, SOS).
  2. `aux` stream: `tail` — original JPEG bytes `[ecs_end .. len)` (EOI and any trailing bytes).
  3. `u16` LE `nfix` (encoder limits `nfix <= 256`; used to patch minor ECS byte diffs such as 0-padding instead of 1-padding before EOI/RST).
  4. `nfix` entries of `{u32 LE offset, u8 byte_value}`.
  5. The DCT coefficient stream (3.4).

### 3.2 32-Bit Range Coder (`SafeRCEnc` / `SafeRCDec`), used by the auxiliary stream

- 12-bit adaptive probabilities `uint16_t prob ∈ [1..4095]`, initialized to `2048`.
- `range = 0xFFFFFFFF`, normalized while `range < (1 << 24)`.
- Split: `bound = (range >> 12) * prob`.
  - Bit `0`: `range = bound`, `prob += (4096 - prob) >> 5`.
  - Bit `1`: `low += bound`, `range -= bound`, `prob -= prob >> 5`.
- Bypass bit: `bound = range >> 1`, no probability update.
- Encoder calls `shift_low()` 5 times at `finish()`.

### 3.3 Auxiliary Byte Stream (`compress_aux` / `decompress_aux`)

| Field | Type | Notes |
| --- | --- | --- |
| `raw_len` | `u32` LE | Original uncompressed length (`<= MAX_JPG_BYTES`). If `0`, stream ends here. |
| `flag` | `u8` | `0` = raw (`raw_len` bytes follow), `1` = compressed (`u32 LE rc_len` + `rc_len` bytes follow) |

When `flag == 1`, tokens are coded with `SafeRCEnc` using `prev` (previous output byte, init `0`), `m_is_run[2]`, order-1 binary byte tree `m_byte[256][256]` (nodes `1..255`), and `m_runlen[32]`:
- Emit `is_run` at `m_is_run[prev == 0 ? 1 : 0]`.
- Emit byte `val` MSB-first through `m_byte[prev]`.
- If `is_run == 1`: decode unary-Exp-Golomb `rr` (`nb <= 22` guard) using `m_runlen[min(k, 31)]` + `nb` bypass bits; repeat `val` `r = rr + 6` times. Decoder checks `out.size() + r <= raw_len`.

### 3.4 DCT-Domain Stream (`encode_dct_stream` / `decode_dct_stream`)

The normative arithmetic is `cpp/codec_jpeg_ctx.hpp`; the encoder and the decoder are the same template. Integers only.

**Bands.** `u8 bands` (1..16, at most the number of MCU rows), `bands` × `u32` LE size, then the bands. Band `i` holds the MCU rows `[mcu_h*i/bands, mcu_h*(i+1)/bands)`, starts with a fresh model, and uses nothing from other bands, so bands can be decoded in parallel. The encoder writes one band per 150,000 bytes of entropy-coded JPEG data, and for small files one per 40,000 bytes up to four.

**Order.** Inside a band: component by component, blocks in raster order. For each block:
1. The number of non-zero values among the 49 inner coefficients (`u > 0` and `v > 0`), as two symbols: `n >> 2`, then `n & 3`.
2. The size symbols of these coefficients in zigzag order until all non-zero ones are found; then the low bits of the large ones; then the signs.
3. For the first row (`v = 0`), then the first column (`u = 0`): the number of non-zero values, the size symbols, the low bits, the signs. Each coefficient has a prediction from the condition that the picture is continuous across the edge to the block above or to the left.
4. The DC value as the difference from a prediction made from the pixels on both sides of the block edges.

The predictions use the quantization tables (`DQT`) of the stored JPEG header.

**Sizes.** A size (absolute value) is one symbol of 16. Symbols 0 to 7 are the sizes 0 to 7. Symbols 8 to 15 start at 8, 12, 16, 24, 32, 64, 128 and 256 and have 2, 2, 3, 3, 5, 6, 7 and 16 low bits. The upper four low bits are one more symbol; the rest, and all 16 bits of symbol 15, are plain bits.

**Probabilities.** A table holds the cumulative probabilities of 16 symbols, 16 bits each, and a count of its uses. A symbol's distribution is the rounded mean of up to four tables. For the inner coefficients they are picked by an estimate of the size: a weighted sum of the same coefficient in the neighbouring blocks (`OUTER`) and of the coefficients already coded in this block (`INNER`), together with the position and the number of non-zero values. After each symbol every table used moves towards it, by `1 / uses` at first and never less than `1 / 125`. Tables do not start empty: `start_rows()` gives every row one of the 128 distributions in `START`, assigned by the run lengths in `START_RUNS`, and the number of uses it counts as. They were measured on 29 pictures in 6 versions each.

**Signs.** Inner coefficients of the first component have plain sign bits. In the other components, up to zigzag position 44, a counter picked by the same coefficient in the components before is used. Signs of the first row, the first column and DC use counters picked by their prediction.

**Range coder.** `range` has 16 bits and starts at 65535. A table entry `c` (after scaling to at least 4 of 65536 per symbol) gives the limit `(c * range) >> 16`. After each symbol `range` is shifted left until its top bit is set, and as many bits of the code value are consumed. A counter with probability `p1` splits at `(range * p1) >> 16`; the lower part means `1`. Plain bits do not pass through the range coder: they are written from the end of the band towards its start, lowest bit first.

### 3.5 Exact Byte-Restoration Guarantee

During `encode()`, the encoder parses the JPEG into DCT coefficients, writes the Huffman data again (`Rebuild`) with the original `DHT` tables and `DRI` restart interval, and compares the output byte-for-byte with `[ecs_start .. ecs_end)`. If lengths match and `<= 256` bytes differ, those exact diffs are stored in `fixes`; otherwise it falls back to `mode == 0`. Thus `decode(encode(jpg)) == jpg` is **always** byte-exact.

### 3.6 `mode = 2`: Progressive JPEG
- Byte at offset 4 is `2` for progressive `SOF2` DCT recompression.
- Per scan, after the byte fixes: `u16 nbreaks`, then `nbreaks` × `u32` LE. Runs of empty blocks normally end by the rule of the common encoders. If a file does not follow it, this list names the blocks before which a run ends.
- Preserves all non-ECS segments, scan markers, `DRI`/`RST0..7` restart intervals, `FF 00` stuffing, exact `0`/`1` pad bits (`pad_ones_mask`), and post-EOI bytes verbatim via `compress_aux`.
- Re-encodes decoded quantized 8×8 DCT grids as in 3.4 and enforces self-verification + safety bounds (`MAX_PROG_SCANS=64`, `huff_pool < 256`, `total_blks <= 12,000,000`, `MAX_PROG_FIXES_PER_SCAN=4096`, `MAX_PROG_FIXES_TOTAL=8192`). Falls back cleanly to `mode=0` if unsupported (e.g., `SOF10` arithmetic) or not strictly smaller.

---

## 4. `UWU1`: the Container

Reference files: `codec_box.cpp` (header and chunks), `codec_any.cpp` (contents), `uwu_any.h` (C interface).

### 4.1 Header (16 bytes)

| Offset | Size | Field | Meaning |
| ---: | ---: | --- | --- |
| 0 | 4 | magic | `"UWU1"` |
| 4 | 1 | kind | 0 still image, 1 tile grid, 2 animation, 3 packed JPEG file. Larger values: refuse |
| 5 | 1 | channels | 1 gray, 2 gray+alpha, 3 RGB, 4 RGBA |
| 6 | 1 | depth | bits per sample, 8 to 16 |
| 7 | 1 | orientation | EXIF orientation 1 to 8. Information only: the pixels are not turned |
| 8 | 4 | width | `u32`, 1 to 65535 |
| 12 | 4 | height | `u32`, 1 to 65535 |

### 4.2 Chunks

Chunks follow the header without gaps until the end of the file: `name[4]`, `u32 size`, `u32 checksum`, `size` bytes of data. Names are printable ASCII. The checksum is the CRC-32 of PNG and zlib over the 16 bytes of the file header, then the chunk's name and size, then its data. A decoder must

- refuse to decode a file with a checksum that does not match (a reader that only wants one chunk, such as the preview, may check just that one),
- refuse a file whose last chunk is incomplete or that has other bytes after it,
- refuse an unknown chunk whose name starts with a capital letter, and skip other unknown chunks,
- refuse a repeated chunk (only `FRAM` repeats), more than 64 chunks besides `FRAM`, or more than 70,000 chunks.

| Name | In kind | Data |
| --- | --- | --- |
| `IMG ` | 0 | one colour payload (4.3) |
| `ALPH` | 0 | one alpha payload (4.3). Missing = opaque |
| `TILE` | 1 | tile grid (4.4) |
| `ANIM`, `FRAM` | 2 | animation (4.5) |
| `JPEG` | 3 | one `LLJ4` payload. It keeps the whole JPEG file, metadata included |
| `prev` | any | preview (4.6) |
| `cicp` | any | 4 bytes as in ITU-T H.273 and PNG `cICP`: colour primaries, transfer (16 = PQ, 18 = HLG), matrix, full-range flag (0 or 1). The decoded samples are always gray or RGB; values are passed on, not applied |
| `mdcv` | any | mastering display, 24 bytes, the fields of PNG `mDCV` in little-endian: `u16` x,y of red, green, blue, white in steps of 0.00002, then `u32` maximum and minimum luminance in 0.0001 cd/m² |
| `clli` | any | `u32` MaxCLL, `u32` MaxFALL in 0.0001 cd/m² |
| `iccp` | any | ICC profile, uncompressed |
| `exif` | any | EXIF block starting with `II` or `MM` |
| `xmp ` | any | XMP text |

The encoder writes `cicp`, `mdcv`, `clli`, `prev`, `iccp`, the image chunks, `exif`, `xmp `.

### 4.3 Payloads

The size in a payload's own header must equal the size the container expects; decoders check this before they allocate memory.

- **depth 8:** the colour payload is a lossy or lossless RGB payload. Gray images store R = G = B, and the decoder uses the first channel; a lossless gray plane can instead be a `UHB1` payload with 1 channel and depth 8 (the encoder keeps the smaller one: `UHB1` for photos, the other for drawings). Alpha is a lossless gray plane in either form, never lossy.
- **depth 9 to 16:** one `UHB1` payload with the channels and depth of the file, alpha included. There is no `ALPH` chunk.

### 4.4 `TILE`

`u32 tile_width`, `u32 tile_height` (each 64 to 65535; the encoder writes multiples of 64), then for every tile, row by row, `u32 colour_size`, `u32 alpha_size` (0 = opaque), then all payloads in the same order: colour, then alpha. Tiles at the right and bottom edge are cut to the image. The sizes must fill the chunk exactly. Tiles are independent, so a region needs only the tiles it touches. Nothing is filtered across tile borders. In lossy images this can show as faint lines in smooth areas at strong compression; 512-pixel tiles and `q` up to about 20 looked clean in tests.

### 4.5 `ANIM` and `FRAM`

`ANIM` is `u32 loop_count` (0 = forever) and `u32 frame_count` (1 to 65535, equal to the number of `FRAM` chunks). Depth is 8. Every `FRAM` changes one rectangle of the canvas:

| Offset | Size | Field |
| ---: | ---: | --- |
| 0 | 4 | duration in milliseconds, below 2^31 |
| 4 | 16 | `u32` x, y, width, height of the rectangle, inside the image |
| 20 | 1 | colour operation: 1 replace, 2 add (old + data, mod 256), 3 key (pixels equal to the key colour keep the old value) |
| 21 | 1 | alpha operation: 0 keep, 1 replace, 2 add |
| 22 | 2 | 0 |
| 24 | 3 | key colour R, G, B (gray: the first byte) |
| 27 | 1 | 0 |
| 28 | 4 | colour payload size |
| 32 | | colour payload, then the alpha payload (the rest; present exactly when the alpha operation is not 0) |

Width = height = 0 repeats the last picture: x, y and both operations are 0 and no data follows. The canvas starts black and opaque. The first frame must cover the whole image with operation 1.

### 4.6 `prev`

One lossy or lossless RGB payload, at most 1024 x 1024, showing the first frame at a small size with transparent parts on white. It must come before the image chunks, so that a reader can stop as soon as it has this chunk. A decoder that reaches a chunk with a capital letter first knows that there is no preview.

---

## 5. `UHB1`: Lossless Coding of Gray and Deep Images

Reference file: `codec_hbd.cpp`. 1 to 4 channels of 8 to 16 bits.

### 5.1 Layout

| Offset | Size | Field |
| ---: | ---: | --- |
| 0 | 4 | `"UHB1"` |
| 4 | 1 | channels, 1 to 4 |
| 5 | 1 | depth, 8 to 16 |
| 6 | 1 | bit 0 = fast mode (no least-squares predictor); other bits 0 |
| 7 | 1 | number of stripes minus 1 |
| 8 | 8 | `u32` height, `u32` width (1 to 65535, together at most 134,217,728 pixels) |
| 16 | 1 | bit c = channel c has a value map |
| 17 | 3 | 0 |

Then for every channel with a value map: `u32 size` and a range-coded map. Then `u32 size` for every stripe, then the stripes. Stripe `i` of `n` holds rows `floor(H*i/n)` to `floor(H*(i+1)/n) - 1` and can be decoded on its own. The encoder uses one stripe per 524,288 pixels, 1 to 8, whatever the number of threads.

**Value map.** One flag per possible value (0 to 2^depth - 1): is it used? The used values are numbered 0, 1, 2 ... and the stripes code those numbers. This removes gaps left by tone curves or by 10- to 14-bit data stretched to 16 bits. The encoder writes a map when at most 3/4 of the values occur and there are at least 8 samples per value. A channel with one value takes no space in the stripes. The flags use one adaptive probability per (gap since the last used value, up to 255) and (gap shorter than, equal to or longer than the one before).

### 5.2 Range coder

32-bit `lo`, `hi`; a 1 takes the lower part: `mid = lo + ((hi - lo) * p1 >> 16)`, `p1` = 16-bit probability of a 1. Equal top bytes are shifted out. The encoder ends with the 4 bytes of `lo`. `raw(n)` codes up to 8 equally likely bits at once; when `hi - lo < 65536` it codes them one by one with `p1 = 32768`.

An adaptive probability starts at 32768 and moves by `(target - p) * rate[n] >> 16`, `rate[n] = 65536 / (n + 1.6)`, where `n` counts its uses up to a limit. Mixed bits combine 2 or 3 such probabilities in the logistic domain (integer `stretch`/`squash` tables, 16.16 weights) and update the weights after every bit.

### 5.3 Order and prediction

Rows are coded top to bottom; in a row, all samples of green, then red, then blue, then alpha (gray: gray, alpha). Red may use green, blue may use red and green of the same row, right-hand neighbour included. Outside the image, neighbours repeat the nearest known sample; the row above the first is `(max + 1) / 2`.

Four predictions are blended with weights `1 / error^2`, the error being that of each predictor at nearby finished samples:

1. **Least squares** (not in fast mode, which uses a gradient): a linear combination of 10 neighbours, plus 7 samples of the first and 4 of the second finished channel, all relative to the mean of the left and upper sample. The weights are solved once per 16 columns by LDL^T from statistics of the blocks to the left, here and to the right (rows above, faded by 0.8 per row, and finished blocks of this row). Samples count with `16 / (local error + 8)`.
2. The median (MED) predictor plus the same predictor's miss in the finished channel; 3. the same with half of that miss; 4. an average with slope, on the difference to the finished channel.

A running mean of the rounding error per context is added, and the result is clamped and rounded. Only `+ - * /` on IEEE numbers are used, so results are equal on every platform built with `-ffp-contract=off`.

### 5.4 Residuals

**Repeat flag.** If the left and the upper sample have the same difference to the finished channel (without one: the same value), the current sample may simply have it too. When the adaptive probability of that is at least 1/2, a flag says so and nothing else is coded. The probability depends on whether the upper-left and upper-right samples agree and on the neighbour errors, and is updated also when no flag is coded.

Let `n` be the number of bits of `|residual|`. An expected `n` comes from the errors of the neighbours. The coder first says whether `n` is larger, then steps up or down one bit at a time (3 mixed contexts: neighbour errors; their fraction with predictor spread and texture, or, for very small errors, the exact difference between the prediction and a plain gradient; errors of the other channel). The bit after the leading one is mixed, the next is adaptive, the rest are raw. The sign is mixed from three contexts: signs of nearby residuals, the fraction of the prediction, and the predictor order.

### 5.5 Checks

Decoders refuse bad header values, sizes that do not add up, samples outside the range, reading more than 16 bytes past the end of a stripe, and images with more than 20,000 coded samples per byte.

---

## 6. Memory Use and Untrusted Files

A very small valid file can describe a very large flat image, up to the 128 MP limit. The `V6` decoder needs roughly 5 bytes of memory per pixel for 4:2:0 images (3 of them for the RGB output), so a 67 MP image needs about 330 MB whatever the file size. This follows from the format, so the decoder does not treat such files as errors.

Programs that decode files the user did not choose to open (thumbnails, web pages) should pass `UWU_DECODE_UNTRUSTED` (Python: `untrusted=True`). It refuses images above 64 MP, and images above 16 MP with more than 4,096 pixels per file byte, before memory is allocated. For regions of tiled files the limit counts the region. The check lowers the risk but does not remove it: a file padded to about 16 KB or more can still describe a 64 MP image, which needs about 330 MB (4:2:0) or more (4:4:4). `max_pixels` sets a limit of your own; without one it is 134,217,728 pixels.

---

## 7. Not Fully Written Out Here

- The lossless photo and match models (2.4, 2.5), the screen body (2.6) and the contexts of `LLJ4` (3.4) are outlined; the C++ source gives the exact arithmetic.
- `LLJ4`: the encoder writes at most 256 `nfix` entries, the decoder accepts up to 65535.
- Size order differs: the container and the lossy header store `(W, H)`, `LLF7` and `UHB1` store `(H, W)`.
- `V6F5` uses IEEE-754 `double` arithmetic. Compilers must not merge multiply and add (`-ffp-contract=off`), or pixels can differ.

---

## 8. Not Done: Lossy Coding Above 8 Bits

The lossy codec works on 8-bit RGB. For 10- or 12-bit PQ/HLG images it would need: a depth field and 16-bit planes in every predictor and filter (the SIMD kernels assume 8-bit clipping); a BT.2020 matrix next to BT.601; quantizer steps and lambda scaled by `2^(depth - 8)`; wider coefficient ranges in the transforms and the coefficient coder; strengths and thresholds of the loop filters scaled the same way; and tuning on real HDR images with a metric made for them.
