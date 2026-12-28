# SAR node-input reference assets

Binary assets and generated frames.csv are provided as a separate `sar-reference`
package, not Git payloads. Local copies are retained. Versioned provenance,
manifest and SHA256 lists still describe them; see `docs/repository_assets.md`.

This directory contains frozen stage outputs used **only as subsequent-node inputs**
in ReferenceReplay. Actual CPU/FPGA execution outputs remain separate per Job.
No reference asset is an execution-completion signal or a replacement for DMA.

Source: the existing accepted assets indexed by DAGTest `board/sar/inputs.json`.
The exact source index, accepted-stage contract and historical verification evidence
are preserved in `config/applications/csa/references/`. The source index SHA256 is
`e2659dfc50a6c51bb89bc607b7b5c32e21fe975aac98ee13b90dc8bc1551cf96`.
The preparation script cross-checks S2 through S10 against the independently frozen
accepted-stage contract. It does not run the current post-DPR FFT hardware.

S2 through S10 retain the accepted fixed-point/CModel byte representation. The four
`*_CPU_math.bin` assets are independent long-double/RNE CPU references, **not**
FPGA bit-exact replacements. They are not loaded as runtime inputs.
S11_Merge is the lossless column-to-row permutation of frozen S10, not a new FFT
result. Five shared initial inputs/coefficients/gains remain in `data/sar/`.

See `config/applications/csa/references/manifest.json` for all 19 assets, all 31
node/Batch slices, source descriptions, layout/gain policy and preparation hashes.
`frames.csv` contains 49,384 indexed frame records with byte ranges and SHA256.
Local `SHA256SUMS` verifies this directory; the manifest also verifies shared assets.

No claim is made that ReferenceReplay proves complete SAR numerical correctness,
arbitrary CPU/FPGA mixed-chain equivalence or post-reconfiguration FFT correctness.
Dataset redistribution/use rights remain subject to project-owner confirmation.
