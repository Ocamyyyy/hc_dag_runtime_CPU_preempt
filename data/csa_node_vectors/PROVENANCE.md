# Small single-node input/reference assets

Copied byte-for-byte on 2026-12-08 from the frozen typed-DAG `vectors/` directory:

- `fft_2048_forward_b6_column0/input.bin`: raw quantized S2 input, no local
  per-frame expected output is available.
- `fft_4096_forward_b6_row0/`: S4 row-0 input and the frozen S5 expected frame.
- `m2_4096_s6_row0/`: raw S6 input, phase2 coefficients and expected M2 output.

`upstream-vector-manifest.json` is the original full provenance index; it also
describes vectors that are deliberately not copied into this minimal package.
The hashes of copied assets are in `SHA256SUMS`.

For an S7 node test, the raw `m2_4096_s6_row0/expected.bin` may be used as its
standalone S6 predecessor input; the formal adapter applies Gain32 exactly once.
There is no matching row-0 S7 expected output in this small package, so such a
run proves transfer/completion only until compared with the correct reference.
This is not a substitute for live dependency propagation in a complete DAG.

Do not use the upstream `ifft_4096_aa9` or `ifft_2048_b6_column0` prepared-input
vectors as raw CSA inputs: the stage's gain would be applied twice. No golden
file is used to manufacture execution completion or replace current output.
