# The Witcher 2 — native Android port (work in progress, help wanted)

The Xbox 360 version of *The Witcher 2: Assassins of Kings*, statically
recompiled to run natively on Android. This is **not an emulator**, not
Winlator, and not the PC version: the game's PowerPC code is translated to
ARM64 ahead of time, and its D3D9-like graphics path is intercepted by a
native Vulkan renderer.

> **Status: not finished, not properly playable yet.** Menus are fast and
> flicker-free, gameplay is upright with correct colour, but Geralt's
> movement stutters badly, checkerboard/haze artefacts remain, and audio is
> unreliable. There is **no proven root cause** for the remaining faults.
> This README is a handoff: everything measured so far, what has already
> been ruled out, and where a new contributor can actually help.

Developed from a phone (POCO X3 Pro, Snapdragon 860 / Adreno 640, 8 GB RAM,
Android 13). No game data is in this repository — you need your own copy of
the Xbox 360 game.

## How it fits together

- **Static recompilation** — ReXGlue translates ~119,700 guest functions
  (546 generated files) from the Xbox 360 executable to C++, compiled to
  ARM64. 343 renderer hooks intercept the game's own D3D device path.
- **Runtime** — ReXGlue provides the Xbox 360 system calls the game expects.
- **Renderer** — renut (descended from a Nintendo Switch/deko3d port,
  translated to Vulkan through a layer called plume). Switch/Maxwell
  immediate-mode assumptions meeting a tile-based Adreno GPU is the central
  tension of this project.
- **App** — a small Android launcher mounts your game folder, starts the
  runtime, and writes logs (`tw2-digest`, `tw2-renut`, `tw2-logcat-last`)
  to `Download/`.

Active development branch: **`ci/rexglue-sdk-pinned`** (build 701,
CI green, not yet device-tested). This README is mirrored on `main` so
visitors see current status; code development happens on the branch above.

## What works

- Menus: fast, smooth, flicker-free. This is a floor — do not regress it.
- New Game opening scene plays; gameplay (Geralt, world, HUD) upright since
  build 609, correct colour since build 628. Also a floor.
- Bundled Turnip Vulkan driver (Mesa 27.0.0-devel) is the proven driver on
  the test device; the system driver is not.

## Known faults (no proven root for any of them)

At least 3–4 separate causes are suspected. Honest estimate of a complete
fix in one build: **under 15%**.

1. **Movement stutter** (top priority). Build 700, Tutorial gameplay:
   ~13.5 new images/s in video while swaps run ~26/s. Swap interval p50
   38.4 ms (guest budget 33.3 ms), GPU timestamp p50 39.2 ms, record CPU
   18.7 ms, render busy 23.0 ms, present call 11.9 ms, ~1,735 draws/frame,
   58.3 render-pass begins and 148.8 barriers per frame, ~418 MB/frame of
   load+store attachment traffic before UBWC. Pre-committed pure gates
   (GPU-only / record-only / queueing-only / guest-pacing-only) were all
   negative — the cost is distributed, majority unattributed.
2. **Checkerboard** on water/dock. Top candidate: chained BC1 guest packed
   mip tail (93.69% of guest-chain binds), estimated contributor 15–25%,
   not proven. BC3 sidecar deep-cap already engages; checkerboard persists.
3. **Haze / darkness / blur**, black AO (AO grey 207–218, lit 100%),
   stuck dialogue subtitle, camera rising into sky/fog, loading skull,
   black flash.
4. **Freeze after walking a while** — queue stalls 100 ms–1.1 s, major
   faults, present in baseline and every A/B; streaming/paging/descheduling
   shape, not caused by any single flag.
5. **Audio**: with Audio On, intro is silent then black/freeze. Intro audio
   is ADX inside a CRI USM movie (not XMA); observed ADX byte count ~67×
   the healthy rate = over-read against a non-consuming pool, silence
   downstream, no submitted/peak PCM. A finished port must not ship with
   sound off.

## Evidence already gathered (please don't re-derive these)

Device A/B tests, one flag at a time, log must prove engagement:

- **Dynamic resolution** 720→576 lines, GPU field under budget, movement
  unchanged → graphics-lightening is dead as a movement fix.
- **Repeat-draw serve** (`tw2-repeat-vulkan.txt`): engaged, served 485,079
  draws over 960 heavy frames, record saving 0.4–1.8 ms, screen unchanged
  → closed as a movement lever; keep opt-in only.
- **Pass-merge deferral** (`tw2-pass-merge-defer.txt`): mechanism ran,
  merged **0** passes (same-framebuffer = 0 throughout), GPU time unmoved.
