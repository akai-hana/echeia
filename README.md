# Echeia

Echeia is a small, portable C11 audio transport with replaceable renderers. It
targets applications that generate audio on a producer thread or ahead of time
and need deterministic, allocation-free rendering on an audio thread.

**Current release: 3.1.0**

## Design

Echeia separates two layers:

- The **transport** owns the backend connection, render clock and anchors, a
  bounded single-producer/single-consumer event ring, listener snapshots,
  master gain state, block chunking, and the final output guard. It owns no
  mixer, voice slots, spatializer, or per-voice ramp state.
- A **renderer** owns audio generation for each block. The built-in default
  renderer implements the voice API in `echeia.h` (pre-decoded PCM voices,
  voice stealing, distance attenuation, binaural panning, gain/pitch ramps,
  and dropped-voice accounting). Applications can replace it with a custom
  renderer implementing renderer ABI version 3.

The transport writes interleaved stereo float32 audio. Native realtime
backends are PipeWire and ALSA on Linux, WASAPI on Windows, and CoreAudio on
macOS. The `OFFLINE` backend drives the same transport and renderer path
synchronously for tests and reproducible output. Any backend that advertises
`ECH_BACKEND_FEATURE_MANUAL_RENDER` can be driven by `ech_render()`, which also
covers external-clock loops, audio worklets, consoles, and embedded callers.

All persistent resources, including the event ring and drain buffer, are
allocated during engine creation. Audio callbacks and `ech_render()` /
`ech_offline_render()` perform no allocation, locking, file I/O, or logging.

## Public headers

| Header | Purpose |
| --- | --- |
| `echeia.h` | Core transport, configuration, capabilities, listener/gain, pull rendering, voice API, lifecycle |
| `echeia_renderer.h` | Renderer ABI v3, compact render events, block callbacks, renderer diagnostics |
| `echeia_offline.h` | `ech_offline_render()` compatibility wrapper for the explicit `OFFLINE` backend |
| `echeia_backend.h` | Optional public backend seam and custom backend registration |
| `echeia_simple.h` | Optional process-wide single-engine convenience facade |
| `echeia_all.h` | Umbrella that includes all public headers |

Headers are independently includable in any order. `echeia.h` alone covers the
common transport and voice API, including pull rendering through `ech_render()`.
`ECH_API` provides symbol export annotations for shared libraries; Windows
static consumers define `ECH_STATIC`, while shared-library builds define
`ECH_BUILDING_LIBRARY` internally.

`ECH_HAS_DEFAULT_RENDERER` defaults to `1` in `echeia.h`. Builds that omit
the default renderer define it to `0`; `ech_has_default_renderer()` reports the
compiled setting at run time so installed consumers do not depend on a matching
compile definition.

## Build and install

