# ImageDelta

**ImageDelta** is a system that detects and compresses **edit-induced redundancy across
images**.

Its detector builds on the **compass hash**, a fuzzy digest that absorbs imperceptible
pixel differences, stays stable under rotation and flipping, and reveals the geometric
edit itself, which the compressor replays on the base to restore pixel alignment.

It then **anchors** the target to the replayed base and encodes the delta, choosing per
image between **lossless DCT-domain subtraction** and a **signed quantized pixel delta with
a provable bound on every pixel's error**.

Against eight baselines on three large datasets and two controlled benchmarks, ImageDelta
detects 72–97% of derived copies where existing detectors find almost none, and no baseline
matches it across the board: it reduces storage by 18–42% (up to 47% with bases re-encoded)
at near-lossless quality with a hard per-pixel error bound, at 20–45 MB/s on the CPU —
1.8–2.8× faster than JPEG-LS and over 200× faster than the learned error-bounded codec on a
GPU. On SEED-Data-Edit at error bound x=1, it saves up to 2000× as many bytes per gray level
of distortion as JPEG-LS; at the default x=9, the ratios are 203×, 14×, and 7× on
SEED-Data-Edit, ImagePulseV2, and Mix.

This repository contains the C implementation of the method, the pipeline used to produce
the paper's results, and the baselines it is compared against: our reimplementation of the
PXDedup-style fingerprint detector, imDedup-style DCT-block deduplication, the xDelta
file-level delta compressor, and single-image codecs (JPEG-LS, JPEG-RE/naive JPEG
recompression, JPEG XL, and MLIC++). The remaining paper baselines live on experiment
branches: DLPR and GPU MLIC++ on `gpu_test`, and ImageDelta+XFeat on `xfeat_baseline`.

## Repository layout

| Path | Contents |
| --- | --- |
| `src/`, `include/` | Main implementation: feature extraction, search index, delta construction, compression and restoration pipelines |
| `bench/` | Restore-latency and absolute-delta benchmarks for every method family |
| `iqa/` | Image-quality assessment tooling: PSNR/SSIM (C) and LPIPS (PyTorch) |
| `pxdedup/` | Fingerprint-based deduplication baseline |
| `recompress/` | Recompression baselines used in the evaluation: `naive` (JPEG-RE), `jxl`, `jpegls`, `mlic` (MLIC++) |
| `xdelta/` | File-level delta-compression baseline built on xdelta3 |
| `data/` | Dataset download, synthesis and export scripts |
| `exp_scripts/` | Build helper, per-experiment pipelines and plotting scripts |
| `config.mk` | All compile-time experiment parameters |

### Branches

| Branch | Contents |
| --- | --- |
| `xfeat_baseline` | ImageDelta+XFeat local-feature detection baseline (XFeat/SIFT descriptors + vector index) |
| `gpu_test` | GPU MLIC++ experiments and the DLPR learned error-bounded codec baseline |
| `compass_tie_min8_exp` | Compass tie-breaking window statistics experiment |
| `compass_max8_exp` | Max-8 hash mode and `SIMD_LEVEL` experiment |

Generated experiment results are not tracked on any branch.

## Requirements

Tested on Linux x86-64 (RHEL/CentOS 8 class distribution, GCC 8+).

**Build tools**

- `gcc` with C11 support, `make`, `pkg-config`, `cmake` >= 3.16
- `nasm` (only needed to build the SIMD-enabled libjpeg-turbo)

**System libraries**

| Library | Purpose | Install |
| --- | --- | --- |
| GLib 2.0 | Threads, queues, hash tables | `dnf install glib2-devel` / `apt install libglib2.0-dev` |
| zlib | libjpeg-turbo dependency | `dnf install zlib-devel` / `apt install zlib1g-dev` |
| zstd | Delta/residual entropy coding | `dnf install libzstd-devel` / `apt install libzstd-dev` |
| xz-libs | xdelta3 dependency | `dnf install xz-devel` / `apt install liblzma-dev` |
| OpenMP | Optional feature-computation parallelism | part of GCC |

**Third-party libraries built locally** (see the next section): libjpeg-turbo 1.5.2,
libjxl 0.7.2, CharLS 2.4.4.

**Python** (dataset preparation, plotting, and the AI baselines)

