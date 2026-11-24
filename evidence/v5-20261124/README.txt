v5 candidate evidence (no game data, no generated guest code included; hashes only).
Unsigned APK = v4 APK with only classes.dex replaced and v4 signature files removed; versionCode/versionName and native libs unchanged from v4 (versionCode still 4).
hints: out_v5b.toml (42 entries). Generation under qemu with packaged v4 codegen; v4 reproduction diff: 0 body differences except sub_82466160 (equivalent tail call).
Tests: java-tests.txt (26 pass, Robolectric API33; TouchOverlayTest and CompilerTest excluded), vec.py host differential (114/118 pass x400), arm-run-output.txt ARM64 dlopen/descriptor check.
Signing recovery: derive.py derives an ECDSA P-256 key and keystore password from the vault seed (item TW2 v5 signing seed). cert.pem is the public signer certificate and MUST be kept; regenerating it changes signer identity. Seed never stored here.