### CMake

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
cmake --install build --prefix /desired/prefix
```

| Option | Values | Default | Meaning |
| --- | --- | --- | --- |
| `BUILD_SHARED_LIBS` | `ON`, `OFF` | `OFF` | Build a shared library instead of a static archive |
| `ECHEIA_ENABLE_DEFAULT_RENDERER` | `ON`, `OFF` | `ON` | Build the built-in renderer and voice implementation |
| `ECHEIA_ENABLE_PIPEWIRE` | `AUTO`, `ON`, `OFF` | `AUTO` | Linux PipeWire backend |
| `ECHEIA_ENABLE_ALSA` | `AUTO`, `ON`, `OFF` | `AUTO` | Linux ALSA backend |
| `ECHEIA_BUILD_TESTS` | `ON`, `OFF` | top-level `ON` | Build and register tests |
| `ECHEIA_BUILD_EXAMPLES` | `ON`, `OFF` | top-level `ON` | Build the quickstart and custom renderer examples |
| `ECHEIA_BUILD_BENCHMARKS` | `ON`, `OFF` | `OFF` | Build the optional `echeia_bench` microbenchmark |
| `ECHEIA_BUILD_AMALGAMATION` | `ON`, `OFF` | `OFF` | Generate and smoke-test single-file `echeia.h`/`echeia.c` outputs |

`AUTO` enables a Linux backend when its development package is found by
pkg-config. Forcing `ON` without the package is an error. A default-renderer-off
build compiles the transport, offline backend, platform backend stubs, and
custom-renderer support; default-renderer creation fails with a clear error.
A shared build exports the public `ECH_API` symbols and installs the runtime
library alongside the import library on Windows. Static pkg-config metadata
includes `-DECH_STATIC=1` for Windows consumers.

The build produces two libraries sharing the same API:

- `echeia` / `echeia::echeia` (`libecheia`, `echeia.pc`) contains the full
  transport plus all enabled realtime backends.
- `echeia_core` / `echeia::core` (`libecheia_core`, `echeia_core.pc`) contains
  the transport, offline/manual render path, simple facade, and optional
  default renderer without realtime backend sources or dependencies. Use it
  for embedded, offline, or external-clock integrations that supply their own
  render loop or custom manual-render backend.

CMake installs all six headers, both libraries, the `echeia(3)` manpage, this
README, the license, pkg-config files, and a CMake package exporting
`echeia::echeia` and `echeia::core`.

Consumer example:

```cmake
find_package(echeia CONFIG REQUIRED)
target_link_libraries(app PRIVATE echeia::echeia) # or echeia::core
```

Optional single-file distribution:

```sh
cmake -S . -B build-amalgamated -DECHEIA_BUILD_AMALGAMATION=ON \
  -DECHEIA_ENABLE_PIPEWIRE=OFF -DECHEIA_ENABLE_ALSA=OFF
cmake --build build-amalgamated --target echeia_amalgamation_smoke
# Generated files: build-amalgamated/amalgamation/echeia.h and echeia.c
```

Minimal offline pull rendering:

```c
#include <echeia.h>

ech_config cfg = ech_config_default();
cfg.backend = ECH_BACKEND_OFFLINE;
ech *engine = ech_create(&cfg);
if (!engine) return 1;

const float samples[] = { 0.0f, 0.0f, 0.5f, 0.5f };
ech_pcm pcm = { .samples = samples, .frame_count = 2,
                .sample_rate = 48000, .channels = 1 };
ech_play_desc desc = ech_play_desc_default();
desc.pcm = &pcm;

ech_voice voice = ech_play_now(engine, &desc);
float out[256 * 2];
int status = ech_render(engine, out, 256, ech_now_ns());
ech_stop(engine, voice);
ech_destroy(engine);
```

Optional single-engine facade:

```c
#include <echeia_simple.h>

