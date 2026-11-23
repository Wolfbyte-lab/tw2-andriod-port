# First Android test target

Owner-supplied target, 23 November 2026: POCO X3 Pro, 8 GB RAM, Android 13.
Official model specification: Snapdragon 860 / Adreno 640.
Source: https://www.po.co/global/product/poco-x3-pro/specs/

Build the future runtime for arm64-v8a. Do not infer usable RAM, Vulkan extensions,
driver quality or game frame rate from this model name. A 4 GB guest *virtual*
reservation is not proof that 4 GB physical RAM was allocated or is available.
Retain API 29 minimum initially; test the actual Android 13 storage/lifecycle behavior.
Do not enable a custom GPU driver without device validation, and do not change the
existing ARM feature flags based solely on this document.

## Input identification

Run `python3 tools/inspect_xex.py /path/to/default.xex` locally to inspect size,
SHA-256 and header metadata. This does not execute the game or invoke codegen.
Do not publish the game file. Keep reports private unless their disclosure has
been approved.

The SHA-256 alone is sufficient for an exact match against the known v1ab1 input.
If unknown, Title/Media ID, version and title-update state guide further work but
do not permit reusing fixed-address maps. A null known_exact_match is an unknown
build, not proof of an invalid file.

## Validation limits

The host tests cover the Java/JNI bridge signature, failed-load boot gate,
controller trigger forwarding, inspector parsing and synthetic .pdata extraction.
They do not compile an Android APK, execute guest code, validate a ReXGlue mapping,
or demonstrate game rendering. The current Vulkan presentation counter must not
be treated as a game frame rate.

Run the checks from the repository root:

```sh
python3 -m unittest discover -s tests -v
python3 tests/run_host_tests.py
```

The second command needs a host C++ compiler. Its Android/JNI stubs are isolated
under `tests/host-stubs` and are not production headers.

## Version gate

`tools/recomp_xex.py` now rejects an executable that does not exactly match the
upstream supported digest before generating files or rewriting any configuration.
This intentionally stops codegen for the current owner-supplied executable. It is
not a claim that this copy is corrupt. Its maps and hooks have not been validated.
Do not bypass this gate by substituting the new digest in an old version profile.
Build a separately validated profile first.

Even for the upstream supported digest, the existing generated registry returns
null for every function lookup. Its direct-codegen flag therefore remains false.
A successful generator process or a nonzero candidate-address count is not a
working runtime integration.