- Python 3.8+ with `numpy`, `pillow`, `pandas`, `matplotlib`, `requests`, `tqdm`
- `torch` + `torchvision` + `lpips` for the LPIPS metric (`iqa/lpips_torch.py`)
- `torch` + `numpy` for the MLIC++ recompression baseline (`recompress/mlic_helper.py`,
  the model code itself is vendored under `recompress/mlic/`)

## Building third-party libraries

The build system expects three locally installed dependencies at fixed paths relative to
the repository root. Build them **inside the repository root** before compiling the project.

### libjpeg-turbo 1.5.2 → `libjpeg-turbo-1.5.2/install-simd`

```bash
wget https://github.com/libjpeg-turbo/libjpeg-turbo/releases/download/1.5.2/libjpeg-turbo-1.5.2.tar.gz
tar xzf libjpeg-turbo-1.5.2.tar.gz
cd libjpeg-turbo-1.5.2
mkdir build-simd && cd build-simd
cmake -G"Unix Makefiles" -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX="$(pwd)/../install-simd" \
      -DWITH_SIMD=1 -DWITH_TURBOJPEG=1 ..
make -j"$(nproc)" && make install
```

### libjxl 0.7.2 → `libjxl-0.7.2/install`

libjxl is used for lossless recompression of base images (`--jxl-base`) and for the JXL
baseline. libjxl 0.7.2 builds its own `highway` and `brotli` dependencies when they are
not found on the system; a system brotli is also accepted.

```bash
wget https://github.com/libjxl/libjxl/archive/refs/tags/v0.7.2.tar.gz
tar xzf v0.7.2.tar.gz
cd libjxl-0.7.2
mkdir build && cd build
cmake -G"Unix Makefiles" -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX="$(pwd)/../install" \
      -DJPEGXL_ENABLE_BENCHMARK=OFF -DJPEGXL_ENABLE_EXAMPLES=OFF \
      -DJPEGXL_ENABLE_MANPAGES=OFF -DJPEGXL_ENABLE_JPEGLI=OFF \
      -DBUILD_TESTING=OFF ..
make -j"$(nproc)" && make install
```

### CharLS 2.4.4 → `charls-2.4.4/install`

CharLS provides the JPEG-LS codec used by the JPEG-LS baseline in `recompress/`.

```bash
wget https://github.com/team-charls/charls/archive/refs/tags/2.4.4.tar.gz
tar xzf 2.4.4.tar.gz
cd charls-2.4.4
mkdir build && cd build
cmake -G"Unix Makefiles" -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX="$(pwd)/../install" \
      -DBUILD_SHARED_LIBS=ON -DCHARLS_BUILD_TESTS=OFF ..
make -j"$(nproc)" && make install
```

## Building the project

All compile-time experiment parameters live in `config.mk`; the Makefile reads them
automatically, and any change to them triggers a full rebuild. Common parameters:

| Variable | Default | Meaning |
| --- | --- | --- |
| `METHOD` | `10` | `3` = ImDedup (DCT block dedup + zstd), `10` = Compass (rotation/flip-aware) |
| `NUM_FEATURES` | `32` | Number of aHash window features extracted per image |
| `DELTA_QUANT_DIV` | `10` | Delta quantization divisor (divide while diffing, multiply while restoring) |
| `CHAIN_MAX_DEPTH` | `8` | Maximum delta-chain depth |
| `FEATURE_BUCKET_MAX_LEN` | `64` | Max images per feature-index bucket |
| `USE_SIMD` | `1` | Enable the AVX-512 feature-computation path (runtime CPU detection, scalar fallback) |
| `USE_OPENMP` | `0` | Parallelize window-feature computation with OpenMP |

Build the main binary:

```bash
make -j"$(nproc)"                       # -> bin/image_dedup
```

Or use the helper script, which additionally probes the machine memory and passes a safe
`ITEM_TABLE_MAX_MEMORY` (70% of RAM minus 5 GiB, lower bound 1 GiB):

```bash
exp_scripts/build.sh                    # incremental build, silent
exp_scripts/build.sh -c                 # clean rebuild
exp_scripts/build.sh -v                 # verbose
exp_scripts/build.sh METHOD=3           # switch method (triggers a clean rebuild)
exp_scripts/build.sh -t bench_restore   # build a specific target
```

