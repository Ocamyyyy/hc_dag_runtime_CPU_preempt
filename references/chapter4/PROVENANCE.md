# Frozen dual-Soft handoff

Repository: https://github.com/Ocamyyyy/research2-v2
Annotated tag: chapter4-formal-dual-soft-20261229
Tag object: ada43929969211d6f1d5c58f60449032bf8f3977
Release commit: 51323ca00819b0d93b9d08925987faafca226166
Algorithm source commit in the package: 935d289f65eeee7122b74fe019c458a7202c3321

The portable handoff directory is copied byte-for-byte, 79 manifest payloads,
3.8 MiB in total. README, adaptation contract, immutable reference source,
parameters and published model benchmark are audit/differential references,
not runtime Python dependencies. CMake never executes or links the Python
simulator/optimizer. No large dataset, SDK, model or bitstream is included.

The upstream verifier returned VERIFIED for all payload SHA256, checksum-list,
canonical interface digest and required-schema/source/graph checks. Ubuntu's
Python 3.8 lacks Path.is_relative_to; only that standard-library compatibility
predicate was supplied at execution time. Upstream files were not changed.
This is not full JSONSchema evaluation or hardware qualification.

The upstream repository has no root license file at this release. Localization
is user-authorized for the thesis; this document does not grant redistribution
rights or upgrade model-only timing assumptions to board certification.
