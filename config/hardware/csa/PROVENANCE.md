# CSA runtime contract assets

`fft_hardware_contract.json` and `m2_hardware_contract.json` were copied without
modification from mainline-3 `config/hardware` on 2026-12-08. Their SHA256 values
are included in the hardware source manifest. No status or evidence fields were
changed or re-reviewed for this architecture milestone.

The board runner accepts `--fft-contract` and `--m2-contract` to use the actual
deployment copies. It applies the existing formal adapter's runtime validation;
it does not silently turn a repository template into a deployed identity.