if (ech_init() == ECH_OK) {
    ech_voice voice = ech_play_simple(&pcm);
    ech_stop_simple(voice);
}
ech_shutdown();
```

### Zig

```sh
zig build
zig build test
zig build install --prefix /desired/prefix
```

Zig options mirror CMake: `-Ddefault_renderer=true|false` (default `true`),
`-Dpipewire=true|false`, and `-Dalsa=true|false` (native Linux defaults to
probing pkg-config). Zig installs the static library, all six headers, the
manpage, README, license, pkg-config file, and CMake package files, and provides
the `echeia` Zig module.

## Creation outcomes and capabilities

`ech_create_ex()` and `ech_create_with_renderer_ex()` return `NULL` on failure
and write an error message into the caller's buffer when supplied.
`ech_create()` and `ech_create_with_renderer()` discard diagnostics.
Configured values must be in range (`sample_rate` 8000..192000,
`buffer_frames` 32..2048, `max_voices` 1..256, and `event_capacity` a power of
two from 64 through 4096, default 512). The default backend is
`ECH_BACKEND_AUTO`; the default app name is `"echeia"`.

| Request | Result |
| --- | --- |
| `ECH_BACKEND_NONE` | Valid silent handle. Status `ECH_STATUS_SILENT`, backend `NONE`, name `"none"`, reason `"none: audio backend disabled by configuration"`, effective rates `0`, features `0`; `ech_backend_error()` is `NULL`. |
| Explicit realtime backend | Succeeds with status `INITIALIZED`, or returns `NULL` if uncompiled, start-up fails, or the renderer fails. No silent fallback is returned. |
| Explicit `ECH_BACKEND_OFFLINE` | Succeeds synchronously with status `INITIALIZED`, or returns `NULL` if the renderer fails. |
| Explicit custom backend | Succeeds if registered and compiled; otherwise returns `NULL` with a distinct unregistered/not-compiled error. |
| `ECH_BACKEND_AUTO` | Tries registered realtime backends with priority greater than zero in descending priority order, skipping uncompiled ones. Backend prepare/activate failures are accumulated and the next candidate is tried. If none succeeds, returns a valid silent handle with status `ECH_STATUS_FALLBACK`, backend `NONE`, effective rates `0`, and an accumulated reason in `unavailable_reason` and `ech_backend_error()`. |

Renderer initialization or renderer-info validation failure is fatal to engine
creation, including during `AUTO`, and returns `NULL`. A successful engine
creation with `renderer == NULL` or `ech_create*()` requires the built-in
default renderer; a build with `ECH_HAS_DEFAULT_RENDERER=0` rejects those calls
with `"default renderer not compiled into this build"`.

`ech_capabilities_get()` returns an immutable capability snapshot valid until
destroy. A renderer failure publishes a replacement snapshot atomically, so
callers should not assume pointer identity across a failure, while previously
returned pointers remain immutable and valid. `requested_sample_rate`,
`requested_buffer_frames`, and `max_voices` mirror the configuration.
`effective_sample_rate` and `effective_buffer_frames` are authoritative only
after activation (status `INITIALIZED`); otherwise they are zero.
`ech_is_ready()` reports whether the engine is initialized with an active
renderer, and `ech_last_error()` returns the most relevant diagnostic or
`NULL` while healthy. Status values are:

- `ECH_STATUS_INITIALIZED`: backend and renderer are active.
- `ECH_STATUS_SILENT`: explicit `NONE` was selected.
- `ECH_STATUS_FALLBACK`: `AUTO` found no usable realtime backend.
- `ECH_STATUS_RENDERER_FAILED`: renderer `process` failed and the failure is
  latched. Output is zeroed, `ech_renderer_error()` and `unavailable_reason`
  report `"renderer: process failed"`, and commands/events are rejected.

Backend feature flags are `ECH_BACKEND_FEATURE_OFFLINE`,
`ECH_BACKEND_FEATURE_REALTIME`, `ECH_BACKEND_FEATURE_DEVICE_SELECTION`,
`ECH_BACKEND_FEATURE_HOTPLUG`, `ECH_BACKEND_FEATURE_RENDERER_INFO`, and
`ECH_BACKEND_FEATURE_MANUAL_RENDER`. Silent/fallback handles report features
`0`. Built-in realtime backends report realtime, device selection, and
renderer-info support; the offline backend reports offline, renderer-info, and
manual-render support. The hotplug bit is reserved for backends that advertise
it.

On a silent or fallback handle, `ech_play()` and `ech_play_now()` return `0`;
`ech_stop()`, `ech_stop_all()`, and `ech_update_voice()` perform validation
and return `ECH_OK` as no-ops; `ech_post_render_event()`, `ech_render()`, and
`ech_offline_render()` return `ECH_ERR_UNSUPPORTED`. On an active renderer
without `ECH_RENDERER_CAP_PCM_SOURCES`, voice commands return
`ECH_ERR_UNSUPPORTED` and only renderer events are delivered.

## Backend seam

`echeia_backend.h` defines the public backend contract:

- `ech_backend_config` passes the backend id, app name, device, requested
  rate, buffer frames, and voice bound.
- `ech_backend_caps` returns negotiated `sample_rate` and `buffer_frames`.
- `ech_backend_host` supplies `render(context, out, frames, anchor_ns)` and
  `report_error(context, message)` callbacks. Backend code never accesses the
  private engine structure.
- `ech_backend_ops` supplies `prepare`, `activate`, `stop`, and `destroy`.
  `prepare` opens resources and reports caps/state without starting callbacks;
  `activate` starts callbacks only after renderer initialization; `stop` stops
  and joins callbacks; `destroy` releases state after stop and renderer
  shutdown.
- `ech_backend_descriptor` carries `ECH_BACKEND_ABI_VERSION`, a unique backend
  id, stable name, informational compile-feature string, priority (higher is
  preferred; `0` opts out of `AUTO`), feature mask, and a factory returning a
  static ops table.

`ech_backend_register()` copies a descriptor for use by later engine creations.
Custom backend ids must be at least `ECH_BACKEND_CUSTOM_MIN` (`0x10000`); ids
and names must be unique across built-in and custom entries. The descriptor's
name, compile-feature string, and factory-returned static ops must remain valid
for the process lifetime. Registration is thread-safe and returns `ECH_OK`,
`ECH_ERR_INVALID`, or `ECH_ERR_FULL`.

Built-in priority values are PipeWire `30`, WASAPI `30`, CoreAudio `30`, ALSA
`20`, and OFFLINE `0` (explicit only). Platform backends are compiled into the
library with stubs returning no ops when the platform or feature is disabled;
selecting such an explicit backend produces a not-compiled error. Realtime
backend startup waits are bounded and report a diagnostic on timeout.
Built-in CoreAudio capabilities reflect the negotiated device sample rate and
buffer size rather than the requested configuration.

## Renderer ABI version 3

A custom renderer is an `ech_renderer` descriptor with
`ECH_RENDERER_ABI_VERSION` (`3`), a name, initial opaque `state`, required
`init`, `process`, and `shutdown` callbacks, and an optional `stats` callback.
Echeia copies the descriptor. `init` receives `&state`, the effective
`ech_renderer_init` request, and fills `ech_renderer_info`; it may replace
`*state`. The transport passes the final active state to `process`, `stats`,
and `shutdown`.

The transport requests `ECH_RENDER_FORMAT_F32_INTERLEAVED` and two channels in
`ech_renderer_init`. `ech_renderer_info` must advertise that format, two
channels, and a capability mask using only `ECH_RENDERER_CAP_PCM_SOURCES` and
`ECH_RENDERER_CAP_OUTPUT_GUARDED`; any incompatible value rejects creation and
calls `shutdown` on the state returned by a successful `init`. If `init` fails,
`shutdown` is not called. Advertising `ECH_RENDERER_CAP_OUTPUT_GUARDED` tells
the transport that the renderer already sanitizes its output, so the redundant
second pass is skipped.

`max_block_frames` bounds the block size (`0` means unlimited).
`preferred_block_frames` requests a preferred chunk (`0` means no preference).
The transport splits each render request into chunks no larger than the
smallest positive value of the two. Events are delivered only on the first
chunk of a render call; every chunk receives its absolute `frame_index`,
`anchor_ns`, sanitized `master_gain`, and sanitized `listener`. A zero-frame
render calls `process` with `frames == 0`, `out == NULL`, and queued events as
a bounded event-drain call that must not advance the renderer timeline. Each
drain batch processes at most 64 events.

Renderer event types are `ECH_RENDER_EVENT_PLAY`,
`ECH_RENDER_EVENT_STOP`, `ECH_RENDER_EVENT_STOP_ALL`, and
`ECH_RENDER_EVENT_UPDATE_VOICE`; user events start at
`ECH_RENDER_EVENT_USER_MIN` (`0x10000`) with payloads up to
`ECH_RENDER_EVENT_PAYLOAD_MAX` (`80`) bytes. The ring capacity is configured
per engine through `ech_config.event_capacity` (default 512); drops are counted
by `ech_dropped_commands()`. `ech_renderer_stats` carries `dropped_voices`; when
`stats` is supplied, `ech_dropped_voices()` returns the renderer's current
count (otherwise `0`). The default renderer reports voices rejected by its
voice table.

`process` returning nonzero latches `ECH_STATUS_RENDERER_FAILED`; the failing
output block is zeroed and subsequent renders return failure with zeroed
output. Unless the renderer advertises `ECH_RENDERER_CAP_OUTPUT_GUARDED`, the
transport applies the final output guard after each rendered chunk: non-finite
samples become `0`, subnormals flush to `0`, and samples clamp to `[-1, 1]`.

Minimal renderer (no voice commands, no allocations in callbacks):

```c
#include <echeia_all.h>
#include <stdio.h>

