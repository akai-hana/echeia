<div align="center">

# Echeia

###### Decoupled low-latency real-time audio engine for interactive applications.

</div>

---

## Overview

Echeia is a small, portable C11 real-time audio engine for games, simulations,
tools, and other applications that need responsive audio without coupling
mixing to the main or simulation loop. It uses a lock-free command ring,
triple-buffered listener state, and sample-accurate sub-buffer timestamping.
Its mixer focuses on fast directional audio: pre-decoded float32 PCM, linear
resampling, priority-based voice management, distance attenuation, and
lightweight binaural spatialization (ITD + ILD) using OpenGL right-handed
coordinates.

Native backends are implemented for Linux PipeWire, Linux ALSA, Windows WASAPI,
and macOS CoreAudio, alongside a deterministic `OFFLINE` backend that drives the
exact same mixer core for tests and reproducible offline rendering. Thin Zig
bindings are included, and the project builds with CMake or Zig and installs
CMake package config and pkg-config metadata.

When no backend is available or initialization fails, `ech_create` still returns
a usable handle reporting `ECH_BACKEND_NONE` with an explanatory
`unavailable_reason`, so applications can run silently instead of failing to
start.

> [!NOTE]
> Echeia hasn't been extensively tested on platforms other than Linux, and the
> ALSA backend still needs verification on a system with ALSA development
> headers installed. I've tried my best through virtualization, but I might've
> missed something. Testers, issues and PRs for the ALSA, Windows and macOS
> backends are very welcome.
>
> PRs to add bindings to other languages are also appreciated.

## Contents

