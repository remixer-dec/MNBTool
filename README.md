# M&BTool

![Android 7+](https://img.shields.io/badge/Android-7%2B-3DDC84?logo=android&logoColor=white)
![Linux arm64](https://img.shields.io/badge/Linux-arm64-FCC624?logo=linux&logoColor=black)
[![Version: 4.6](https://img.shields.io/badge/Version-4.6-blue)](https://remixer-dec.github.io/MNBTool/web/en/changelog/)
![Updated: December 31, 2026](https://img.shields.io/badge/Updated-December%2031%2C%202026-blue)
![Translations: en, ar, cs, de, es, fa, fr, he, hu, id, it, ja, ko, pl, pt, ru, th, tr, ur, vi, zh](https://img.shields.io/badge/Translations-en%20ar%20cs%20de%20es%20fa%20fr%20he%20hu%20id%20it%20ja%20ko%20pl%20pt%20ru%20th%20tr%20ur%20vi%20zh-blue)

[**M&BTool**](https://remixer-dec.github.io/MNBTool/) is a custom unofficial
launcher and an engine-mod platform for Mount & Blade: Warband on Android,
Linux Handhelds and VR, with the engine statically recompiled to support modern
devices. It requires your own copy of the game and does not ship assets
required to play the game. You need to obtain them from places like
[Steam](https://store.steampowered.com/app/48700/Mount__Blade_Warband/) or
[GoG](https://www.gog.com/en/game/mount_blade_warband).

The ARM64 build comes from [**ARMport**](https://github.com/remixer-dec/ARMPORT), a separate ARMv7 → AArch64 static
recompiler written from scratch. It takes only the `.so` and needs no JIT or
interpreter. It maps every cross-library call, prelinks at fixed addresses,
emits AArch64 with host thunks for libc, GL and JNI, and statically proves that
each original instruction is covered exactly once. Integer, memory,
floating-point (rounding and exception flags included) and control-flow
behaviour is qualified against a real ARMv7 phone, with a verdict per
instruction address. Multiple optimization stages significantly reduce
translation overhead.

### ModFramework

Mods run on [**ModFramework**](modframework/README.md), a unified framework for both architectures that
handles compatibility, conflict resolution and sandboxing. A mod package ships
ARMv7 and ARM64 `ET_REL` objects, which **a custom ELF loader** runs behind a
versioned C ABI. Before launch, a planner orders chained, replacing and
exclusive hooks and resolves overlapping patches. Java components run in a
statically checked sandbox or with the player's approval. By design, for
developer convenience, **one source tree builds for both ABIs**, as a package
or a built-in.

Native 64-bit mods work directly with the game's memory. Its data layout is
preserved, 4-byte pointers included, and the build converts every game address
to a native pointer automatically. Call adapters are generated from function
signatures recovered by an ARMv7 compile, while SafeStack keeps address-taken
locals visible to the game. A direct-hook read costs **one `ldr`**, and a
checked read **about 4 ns**. **Textures get room beyond the 32-bit 4 GiB
limit:** their working buffers live in native 64-bit memory, which leaves more
address space to the game and makes room for large modules.

For performance-critical places, ModFramework adds direct ARMv8 hooks: an
ARM64-only fast path that branches straight from translated code into the mod,
built from the same source as the ARMv7 hook. The hook executor no longer looks
up emulated TLS, and `libthreadbooster` (the only library built for a higher
SDK, routed to on supported devices) brings native ELF TLS to Android 10+ while
the app still supports Android 7. A declined direct hook fell **from 24 ns to
0.15 ns**, and ordinary hook entry **from 28 ns to 10 ns**.

On top of this sit **48 built-in mods**: crash fixes, PC engine parity,
shadows, depth precision, gamma, shader compatibility, touch, gamepad and
keyboard input, localization and GUI rescaling, TTS for dialogs and STT for
orders, and custom multiplayer servers.

### Performance

The engine's hot paths are rewritten in C++ and NEON (SIMD on 128-bit
vector registers: 16 on ARMv7, 32 on ARMv8). Table and index lookups replace
per-call linear scans, and module scripts run on a **native script VM**.
Rewrites are differential-tested against the original code to maintain parity.
With this and the other performance mods, the game holds **a stable 120 FPS in
most scenes**.

On supported Snapdragon chips, optional DSP/NPU acceleration moves work onto
the Hexagon processor: persistent workers on its 1024-bit HVX vector units
filter neighbours for battle AI and expand texture transcoding throughput
during loading.

Startup work is batched within a frame budget and runs in parallel: worker
threads prefetch files into the page cache in the order the engine reads them,
textures are requested early, and texture transcoding and shader builds spread
across CPU cores. [**Retexcon**](https://github.com/remixer-dec/retexcon), a
library built from scratch that works about **2× faster** than [Arm's official
implementation](https://github.com/ARM-software/astc-encoder), converts and
transcodes DXT/BC textures on the device into widely supported formats such as
ASTC and ETC2, and the results are cached in app-private storage, which avoids
SAF/Scoped Storage overhead. **Launch to menu is about 7× faster.**

### Audio

The game's audio is improved via a native mixer written on top of
[miniaudio](https://miniaud.io/). Headphones get binaural 3D sound through a
second-order ambisonic bus and SADIE II HRTF filters, so filtering cost does
not grow with the number of voices. Room reverb is measured from the scene's
collision geometry, first-person view adds helmet acoustics based on the
equipped helm, and footsteps reflect the sound of each surface.

### Graphics

Temporal anti-aliasing has its own motion tracking. Still scenery is
reprojected from depth and camera movement, while moving objects get per-pixel
motion vectors: their bone and mesh matrices are taken from the engine's render
records, matched with the previous frame's and applied through hit capsules and
bounding boxes, without redrawing meshes or patching game shaders. This **cut
the median motion error on moving figures from 1.24 px to 0.02 px**. Effects
without usable motion go into a reactive mask, so old frames don't smear them.
It can also upscale from a lower render resolution, with Qualcomm's [Snapdragon
GSR 2](https://github.com/SnapdragonGameStudios/snapdragon-gsr) as an
alternative upscaler.

### Virtual Reality

**VR mode** adds stereo first-person rendering with head-tracked aiming, on
OpenXR headsets such as Oculus Quest and Steam Frame, or a phone in a
Cardboard-style viewer, without any Google libraries. It has its own
lens-distortion compositor with asynchronous timewarp. Motion controls carry
the direction of your swing straight into combat.

### Making mods

To build a mod, take the [SDK and API guide](modframework/README.md), which
ships the headers, the build script, a [demo mod](modframework/demo-mod/) and
the [preshipped hook list](modframework/PRESHIPPED_HOOKS.txt). [Fire
Damage](mods/fire-damage/README.md) and [Water Physics &
Drowning](mods/water/README.md) are complete examples. ARMv7 builds work with
any 32-bit ARM compiler, while ARM64 needs NDK Clang and Python 3.9+:

```sh
export ANDROID_NDK_ROOT=/path/to/android-ndk
ANDROID_ABI=both ./modframework/build-mod.sh modframework/demo-mod
```

Coding agents can use the included [mod maker
skill](modframework/skills/mount-and-blade-warband-engine-mod-maker/SKILL.md).

This repository serves as the public library, the changelog and the home of the
ModFramework SDK source. Most game fixes are published here, while other
launcher sources remain closed to keep multiplayer fair and to stop bug reports
from splintering across modified builds.

Thanks to everyone who contributed with mods, ideas, feature requests, bug
reports, testing and localizations.