typedef struct tone_state {
    float phase;
    float step;
} tone_state;

static int tone_init(void **state, const ech_renderer_init *cfg,
                     ech_renderer_info *info, char *err, size_t err_cap) {
    if (cfg->abi_version != ECH_RENDERER_ABI_VERSION || !*state) {
        if (err && err_cap) snprintf(err, err_cap, "tone: missing state");
        return -1;
    }
    tone_state *t = (tone_state *)*state;
    t->step = 440.0f / (float)cfg->sample_rate;
    info->max_block_frames = 0;
    info->preferred_block_frames = cfg->buffer_frames;
    info->format = ECH_RENDER_FORMAT_F32_INTERLEAVED;
    info->channels = 2;
    info->caps = ECH_RENDERER_CAP_OUTPUT_GUARDED; /* sanitized below */
    return 0;
}

static int tone_process(void *state, const ech_render_block *block) {
    tone_state *t = (tone_state *)state;
    for (uint32_t i = 0; i < block->frames; ++i) {
        float v = t->phase * block->master_gain;
        if (!(v >= -1.0f && v <= 1.0f)) v = 0.0f;
        block->out[i * 2u] = v;
        block->out[i * 2u + 1u] = v;
        t->phase += t->step;
        if (t->phase >= 1.0f) t->phase -= 1.0f;
    }
    return 0;
}

