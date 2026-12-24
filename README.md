<div align="center">

# Echeia

###### Low-latency real-time audio engine for games.

</div>

---

Echeia is a small, portable C11 real-time audio engine built for movement-heavy,
low-latency games. It decouples sound playback from the application's main and
simulation loops with a lock-free command ring, triple-buffered listener state,
and sample-accurate sub-buffer timestamping. Its mixer is focused on fast,
directional game audio: pre-decoded float32 PCM, linear resampling,
priority-based voice management, distance attenuation, and lightweight binaural
spatialization (ITD + ILD) using OpenGL right-handed coordinates.

Native backends are planned for Linux PipeWire, Linux ALSA, Windows WASAPI, and
macOS CoreAudio, with a deterministic `OFFLINE` backend for tests. Thin
Zig bindings will be included alongside CMake, pkg-config, and Zig build
support.

> [!NOTE]
> Echeia is in early development. The library source, public API, build files,
> and backends are not implemented yet; this repository was just initialized.

## License

[Mozilla Public License 2.0](LICENSE) (MPL-2.0).

---

<div align="center">

</> w/ <3 @ [akai_hana](https://github.com/akai-hana)

</div>