Additional build targets:

```bash
make bench_restore                      # single-image restore latency benchmark
make bench_abs_delta                    # absolute-delta statistics benchmark (main method)
make bench_restore_pxdedup              # restore latency, PXDedup baseline
make bench_abs_delta_pxdedup            # absolute-delta statistics, PXDedup baseline
make bench_restore_recompress           # restore latency, jxl/jpegls/mlic baselines
make bench_restore_jxl                  # restore latency for jxl experiments (JXL decoded to pixels)
make bench_abs_delta_jpegls             # absolute-delta statistics, JPEG-LS baseline
make bench_restore_jpeg                 # restore latency, jpeg-re baseline
make bench_abs_delta_jpeg               # restore latency + absolute-delta statistics, jpeg-re baseline
make bench_restore_xdelta               # restore latency, xdelta3 baseline
make pxdedup-objs recompress-objs xdelta-objs
```

The overall binary layout after building:

```
bin/image_dedup                  main dedup/delta compressor + restorer
bin/bench_restore                latency benchmark (main method)
bin/bench_abs_delta              delta statistics benchmark (main method)
bin/bench_restore_pxdedup        latency benchmark (PXDedup baseline)
bin/bench_abs_delta_pxdedup      delta statistics benchmark (PXDedup baseline)
bin/bench_restore_recompress     latency benchmark (recompression baselines)
bin/bench_restore_jxl            latency benchmark (jxl experiments; JXL decode to pixels)
bin/bench_abs_delta_jpegls       delta statistics benchmark (JPEG-LS baseline)
bin/bench_restore_jpeg           latency benchmark (jpeg-re baseline)
bin/bench_abs_delta_jpeg         latency + delta statistics benchmark (jpeg-re baseline)
bin/bench_restore_xdelta         latency benchmark (xdelta3 baseline)
pxdedup/bin/pxdedup              PXDedup baseline
recompress/bin/recompress        recompression baselines
xdelta/bin/xdelta                xdelta3 baseline
iqa/bin/iqa                      PSNR / SSIM tool (built on demand by exp_scripts/iqa.sh)
```

## Running the pipeline

### Main method

```bash
# Compress a directory of JPEGs into .cmp delta files
./bin/image_dedup -c <input_dir> <output_dir> [-m auto|dct|pixel] [--base-codec none|jxl|jpegls]

# Restore: input may be a whole directory (recursive) or a single .cmp file
./bin/image_dedup -r <cmp_dir|file.cmp|base.jxl|base.jls> <restore_dir>
```

Compression strategies (`-m`):

- `auto` (default) — use a DCT-domain delta when the match is block-aligned and
  lossless; otherwise fall back to a quantized pixel-domain delta.
- `dct` — only store a DCT delta when it is lossless, otherwise leave the image uncompressed.
- `pixel` — always store a quantized pixel-domain delta once a match is found.

`--base-codec jxl` (alias `--jxl-base`) additionally stores base (uncompressed) images
as losslessly recompressed JPEG XL files, which makes the output self-contained and
every image compressed. `--base-codec jpegls` stores bases as near-lossless JPEG-LS
(three-plane CharLS, error bound `Near = DELTA_QUANT_DIV - 1`; pixel-decoding methods
only): bases become lossy references, children use the quantized pixel delta, and
abandoned compressions keep the original file. Restore auto-detects `.jxl`/`.jls`
bases by extension.

### Baselines

```bash
# PXDedup-style fingerprint dedup
exp_scripts/pxdedup.sh -i <input_dir> -o <output_dir>

# Recompression baselines (naive | jxl | jpegls | mlic, *_restore to decode)
exp_scripts/recompress.sh -m jxl    -i <input_dir> -o <output_dir>
exp_scripts/recompress.sh -m jpegls -q 10 -i <input_dir> -o <output_dir>
exp_scripts/recompress.sh -m mlic   -q 6  -i <input_dir> -o <output_dir>

# File-level delta baseline
xdelta/bin/xdelta -c <input_dir> <output_dir>
```

The DLPR learned codec and GPU MLIC++ support (`recompress -m dlpr`) live on the
`gpu_test` branch, and the ImageDelta+XFeat local-feature baseline lives on
`xfeat_baseline`.