- [Overview](#overview)
- [Features](#features)
- [Known issues](#known-issues)
- [Build](#build)
- [Usage](#usage)
- [Behavior](#behavior)
- [Conventions](#conventions)
- [Contributing](#contributing)
- [Motivations](#motivations)
- [License](#license)

## Features

- Strict real-time contract: all persistent memory is allocated during
  `ech_create`; capture/render paths never allocate, free, lock, perform file
  I/O, or do unbounded work.
- Lock-free single-producer/single-consumer (SPSC) command ring holding 2048
  POD commands (`PLAY`, `STOP`, `STOP_ALL`, `UPDATE_VOICE`). Overflow is
  counted by `ech_dropped_commands` instead of blocking the simulation thread.
- Lock-free triple-buffered listener snapshot holding position, forward, and up
  vectors; the audio side derives the right vector.
- Monotonic nanosecond timestamps (`ech_now_ns`) compatible with Tactus's
  `tactus_now_ns`. A future play timestamp schedules the start at a
  sample-accurate offset inside the current or an upcoming render period.
- Fixed preallocated voice table (`max_voices`, default 64). Voices have
  time-invariant priority and a monotonic id that is never reused; higher
  priority wins when the table is full, with older start order breaking ties.
- Pre-decoded interleaved float32 PCM (mono or stereo), linear resampling and
  pitch, loop points, gain smoothing, and short fade-out on stop.
- Distance attenuation between `min_distance` and `max_distance`, stereo
  balance, and lightweight binaural spatialization: fractional ITD delay, ILD
  panning gains, per-ear head-shadow low-pass, and an elevation high shelf.
- Master gain, hard output clamping, non-finite cleanup, and denormal flushing
  in the final mix stage.
- Deterministic `OFFLINE` backend using the same core mixer as real audio
  callbacks, suitable for tests and automated spatial/timing checks.

| Backend | Platform | Notes |
|---|---|---|
| `ECH_BACKEND_OFFLINE` | Any | Explicit-only deterministic renderer; same core mixer as hardware callbacks |
| `ECH_BACKEND_PIPEWIRE` | Linux | Default `AUTO` candidate when PipeWire is compiled in; uses `PW_STREAM_FLAG_RT_PROCESS` |
| `ECH_BACKEND_ALSA` | Linux | Fallback `AUTO` candidate; requires ALSA development files |
| `ECH_BACKEND_WASAPI` | Windows | Shared-mode `IAudioClient3` low-latency stream with event callback |
| `ECH_BACKEND_COREAUDIO` | macOS | Default output AudioUnit render callback |
| `ECH_BACKEND_NONE` | Any | Silent fallback handle with `unavailable_reason` when no backend starts |

- Cursor-position updates (`ech_update_voice`) with per-sample smoothing, plus
  per-voice gain and pitch updates.
- CMake package config (`find_package(echeia CONFIG)`) and pkg-config metadata
  for easy C integration, plus a Zig build and thin Zig bindings.

## Known issues

**Platform testing**

- Linux PipeWire is the most exercised backend on the development machine.
- The Linux ALSA backend compiles only when ALSA development files are
  available; it has not been verified on hardware here yet.
- Windows WASAPI and macOS CoreAudio backends are implemented but have not been
  verified on real hardware. Testers and PRs are very welcome.
- The macOS backend relies on the system AudioToolbox, CoreAudio, and
  CoreFoundation frameworks; no third-party libraries are needed.

**PCM ownership and API scope**

- Echeia is zero-copy: the caller owns every PCM sample buffer and must keep it
  alive and unchanged for as long as any voice can still reference it. Echeia
  does not copy or free PCM memory in 0.1.0.
- Only pre-decoded float32 PCM is supported; there are no decoders, streaming
  sources, or seekable music files.
- The spatializer is intentionally first-order and lightweight: no HRTF
  convolution, reverb zones, occlusion, Doppler, or surround mixing.
- `ECH_BACKEND_NONE` handles remain valid for queries, listener/gain updates
  and command submission, but `ech_play` returns 0 and rendering is a no-op
  with no device output.
- Version 0.1.0 is early; the public API may change before 1.0.

## Build

Requires CMake 3.16+ or Zig 0.17.1+. Tested with CMake 4.5.1 and Zig 0.17.1.

Platform dependencies:

- **Linux**: `libpipewire-0.3` development files for the PipeWire backend and
  ALSA development files for the ALSA backend (`libpipewire-0.3-dev` and
  `libasound2-dev` on Debian/Ubuntu), plus pthreads and the C math library.
  Both CMake and Zig enable each backend when pkg-config finds it and
  gracefully disable missing optional backends. Pass `-Dpipewire=false` or
  `-Dalsa=false` to disable a backend explicitly, or `=true` to require it.
- **Windows**: WASAPI uses the standard Windows SDK COM interfaces and links
  `ole32`, `oleaut32`, and `uuid`; no third-party libraries are needed.
- **macOS**: CoreAudio uses the system `AudioToolbox`, `CoreAudio`, and
  `CoreFoundation` frameworks; no third-party libraries are needed.

### CMake

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

To use Echeia from another CMake project:

```cmake
add_subdirectory(echeia)
target_link_libraries(your_app PRIVATE echeia::echeia)
```

Tests are built only when Echeia is the top-level project; set
`ECHEIA_BUILD_TESTS` to override.

To install the static library, header, CMake package config, and pkg-config
file:

```sh
cmake --install build --prefix /usr/local
```

Consumers can then use either CMake:

```cmake
find_package(echeia CONFIG REQUIRED)
target_link_libraries(your_app PRIVATE echeia::echeia)
```

or pkg-config:

```sh
cc app.c $(pkg-config --cflags --libs echeia)
```

### Zig

To run the C and Zig tests, then build the static library and header into
`zig-out/`:

```sh
zig build test
zig build
```

Backend detection can be overridden explicitly, for example to test only the
core plus offline backend:

```sh
zig build test -Dpipewire=false -Dalsa=false
```

To add Echeia to a Zig project, declare it in `build.zig.zon`:

```zig
.dependencies = .{
    .echeia = .{
        .url = "git+https://github.com/akai-hana/echeia#<commit>",
        .hash = "<hash>",
    },
},
```

Running `zig fetch --save` with that URL fills in the hash. Then import the
module in `build.zig`:

```zig
const echeia_dep = b.dependency("echeia", .{
    .target = target,
    .optimize = optimize,
});
exe.root_module.addImport("echeia", echeia_dep.module("echeia"));
```

The module includes the C sources, the target-appropriate platform backend,
and its system libraries. The C header is exposed as
`@import("echeia").c`, and the binding also exposes type aliases, backend and
update constants, version constants, and thin wrappers around the C API.

## Usage

Create an engine with the `AUTO` backend (the default) to open the platform's
default audio device, or select `ECH_BACKEND_OFFLINE` for deterministic
rendering without hardware. Always inspect capabilities after creation: a
`NONE` backend is a valid silent fallback, not a crash.

### C

```c
#include <echeia.h>
#include <stdio.h>

int main(void) {
    ech_config config = ech_config_default();
    /* config.backend = ECH_BACKEND_OFFLINE; for hardware-less rendering. */
    config.app_name = "my_app";
    config.sample_rate = 48000;
    config.buffer_frames = 256;
    config.max_voices = 64;

    ech *engine = ech_create(&config);
    if (!engine) {
        return 1; /* Invalid explicit backend or allocation failure. */
    }

    const ech_capabilities *caps = ech_capabilities_get(engine);
    if (caps->backend == ECH_BACKEND_NONE) {
        fprintf(stderr, "audio unavailable: %s\n", caps->unavailable_reason);
        /* Keep going: ech_play returns 0 and the application stays silent. */
    }

    /* Caller-owned interleaved float32 PCM; keep it alive while referenced. */
    static const float mono_pcm[] = {
        /* ... decoded frames ... */
    };
    ech_pcm pcm = {
        .samples = mono_pcm,
        .frame_count = 0,
        .sample_rate = 48000,
        .channels = 1,
        .looped = 0,
        .loop_start = 0,
        .loop_end = 0,
    };

    ech_play_desc desc = ech_play_desc_default();
    desc.pcm = &pcm;
    desc.position = (ech_vec3){ .x = 2.0f, .y = 0.0f, .z = -1.0f };
    desc.gain = 0.8f;
    desc.pitch = 1.0f;
    desc.spatial = 1;

    /* Immediate play, or pass a future ech_now_ns()-based timestamp for
     * sample-accurate sub-buffer scheduling. */
    ech_voice voice = ech_play(engine, &desc, ech_now_ns());

    /* Later, from the simulation thread: move the source and change gain. */
    ech_voice_update update = {0};
    update.flags = ECH_UPDATE_POSITION | ECH_UPDATE_GAIN;
    update.position = (ech_vec3){ .x = 1.0f, .y = 0.0f, .z = -1.0f };
    update.gain = 0.5f;
    ech_update_voice(engine, voice, &update);

    /* Listener updates use OpenGL right-handed world space:
     * +X right, +Y up, -Z forward. */
    ech_listener listener = {
        .position = { .x = 0.0f, .y = 1.7f, .z = 0.0f },
        .forward = { .x = 0.0f, .y = 0.0f, .z = -1.0f },
        .up = { .x = 0.0f, .y = 1.0f, .z = 0.0f },
    };
    ech_set_listener(engine, &listener);
    ech_set_master_gain(engine, 0.8f);

    if (voice) {
        ech_stop(engine, voice);
    }

    ech_destroy(engine);
    return 0;
}
```

For deterministic offline rendering (for example in tests):

```c
float out[256 * 2]; /* interleaved stereo float32 */
int status = ech_offline_render(engine, out, 256, ech_now_ns());
/* status == ECH_OK, or ECH_ERR_UNSUPPORTED when backend != OFFLINE. */
```

### Zig

```zig
const std = @import("std");
const echeia = @import("echeia");

pub fn main() !void {
    var cfg = echeia.defaultConfig();
    cfg.backend = echeia.backend_offline; // or backend_auto
    cfg.app_name = "my_app";

    const engine = echeia.create(&cfg) orelse return error.CreateFailed;
    defer echeia.destroy(engine);

    const caps = echeia.capabilities(engine);
    if (caps.backend == echeia.backend_none) {
        std.debug.print("audio unavailable: {s}\n", .{echeia.cString(caps.unavailable_reason)});
    }

    const samples = [_]f32{ 1.0, 0.0, -1.0, 0.0 };
    var pcm: echeia.Pcm = .{};
    pcm.samples = &samples;
    pcm.frame_count = samples.len;
    pcm.sample_rate = 48000;
    pcm.channels = 1;

    var desc = echeia.defaultPlayDesc();
    desc.pcm = &pcm;
    desc.position = .{ .x = 2.0, .y = 0.0, .z = -1.0 };
    desc.spatial = 1;

    const voice = echeia.play(engine, &desc, echeia.nowNs());
    _ = voice;

    var listener: echeia.Listener = .{};
    listener.position = .{ .x = 0.0, .y = 1.7, .z = 0.0 };
    listener.forward = .{ .x = 0.0, .y = 0.0, .z = -1.0 };
    listener.up = .{ .x = 0.0, .y = 1.0, .z = 0.0 };
    echeia.setListener(engine, &listener);
    echeia.setMasterGain(engine, 0.8);

    var out = std.mem.zeroes([256 * 2]f32);
    _ = echeia.offlineRender(engine, out[0..], echeia.nowNs());
}
```

## Behavior

| Operation | Thread | Behavior |
|---|---|---|
| `ech_create`, `ech_destroy` | One owner thread, startup/shutdown | Opens/starts or tears down the backend, allocates all persistent state; do not call concurrently with any other operation |
| `ech_play`, `ech_stop`, `ech_stop_all`, `ech_update_voice` | One producer (application/simulation) thread | Enqueue POD commands into the lock-free SPSC ring; never block on the audio thread |
| `ech_set_listener` | Same producer thread | Publishes the latest listener snapshot through a lock-free triple buffer |
| `ech_set_master_gain` | Any thread | Atomic scalar, clamped to `[0, 8]` |
| `ech_capabilities_get`, `ech_master_gain`, `ech_dropped_commands`, `ech_now_ns` | Any thread | Read-only queries / clock |
| Backend audio callback/thread | Real-time render thread | Drains commands, snapshots state, and calls the preallocated mixer; no allocation, locks, I/O, or logging |
| `ech_offline_render` | One render thread (not concurrent with `destroy`) | Runs the same mixer core synchronously into caller-provided stereo float32 output |

- Commands are applied in order on the audio thread. Voice ids are monotonic;
  stale ids from stopped or stolen voices are ignored.
- `timestamp_ns == 0` means immediate playback. A past timestamp starts at frame
  0 of the current period. A future timestamp delays the voice until the
  corresponding frame offset, including across render periods.
- `ech_play` returns 0 for invalid arguments, a `NONE` backend, or a full
  command ring. Ring overflow increments `ech_dropped_commands`.
- When the voice table is full, a new voice steals the lowest-priority active
  voice (ties broken by oldest start order) only if its priority is strictly
  higher; otherwise `ech_play` returns 0.
- `ech_offline_render` returns `ECH_OK` for an `OFFLINE` engine and
  `ECH_ERR_UNSUPPORTED` for other backends.
- Backend capability fields report the actual negotiated sample rate, nominal
  buffer frames, and configured maximum voice count.

## Conventions

- **Coordinates**: OpenGL right-handed world space, matching Veduta and
  Polychroma: `+X` right, `+Y` up, `-Z` forward. Listener input stores
  position, forward and up; right is derived as `normalize(cross(forward, up))`.
  Degenerate vectors fall back to the default or last valid basis.
- **Audio format**: internal engine format and device output are interleaved
  stereo float32 at the engine's negotiated sample rate. Caller PCM may be mono
  or stereo. Distances are in caller-chosen world units (conventionally
  meters), gains are linear scalars, and pitch is a positive playback-rate
  multiplier.
- **Timestamps**: monotonic nanoseconds from the same clock semantics as
  `ech_now_ns` and `tactus_now_ns` (`CLOCK_MONOTONIC` on Linux, QPC on Windows,
  mach time on macOS). The output period anchor represents the time of output
  frame 0 of the block.
- **PCM ownership**: Echeia stores only descriptor pointers to interleaved
  float32 samples. Keep buffers alive and immutable while any voice referencing
  them can still play, and do not free them before `ech_destroy`.
- **Voice updates**: `ech_voice_update.flags` selects position, gain, and/or
  pitch fields. Gain and pitch are sanitized to the same ranges as play
  descriptors; invalid pitch updates are ignored. Priority is fixed at play
  time.
- **Build integration**: identifiers use the `ech_`/`ECH_` prefix, sources use
  SPDX MPL-2.0 headers, and C builds are C11 with warnings enabled.

## Contributing

Issues, bug reports, and pull requests are welcome, especially hardware test
results for ALSA, Windows WASAPI, and macOS CoreAudio. When contributing:

- Keep the real-time audio path allocation-free, lock-free, non-blocking, and
  free of I/O or logging.
- Keep public API changes consistent with the `ech_`/`ECH_` naming and C11
  header style, and update tests and docs together.
- Run the C and Zig test suites before opening a PR:
  `cmake -S . -B build && cmake --build build && ctest --test-dir build --output-on-failure`
  and `zig build test`.

## Motivations

Echeia was built for [Polychroma](https://github.com/akai-hana) to replace
main-thread-polled raylib audio with a simulation-thread producer and a
real-time audio-thread consumer. Real-time applications such as games and
simulations frequently run rendering and simulation at variable frame rates
while audio must stay smooth and respond to movement without main-loop jank.
Moving decoding out of the render path and queuing value-based playback
commands through a lock-free ring keeps latency low and lets spatial/timing
behavior be verified deterministically with the OFFLINE backend.

It follows the sibling libraries Tactus (input) and Veduta (graphics) in its
plain C API, portable backend structure, build/packaging layout, and thin Zig
bindings.

## License

[Mozilla Public License 2.0](LICENSE) (MPL-2.0).

---

<div align="center">

</> w/ <3 @ [akai_hana](https://github.com/akai-hana)

</div>