static void tone_shutdown(void *state) { (void)state; }

int main(void) {
    tone_state state = {0};
    ech_renderer renderer = {
        .abi_version = ECH_RENDERER_ABI_VERSION,
        .name = "tone",
        .state = &state,
        .init = tone_init,
        .process = tone_process,
        .shutdown = tone_shutdown,
        .stats = NULL,
    };
    ech_config cfg = ech_config_default();
    cfg.backend = ECH_BACKEND_OFFLINE;
    char err[256];
    ech *engine = ech_create_with_renderer_ex(&cfg, &renderer, err, sizeof(err));
    if (!engine) {
        fprintf(stderr, "engine: %s\n", err);
        return 1;
    }
    float out[64 * 2];
    int rc = ech_render(engine, out, 64, ech_now_ns());
    ech_destroy(engine);
    return rc == ECH_OK ? 0 : 1;
}
```

See `examples/custom_renderer.c` for an event-consuming renderer that also
advertises `ECH_RENDERER_CAP_PCM_SOURCES`, and `examples/quickstart.c` for a
short offline playback example.

## Backend support matrix

| Backend | Platform | Build control | Priority | Features |
| --- | --- | --- | --- | --- |
| PipeWire | Linux | `ECHEIA_ENABLE_PIPEWIRE` / `-Dpipewire` | 30 | realtime, device selection, renderer info |
| ALSA | Linux | `ECHEIA_ENABLE_ALSA` / `-Dalsa` | 20 | realtime, device selection, renderer info |
| WASAPI | Windows | always built for Windows targets | 30 | realtime, device selection, renderer info |
| CoreAudio | macOS | always built for macOS targets | 30 | realtime, device selection, renderer info |
| OFFLINE | all | explicit `ECH_BACKEND_OFFLINE` only | 0 | offline, renderer info, manual render |
| NONE | all | explicit `ECH_BACKEND_NONE` | 0 | none (silent handle) |
| custom | all | `ech_backend_register()` | caller chooses (>0 participates in `AUTO`) | caller supplied |

Linux build options default to `AUTO`, enabling a backend only when its
development package is available. With the default renderer disabled, supply a
custom renderer through `ech_create_with_renderer_ex()`; `ech_create()` and a
null renderer fail clearly.

## Status and limitations

- The core ABI is plain C11 and supports both static and shared libraries via
  CMake's `BUILD_SHARED_LIBS` and the `ECH_API` export macro. The Zig build
  currently produces a static library.
- Renderer ABI v3 is fixed to interleaved stereo float32 output. Other formats,
  channel counts, or unknown capability bits are rejected during creation.
- Default-renderer-off builds compile the transport, offline path, platform
  backends, and custom-renderer interface, but omit voice DSP and the default
  renderer.
- `ECH_BACKEND_FEATURE_HOTPLUG` is reserved for backends that advertise it and
  is not set by the built-in backends.
- Device selection uses backend-specific strings (`device`): ALSA PCM name,
  PipeWire target object, WASAPI wide device id, or CoreAudio numeric
  `AudioDeviceID`. There is no portable device-enumeration API.
- Realtime coverage is Linux, Windows, and macOS. Other environments can drive
  the transport through a custom backend advertising manual rendering; Android
  and Web backends are not built in.
- Backend prepare/activate failures for an explicit backend return `NULL`;
  only `ECH_BACKEND_AUTO` falls back to a silent handle. Renderer failures are
  always fatal to creation or latched at runtime.
- Realtime backend and renderer callbacks must not allocate, lock, do I/O, or
  log. All persistent allocation happens during creation.
- Producer commands and listener publication are single-producer. Master gain
  is safe from any thread; renderer and event-ring locking are not provided
  for multiple producers.
- Streams, pause/seek/query controls, completion callbacks, and built-in
  decoders are outside the core; provide PCM buffers or a custom renderer.

## Manual and offline rendering

`ech_render(engine, out, frames, anchor_ns)` is declared in `echeia.h` and
works for any initialized engine whose backend advertises
`ECH_BACKEND_FEATURE_MANUAL_RENDER` (the built-in `OFFLINE` backend does).
`out` points to `frames * 2` interleaved stereo float32 samples; frames must
not exceed `ECH_MAX_RENDER_FRAMES`. A zero-frame call drains up to 64 queued
events and must not move the timeline. The function never allocates and must
not run concurrently with another render or `ech_destroy()`. It returns
`ECH_OK`, `ECH_ERR_INVALID`, or `ECH_ERR_UNSUPPORTED`.

`ech_offline_render(engine, out, frames, period_start_ns)` remains available
as a compatibility wrapper in `echeia_offline.h`. It is valid only for an
engine using `ECH_BACKEND_OFFLINE`, requires non-null `out` even for a
zero-frame call, and otherwise delegates to `ech_render()`.

## Default renderer and voice API

The built-in default renderer owns all voice slots, priority-based stealing,
spatialization, resampling, ramps, and dropped-voice accounting; none of that
state lives in the transport. The voice API accepts pre-decoded interleaved
float32 PCM (`ech_pcm`) with one or two channels. The `samples` buffer is
caller-owned and must remain valid and unmodified until the voice finishes, is
stopped, or the engine is destroyed.

`ech_play()` and `ech_play_at()` queue a voice at an explicit timestamp;
`ech_play_now()` queues it immediately (timestamp 0). They validate the
descriptor, sanitize distances and loop bounds, enqueue a play event, and
return a nonzero voice id, or `0` if rejected. Loop ranges require at least
two valid frames; `ECH_MAX_VOICES_LIMIT` bounds configured voices. `ech_stop()`,
`ech_stop_all()`, and `ech_update_voice()` return `ECH_OK`, `ECH_ERR_INVALID`,
`ECH_ERR_FULL`, or `ECH_ERR_UNSUPPORTED`. The convenience functions
`ech_set_voice_position()`, `ech_set_voice_gain()`, and
`ech_set_voice_pitch()` wrap single-field updates; priority is fixed when a
voice is played.

Listener updates are single-producer snapshots; non-finite or degenerate input
keeps the last valid basis. Master gain is stored atomically and sanitized at
the next block boundary (`NaN` becomes `1`, values at or below `0` become `0`,
values above `8` become `8`).

Coordinates are right-handed with `+Y` up and `-Z` forward. `right` is
`cross(forward, up)`. The default listener faces `(0, 0, -1)` with up
`(0, 1, 0)`. Per-voice spatial projection and filter targets are cached and
recomputed only when the voice position or listener changes.

## Automated checks and benchmarks

The C test suite covers allocation guards, zero-frame drains, block chunking,
renderer lifecycle and failure latching, capability snapshots, configurable
event capacity, creation outcomes, custom backend registration, output-guard
capability handling, the pull-render and simple facades, and default-renderer
DSP. `ctest` also runs version consistency, documentation symbol coverage,
build-inventory synchronization, public header self-containment, and optional
amalgamation smoke checks. CI builds Linux with GCC and Clang, ASan/UBSan and
TSan, default-renderer-off configurations, shared libraries, Zig, Windows,
macOS, and installed CMake/pkg-config consumers.

```sh
# default renderer enabled
cmake -S . -B build -DECHEIA_ENABLE_PIPEWIRE=OFF -DECHEIA_ENABLE_ALSA=OFF
cmake --build build --parallel && ctest --test-dir build --output-on-failure