### Image quality assessment

```bash
exp_scripts/iqa.sh -i <restore_dir> -o <original_dir> -m psnr|ssim|alex|vgg|squeeze|diff \
                   [-b <total_images> | -B]
```

`-b` reconstructs the number of base images from the dataset size, `-B` classifies base
images by bit-exact comparison with the original files. Both also report statistics for
the "with base" view used in the paper.

### Benchmarks

```bash
# Restore latency: per-image cold restore, box-plot statistics
exp_scripts/run_restore.sh -B -d <cmp_dir> -o <restore_dir> [-c <samples.csv>] [-n <reps>]

# Delta statistics for the main method: restores every .cmp and compares the
# in-memory reconstruction against the original images (skipping re-encode/write
# unless -o is given)
./bin/bench_abs_delta -d <cmp_dir> -i <original_dir> [-o <restore_dir> -r <latency_summary>] \
                      [-s <summary>] [-c <per_image.csv>] [-g <histogram.csv>] [-w <warmup>]
```

## Datasets

The evaluation in the paper uses **three large JPEG collections** plus **two controlled
benchmarks**. All of them can be reconstructed with the scripts in `data/`; the paths used
by `exp_scripts/realworld/*.sh` are `${HOME}/data/...`, and `DATASET_PATHS` in those
scripts can be edited if you store them elsewhere.

| Dataset | Size | Source | Preparation |
| --- | --- | --- | --- |
| `imagepulsev2` | 226,118 | DiffSynth-Studio ImagePulseV2-Edit (Hugging Face) | `data/download-imagepulsev2.py <Name>` (HumanFace, AddRemove, Crop, Change) + `data/png2jpg.py` |
| `seed-data-edit` | 204,408 | AILab-CVC SEED-Data-Edit (Hugging Face) | `data/download-seed-data-edit.py --parts 2 3` + `data/preprocess-seed-data-edit.py` |
| `mix` | 285,133 | Open Images images plus synthesized edits | `data/synthesize_overlay.py`, `data/synthesize_crop.py`, `data/synthesize_mix_edit.py` |

The download scripts default to the `hf-mirror.com` mirror; set `HF_ENDPOINT=https://huggingface.co`
to fetch from the official endpoint instead.

The two controlled benchmarks are synthetic Open Images splits generated with
`data/synthesize_oi_dct.py` (quality drop and overlay) and `data/synthesize_oi_pixel.py`
(quality drop, crop, rotation and flip). Both accept `--input`, `--output`, `--seed` and
`--limit`, and the experiment scripts expect them under `${HOME}/data/syn_oi/{dct,pixel}`:

```bash
python3 data/synthesize_oi_dct.py   --input <oi_validation_low_dir>  --output ~/data/syn_oi/dct
python3 data/synthesize_oi_pixel.py --input <oi_validation_high_dir> --output ~/data/syn_oi/pixel
```

`data/` additionally contains helper scripts for the other edit datasets that were
explored during development (MagicBrush export, DEAL-300K export, ULTRA-Edit, and a
generic `png2jpg.py` / `jpeg_recompress.py` converter).

Small subsets of 1,000 images are available for smoke tests:

```bash
python3 data/make_tiny_dataset.py --force            # -> ~/data/tiny_datasets/<dataset>
python3 data/make_tiny_dataset.py --force --symlink  # cheaper, symlinks instead of copies
```

`data/make_tiny_dataset.py` is deterministic (file-mtime ordering, no randomness), so the
tiny datasets are reproducible.

## Reproducing the experiments

Every figure pipeline lives in `exp_scripts/`. All scripts must be run from the repository
root and take `-q <iqa method>` plus an optional `-d <dataset>` selection.

