# EO deployment assets

Payloads are stored in the separate `eo` asset package, not Git. This provenance
and SHA256SUMS remain versioned. See `docs/repository_assets.md` for local restore;
missing models/data are not replaced by a mock or a different inference model.

Copied unchanged from DAGTest `board/` on 2026-12-27; file identities are in
`SHA256SUMS`. The model JSON/RAW, two source images, generated Host Cast table
and original node API initialization assets are retained. The native node API
loads reference assets at initialization, but this runner uses verify=0 and
never calls dag_reference_heads, dag_reference_input or dag_validate_save.

In Normal mode, NPU execution must produce current heads through the real Session before
Decode. ReferenceReplay is a separate opt-in r15 experiment: it still runs every
real node, writes private actual outputs and retains all resource safety gates,
but binds downstream inputs to verified read-only captures. The six raw heads
and model inputs come from the accepted TRY9 A/B/A archive (SHA256
0ae9d50b0c1f0fb389d1b4c709670e8c1596c0f2b96730763eb224a59ac84ae8).
The explicit identity/format manifest is config/applications/eo_reference.json;
new binary files under replay/ remain in the separate asset/deployment package,
not Git. CPU decode/mask references are derived once before the epoch with the
existing operators and sealed, then shared across Jobs. ReferenceReplay is not
end-to-end numerical acceptance. The unit-only CPU API
check explicitly verifies that Decode refuses an absent NPU result.

All runtime paths are relative to this deployed data directory; the adapter
changes cwd once before opening any EO session. A process must not change cwd
after initialization. No Python preparation or external source tree is needed.
Distribution outside the thesis environment requires the owner's permission.