# shared library
cmake -S . -B build-shared -DBUILD_SHARED_LIBS=ON \
  -DECHEIA_ENABLE_PIPEWIRE=OFF -DECHEIA_ENABLE_ALSA=OFF
cmake --build build-shared --parallel && ctest --test-dir build-shared --output-on-failure

# default renderer disabled; custom renderer + offline path only
cmake -S . -B build-custom -DECHEIA_ENABLE_DEFAULT_RENDERER=OFF \
  -DECHEIA_ENABLE_PIPEWIRE=OFF -DECHEIA_ENABLE_ALSA=OFF
cmake --build build-custom --parallel && ctest --test-dir build-custom --output-on-failure

# optional microbenchmark
cmake -S . -B build-bench -DECHEIA_BUILD_BENCHMARKS=ON \
  -DECHEIA_ENABLE_PIPEWIRE=OFF -DECHEIA_ENABLE_ALSA=OFF
cmake --build build-bench --target echeia_bench
./build-bench/echeia_bench

# optional single-file amalgamation
cmake -S . -B build-amalgamated -DECHEIA_BUILD_AMALGAMATION=ON \
  -DECHEIA_ENABLE_PIPEWIRE=OFF -DECHEIA_ENABLE_ALSA=OFF
cmake --build build-amalgamated --parallel && ctest --test-dir build-amalgamated --output-on-failure

zig build test -Dpipewire=false -Dalsa=false
zig build test -Ddefault_renderer=false -Dpipewire=false -Dalsa=false
```

## Links

- Manual page: [`man/echeia.3`](man/echeia.3)
- Public headers: [`include/`](include)
- Quickstart example: [`examples/quickstart.c`](examples/quickstart.c)
- Custom renderer example: [`examples/custom_renderer.c`](examples/custom_renderer.c)
- Benchmark harness: [`benchmarks/bench_echeia.c`](benchmarks/bench_echeia.c)
- Build definitions: [`CMakeLists.txt`](CMakeLists.txt), [`build.zig`](build.zig)

## License

MPL-2.0. See `LICENSE`.