- **Flag-file stat tax** measured 2.9–3.4 ms/frame (~2,175 stat calls/s
  under a mutex over FUSE shared storage). Build 701 latches flag answers
  at boot; it is built and CI-green but **not yet device-tested** — that
  test (Reset → Play → Tutorial ~1 min, log should show `[flag-latch] ON`
  and flag_ms near zero) is the single most useful next data point.
- Priced slices (models, overlaps exist — do not double-count):
  FillTextures 1.3–3.0 ms, cached-stream hash 0.8–2.5 ms, descriptor
  0.1–0.6 ms, pipeline 0.1–0.5 ms, barrier record 0.1–0.3 ms CPU, total
  elidable pass/barrier GPU work 0.5–3.5 ms. Identified non-overlap total
  ~5–9 ms of 27–39 ms busy.

## Dead list — already ruled out, do not re-suggest

Graphics-lightening/DRS as movement fix · repeat-draw serve (default-on) ·
pass-merge deferral as shipped · display_sync · pacing limiter as shipped ·
sampler-LOD opening · dropped async draws · interpreted `lwarx`/`stwcx`
(zero calls in logs; gameplay is compiled) · PushFloatConstants (deko3d-only,
dead on Vulkan) · timeline semaphores (API absent in code) · FXAA toggle
(dead on Vulkan) · descriptor buffer on Turnip · parallel recording ·
alpha-cutout default-on · R/B channel narrowing · MSAA · depth-clear 1.0
(z-to-0.0 is intended) · ResolvedAlias decline default-on · guest
scene-resolution hooks (dead/fake; host DRS is what moves targets) ·
`tw2-frame-readback.flag` (freezes the phone) · `tw2-audio-no-boot-gate.txt`.

A mechanism engaging in a log is **not** a screen fix — that lesson cost
dozens of builds (634–700 each left the picture essentially unchanged).
Any claim needs a device log plus the tester's screen verdict.

## Building

Builds run on GitHub Actions: `.github/workflows/build.yml`, triggered on
push to `main` / `ci/rexglue-sdk-pinned` or manually
(`workflow_dispatch`). It installs Android NDK r30, fetches the pinned
ReXGlue SDK, recompiles the game code, bundles a Turnip driver, and uploads
the `Witcher2-Android-Port-arm64` APK artifact (~74 MB, debug-signed — you
may need to uninstall a previous build first).

**Fork caveat, stated plainly:** codegen needs the game's executable, which
is fetched from a private data repository using a secret
(`TW2_DATA_TOKEN`) that forks don't have, and signing uses keystore
secrets. A fresh fork's CI will therefore fail at the game-image step
unless you supply your own legally obtained copy and wire it in yourself.
Game data must never be committed to this public repo. Making the build
reproducible from a user's own game copy is itself a welcome contribution.

## Testing on device

- Game folder: `/storage/emulated/0/Download/1/Witcher2/` on the test
  device; logs land in `Download/`.
- Baseline first: launcher **Reset → Play → Tutorial ~1 minute**, send log
  + screen verdict. Audio and DRS are separate runs, never combined.
- Flag files are empty files in the game folder toggling behaviour. Since
  build 701, flag answers are latched at boot: place flags **before**
  opening the game, restart between A/B runs, one flag at a time, and
  remove A/B flags afterwards.
- Judge movement on screen, not only on paper numbers; report every lane
  (movement / checkerboard / haze / audio / camera), including untouched
  ones.

## Where help is most valuable

1. Device-test build 701's flag-latch (above) on any Adreno device and
   report swap/record/GPU numbers plus screen verdict.
2. A load/store/liveness redesign for plume's pass breaks (every
   framebuffer switch STOREs then LOADs attachments; sampled-later
   correctness is the hard part) — priced honestly, with arithmetic.
3. BC1 packed-tail handling: correct chain generation, memory cost under
   the 144 MiB sidecar cap (BC3 already holds 61 MiB), alpha-cutout risk.
4. Audio first-signal-loss stage: demux → ADX decode → voice pool → mixer
   → AAudio, with a counter and threshold per stage.
5. Reproducible builds from a user's own game copy (see fork caveat).

Please open an issue with your device, driver, log, and what you saw on
screen before proposing a fix — and check the dead list first.

## Legal

Fan project, not affiliated with CD PROJEKT RED or Microsoft. No game data,
assets, or executable are included or distributed here; you must supply
your own legally obtained copy of the Xbox 360 game. No licence file yet —
contributions are welcome, but ask before reusing code elsewhere.