```bash
# Main method on real-world datasets (Compress -> restore latency -> IQA)
exp_scripts/realworld/compass.sh -q psnr,ssim -d mix,seed-data-edit

# Each baseline on the same datasets
exp_scripts/realworld/pxdedup.sh -q psnr
exp_scripts/realworld/imdedup.sh -q psnr
exp_scripts/realworld/jxl.sh     -q psnr     # lossless: latency to pixels; IQA counted as perfect, not computed
exp_scripts/realworld/jls.sh     -q psnr     # JPEG-LS, NEAR = 9 (configurable NEAR_LOSSLESS array)
exp_scripts/realworld/mlic.sh    -q psnr
exp_scripts/realworld/xdelta.sh  -q psnr

# Sensitivity studies
exp_scripts/feature_num/feature_num.sh -q psnr      # NUM_FEATURES sweep
exp_scripts/compress_mode/compress_mode.sh -q psnr  # auto | dct | pixel
exp_scripts/chain_len/chain_len.sh -q psnr          # CHAIN_MAX_DEPTH sweep

# Absolute-delta statistics
exp_scripts/abs_delta/compass.sh     -q psnr
exp_scripts/abs_delta/imdedup.sh     -q psnr
exp_scripts/abs_delta/pxdedup.sh     -q psnr
exp_scripts/abs_delta/jls.sh         -q psnr
exp_scripts/abs_delta/jls_base.sh    -q psnr
exp_scripts/abs_delta/jxl.sh         -q psnr
exp_scripts/abs_delta/jxl_base.sh    -q psnr
exp_scripts/abs_delta/jxl_base_dct.sh -q psnr
exp_scripts/abs_delta/xdelta.sh      -q psnr
exp_scripts/abs_delta/jpeg_re.sh     -q psnr

# Synthetic Open Images evaluation
exp_scripts/syn_oi_dct/syn_oi_dct.sh
exp_scripts/syn_oi_pixel/syn_oi_pixel.sh
```

Results are written under the dataset directory in the current working directory
(`EXP_DIR=<dir>` overrides the root), grouped per method, so different methods never
overwrite each other:

```
<EXP_DIR>/<dataset>/compress/                    compressed outputs (.cmp)
<EXP_DIR>/<dataset>/restore/                     restored images (for IQA)
<EXP_DIR>/<dataset>/<method>/compress_results/   compression logs and statistics
<EXP_DIR>/<dataset>/<method>/restore_results/    restore-latency box-plot summary
<EXP_DIR>/<dataset>/<method>/iqa_results/        IQA summaries
```

The plotting scripts (`exp_scripts/realworld/plot_realworld*.py`, etc.) read those
directories and produce the paper figures.

### Quick end-to-end smoke test

```bash
# 1. Prepare a tiny dataset
python3 data/make_tiny_dataset.py --force --symlink

# 2. Build and compress
exp_scripts/build.sh
exp_scripts/run_compress.sh -d ~/data/tiny_datasets/mix -o /tmp/mix_cmp

# 3. Restore with latency statistics
exp_scripts/run_restore.sh -B -d /tmp/mix_cmp -o /tmp/mix_restore

# 4. Evaluate
exp_scripts/iqa.sh -i /tmp/mix_restore -o ~/data/tiny_datasets/mix -m psnr
```

## Notes

- All compression is done in the JPEG DCT domain whenever possible, so the pipeline is
  bit-exact reversible when the DCT delta path is taken; the pixel-domain path quantizes
  the residual by `DELTA_QUANT_DIV`.
- `config.mk` is the single source of truth for experiment parameters. The build system
  tracks the full macro set in `obj/.build_flags`, so changing `config.mk` (or passing
  `make VAR=value`) automatically rebuilds everything that depends on it.
- Memory usage of the in-memory feature index is bounded by `ITEM_TABLE_MAX_MEMORY`
  (bytes). `exp_scripts/build.sh` derives it from the machine memory; pass it explicitly
  on machines where `/proc/meminfo` is not representative.
- The MLIC++ recompression baseline requires model checkpoints (`recompress/models/`) that
  are downloaded on first use and are not part of this repository.

## Third-party notices

- `xdelta/third_party/` contains headers and a static library from
  [xdelta3](https://github.com/jmacd/xdelta) 3.1.1, licensed under Apache-2.0.
- `recompress/mlic/` is a vendored, trimmed copy of the MLIC++ reference model code.
- libjpeg-turbo, libjxl and CharLS are used as external dependencies and are not
  redistributed here; see their licenses before redistribution.

## Citation

> **The Compass and the Anchor: Detecting and Compressing Edit-Induced Redundancy across
> Images**

The paper is currently under review. A BibTeX entry will be added here once it is
published.

## License

MIT — see [LICENSE](LICENSE).
