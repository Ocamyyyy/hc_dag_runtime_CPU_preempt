# Minimal real SAR inputs

Copied unchanged on 2026-12-27 from DAGTest `board/sar/data/`:
S2_input.bin, phase1.bin, phase2.bin, phase3.bin and gains.bin.
`SHA256SUMS` identifies this input-only package. No stage output or CPU
mathematical reference is included or used as a current execution result.

The frozen 30-node binder shares file-owned BufferStorage objects and global
Batch slices. Intermediate and final files are created exclusively in a new
run directory. S10 actual gain metadata is written separately. No coefficient
generation or FFT/M2 numerical method was changed. Distribution rights require
the project owner's confirmation.
