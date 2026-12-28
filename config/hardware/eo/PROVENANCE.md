# EO pinned resource catalog

The three FULLRM/DPR identity JSON files are unchanged copies from DAGTest
board/dag/identity on 2026-12-27. SHA256SUMS records this local asset snapshot.
resident_catalog.json adds only mainline-2 numeric resource/function/config IDs;
its firmware names and hashes come from the original identity / loader contract.
No bitstream is copied, loaded, modified or asserted to be running by this file.

This is a resident admission catalog, NOT permission to load D_native with the
simple LinuxFpgaManagerDriver. That Driver does not implement Native Guard,
Writer isolation, post-load health and restoration. EO's native Driver refuses
CONFIG, and the process interlock blocks FPGA Manager while its Session exists.
An independently reviewed pre-NPU configuration workflow would be needed for
real D_native DPR; no such coordinator is implemented here.
