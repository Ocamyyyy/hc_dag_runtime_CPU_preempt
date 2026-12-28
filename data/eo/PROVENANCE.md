# EO deployment assets

Payloads are stored in the separate `eo` asset package, not Git. This provenance
and SHA256SUMS remain versioned. See `docs/repository_assets.md` for local restore;
missing models/data are not replaced by a mock or a different inference model.

Copied unchanged from DAGTest `board/` on 2026-12-27; file identities are in
`SHA256SUMS`. The model JSON/RAW, two source images, generated Host Cast table
and original node API initialization assets are retained. The native node API
loads reference assets at initialization, but this runner uses verify=0 and
never calls dag_reference_heads, dag_reference_input or dag_validate_save.

NPU execution must produce current heads through the real Session before
Decode. Golden heads are not substituted for output. The unit-only CPU API
check explicitly verifies that Decode refuses an absent NPU result.

All runtime paths are relative to this deployed data directory; the adapter
changes cwd once before opening any EO session. A process must not change cwd
after initialization. No Python preparation or external source tree is needed.
Distribution outside the thesis environment requires the owner's permission.
