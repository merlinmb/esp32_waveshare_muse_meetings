# tinyasr (Oído engine)

Copy of `esp32/components/tinyasr/` (sources and `include/`) from
[lokutor-ai/oido](https://github.com/lokutor-ai/oido), commit `c8d60325ba8bffd4bad65a9ac63c713ee64d1aae`.

- Code: GNU GPL v3 (`LICENSE`). Model files (`.tnm`, `.tlm`) are not included here; they are licensed separately
  (CC BY-NC-SA 4.0 plus Lokutor's terms for `oido_v2b.tnm` / `oido_v2.tlm`).
- Build flags match the component's `CMakeLists.txt` (`-O2 -ffp-contract=off`). `-include sdkconfig.h` is added
  because Arduino builds don't pass `CONFIG_IDF_TARGET_ESP32S3` on the command line, and `kernels.c` needs it to
  enable the ESP32-S3 PIE SIMD kernels and the D-cache weight preload.

Local changes:
- `tinyasr_lm.c`: the beam / top-k limits `MAXB` / `MAXK` (16 / 16) can be set from the build (`TASR_LM_MAXB`,
  `TASR_LM_MAXK`); `library.json` sets 4 / 4, enough for the beam 2 / top-k 3 used here, which shrinks
  `tasr_decoder_step`'s stack frame from 15.5 KB to about 1.5 KB.
- `tasr_nemo.c` builds `tasr_nemo_stream_new` (a one-time setup function) at `-O1` under GCC < 9, because the
  Arduino-ESP32 2.x toolchain (xtensa GCC 8.4) hits an internal compiler error on it at `-O2`.
- `tasr_nemo.c/.h`: added `tasr_nemo_stream_work_sizes` / `tasr_nemo_stream_swap_work`, so the firmware can lend the
  layer GEMM work buffers (weight tile, accumulators, activation rows; ~27 KB) internal SRAM for one utterance only.

To update: copy the files again from the oido repository and update the commit above.
