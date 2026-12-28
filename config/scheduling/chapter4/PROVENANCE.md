# Chapter 4 pinned model input

Repository: https://github.com/Ocamyyyy/research2-v2
Branch: chapter4-real-pilot-handoff-20261228
Remote HEAD checked on 2026-12-28:
`8cddf3bcf70299b9098b9e36d494c21c979d5ca8`.

`runtime_interface.json` is an unmodified copy of
`experiments/real_heterogeneous/eo_priority/results/studies/natural_eo15_search64/soft_60000/runtime_interface.json`.
Its byte SHA256 is
`23a818c1c728888cf88f24cd02dc81d301129aaa02fd7ae88e479abd673870b0`.
`runtime_manager_v1.schema.json` is copied from that revision's interfaces directory.
The input's own `input_sha256` is the upstream canonical-JSON digest, NOT the file
digest above. C++ checks an explicitly supplied file digest and relevant protocol,
graph, mapping, timing and RTA fields; it is not a general JSON Schema validator.

`contracts/` is copied from the supplied `dagtest-rt-v1-pilot-20261227-r1` shared
delivery. Graphs, capabilities, Backend/Buffer contracts, environment and DPR
parameters match the reference branch byte-for-byte. The three
`node_execution_api.json` files are supplementary shared-delivery files absent
from the reference branch, not purported Git blobs from that branch.
SHA256SUMS records each localized file; original metadata paths are evidence
strings and are never used as external build/runtime source paths.

No Python scheduler, optimizer, simulator loop or RTA implementation is embedded
in the deployed program. The C++ port is traced to:

| Source | SHA256 |
|---|---|
| src/hard_schedule.py | e7ec58b1f46052bd3ed3b58ba0094cbdda9cdff812d98a0eaa1f1df0d84f8265 |
| src/unified_admission.py | b5d8b68107401f491624d151a9b79a49d01f54e9c621a6cf6bed6e4dd237a680 |
| src/policy.py | 7d94cbcbe355da5af55cfe366c5f5bcb6071553e80bdcdc0b629a2903096265a |
| src/hard_rta.py (read, not ported) | b22ec1493623ab608c93b8d78405ef0685fb96bbc1efd809e6fa8283b3489ad9 |

The upstream repository has no root license file in this checkout. This records
user-authorized internal thesis provenance, not a grant of redistribution rights.
SDK/model licenses remain governed by the existing vendor provenance.

Status remains `MODEL_ONLY_NOT_DEPLOYMENT_APPROVED`. Empirical maximum plus 25%
is not proven WCET. Power numbers are design-model estimates, not board energy
measurements. No hardware, search campaign or theoretical reclaim certification
was performed by this port.
