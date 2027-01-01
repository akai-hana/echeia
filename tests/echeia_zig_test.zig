// SPDX-License-Identifier: MPL-2.0
const std = @import("std");
const build_options = @import("build_options");
const echeia = @import("echeia");

fn expectNear(actual: f32, expected: f32, tolerance: f32) !void {
    try std.testing.expect(@abs(actual - expected) <= tolerance);
}

fn requireDefaultRenderer() !void {
    if (!build_options.has_default_renderer) return error.SkipZigTest;
}

fn makeOffline(comptime max_voices: u32) !*echeia.Engine {
    var cfg = echeia.defaultConfig();
    cfg.backend = echeia.backend_offline;
    cfg.max_voices = max_voices;
    return echeia.create(&cfg) orelse error.UnexpectedNull;
}

test "version constants and defaults mirror echeia.h" {
    try std.testing.expectEqual(@as(u32, 3), echeia.version_major);
    try std.testing.expectEqual(@as(u32, 1), echeia.version_minor);
    try std.testing.expectEqual(@as(u32, 0), echeia.version_patch);
    try std.testing.expectEqualStrings("3.1.0", echeia.version_string);
    try std.testing.expectEqual(build_options.has_default_renderer, echeia.has_default_renderer);

    try std.testing.expectEqual(@as(echeia.Backend, 0), echeia.backend_none);
    try std.testing.expectEqual(@as(echeia.Backend, 1), echeia.backend_auto);
    try std.testing.expectEqual(@as(echeia.Backend, 2), echeia.backend_pipewire);
    try std.testing.expectEqual(@as(echeia.Backend, 3), echeia.backend_alsa);
    try std.testing.expectEqual(@as(echeia.Backend, 4), echeia.backend_wasapi);
    try std.testing.expectEqual(@as(echeia.Backend, 5), echeia.backend_coreaudio);
    try std.testing.expectEqual(@as(echeia.Backend, 6), echeia.backend_offline);
    try std.testing.expectEqual(@as(echeia.Backend, 0x10000), echeia.backend_custom_min);

    try std.testing.expectEqual(@as(echeia.EngineStatus, 0), echeia.status_initialized);
    try std.testing.expectEqual(@as(echeia.EngineStatus, 1), echeia.status_silent);
    try std.testing.expectEqual(@as(echeia.EngineStatus, 2), echeia.status_fallback);
    try std.testing.expectEqual(@as(echeia.EngineStatus, 3), echeia.status_renderer_failed);

    try std.testing.expectEqual(@as(u32, 1), echeia.feature_offline);
    try std.testing.expectEqual(@as(u32, 2), echeia.feature_realtime);
    try std.testing.expectEqual(@as(u32, 4), echeia.feature_device_selection);
    try std.testing.expectEqual(@as(u32, 8), echeia.feature_hotplug);
    try std.testing.expectEqual(@as(u32, 16), echeia.feature_renderer_info);
    try std.testing.expectEqual(@as(u32, 32), echeia.feature_manual_render);
    try std.testing.expectEqual(@as(u32, 3), echeia.renderer_abi_version);
    try std.testing.expectEqual(@as(u32, 80), echeia.render_event_payload_max);
    try std.testing.expectEqual(@as(u32, 2), echeia.renderer_cap_output_guarded);
    try std.testing.expectEqual(@as(u32, 1), echeia.render_format_f32_interleaved);

    try std.testing.expectEqual(@as(u32, 1), echeia.update_position);
    try std.testing.expectEqual(@as(u32, 2), echeia.update_gain);
    try std.testing.expectEqual(@as(u32, 4), echeia.update_pitch);

    const cfg = echeia.defaultConfig();
    try std.testing.expectEqual(echeia.backend_auto, cfg.backend);
    try std.testing.expectEqualStrings("echeia", echeia.cString(cfg.app_name));
    try std.testing.expect(cfg.device == null);
    try std.testing.expectEqual(@as(u32, 48000), cfg.sample_rate);
    try std.testing.expectEqual(@as(u32, 256), cfg.buffer_frames);
    try std.testing.expectEqual(@as(u32, 64), cfg.max_voices);
    try std.testing.expectEqual(@as(u32, 512), cfg.event_capacity);

    const desc = echeia.defaultPlayDesc();
    try std.testing.expect(desc.pcm == null);
    try expectNear(desc.gain, 1.0, 1e-6);
    try expectNear(desc.pitch, 1.0, 1e-6);
    try expectNear(desc.min_distance, 1.0, 1e-6);
    try expectNear(desc.max_distance, 64.0, 1e-6);
    try std.testing.expectEqual(@as(u8, 1), desc.spatial);
    try std.testing.expectEqual(@as(u8, 128), desc.priority);
}

test "default renderer build option controls default creation" {
    var cfg = echeia.defaultConfig();
    cfg.backend = echeia.backend_none;
    var err = std.mem.zeroes([256]u8);
    const engine = echeia.createEx(&cfg, err[0..]);
    if (build_options.has_default_renderer) {
        try std.testing.expect(engine != null);
        defer echeia.destroy(engine.?);
        try std.testing.expectEqual(@as(u8, 0), err[0]);
    } else {
        try std.testing.expect(engine == null);
        const text = std.mem.sliceTo(&err, 0);
        try std.testing.expect(std.mem.indexOf(u8, text, "default renderer") != null);
        try std.testing.expect(echeia.create(&cfg) == null);
    }
}

test "offline render accepts empty and even slices, rejects odd" {
    try requireDefaultRenderer();
    const engine = try makeOffline(2);
    defer echeia.destroy(engine);

    var out = std.mem.zeroes([8]f32);
    try std.testing.expectEqual(echeia.ok, echeia.offlineRender(engine, out[0..0], 0));
    try std.testing.expectEqual(echeia.err_invalid, echeia.offlineRender(engine, out[0..1], 0));
    try std.testing.expectEqual(echeia.err_invalid, echeia.offlineRender(engine, out[0..3], 0));
    try std.testing.expectEqual(echeia.ok, echeia.offlineRender(engine, out[0..2], 0));
}

test "NONE backend is a healthy silent handle with validated no-ops" {
    try requireDefaultRenderer();
    var cfg = echeia.defaultConfig();
    cfg.backend = echeia.backend_none;
    const engine = echeia.create(&cfg) orelse return error.UnexpectedNull;
    defer echeia.destroy(engine);

    const caps = echeia.capabilities(engine);
    try std.testing.expectEqual(echeia.backend_none, caps.backend);
    try std.testing.expectEqualStrings("none", echeia.cString(caps.backend_name));
    try std.testing.expect(caps.unavailable_reason != null);
    try std.testing.expectEqual(echeia.status_silent, caps.status);
    try std.testing.expectEqual(@as(u32, 48000), caps.requested_sample_rate);
    try std.testing.expectEqual(@as(u32, 256), caps.requested_buffer_frames);
    try std.testing.expectEqual(@as(u32, 0), caps.effective_sample_rate);
    try std.testing.expectEqual(@as(u32, 0), caps.effective_buffer_frames);
    try std.testing.expectEqual(@as(u32, 0), caps.features);
    try std.testing.expect(echeia.backendError(engine) == null);
    try std.testing.expectEqual(@as(u64, 0), echeia.droppedCommands(engine));
    try std.testing.expectEqual(@as(u64, 0), echeia.droppedVoices(engine));

    const sample = [_]f32{1.0};
    var pcm: echeia.Pcm = .{};
    pcm.samples = &sample;
    pcm.frame_count = 1;
    pcm.sample_rate = 48000;
    pcm.channels = 1;
    var desc = echeia.defaultPlayDesc();
    desc.pcm = &pcm;
    try std.testing.expectEqual(@as(echeia.Voice, 0), echeia.play(engine, &desc, 0));
    try std.testing.expectEqual(echeia.ok, echeia.stop(engine, 1));
    try std.testing.expectEqual(echeia.err_invalid, echeia.stop(engine, 0));
    try std.testing.expectEqual(echeia.ok, echeia.stopAll(engine));
    var upd = std.mem.zeroes(echeia.VoiceUpdate);
    upd.flags = echeia.update_gain;
    upd.gain = 0.5;
    try std.testing.expectEqual(echeia.ok, echeia.updateVoice(engine, 1, &upd));
    try std.testing.expectEqual(echeia.err_invalid, echeia.updateVoice(engine, 0, &upd));

    var out = std.mem.zeroes([8]f32);
    try std.testing.expectEqual(echeia.err_unsupported, echeia.offlineRender(engine, out[0..], 0));
    try std.testing.expectEqualStrings("", echeia.cString(null));
}

test "invalid configs fail create and voice-table drops are observable" {
    try std.testing.expect(echeia.create(&std.mem.zeroes(echeia.Config)) == null);
    try requireDefaultRenderer();

    const engine = try makeOffline(1);
    defer echeia.destroy(engine);

    const ones = [_]f32{ 1.0, 1.0 };
    var pcm: echeia.Pcm = .{};
    pcm.samples = &ones;
    pcm.frame_count = 2;
    pcm.sample_rate = 48000;
    pcm.channels = 1;
    pcm.looped = 1;

    var out = std.mem.zeroes([16 * 2]f32);
    var high = echeia.defaultPlayDesc();
    high.pcm = &pcm;
    high.spatial = 0;
    high.priority = 200;
    try std.testing.expect(echeia.play(engine, &high, 0) != 0);
    try std.testing.expectEqual(echeia.ok, echeia.offlineRender(engine, out[0..], 1_000_000));

    var low = echeia.defaultPlayDesc();
    low.pcm = &pcm;
    low.spatial = 0;
    low.priority = 10;
    try std.testing.expect(echeia.play(engine, &low, 0) != 0);
    try std.testing.expectEqual(@as(u64, 0), echeia.droppedVoices(engine));
    try std.testing.expectEqual(echeia.ok, echeia.offlineRender(engine, out[0..2], 2_000_000));
    try std.testing.expectEqual(@as(u64, 1), echeia.droppedVoices(engine));
    try std.testing.expectEqual(@as(u64, 0), echeia.droppedCommands(engine));
    try std.testing.expect(echeia.backendError(engine) == null);
}

test "offline engine renders an immediate mono impulse and reports capabilities" {
    try requireDefaultRenderer();
    const engine = try makeOffline(4);
    defer echeia.destroy(engine);

    const caps = echeia.capabilities(engine);
    try std.testing.expectEqual(echeia.backend_offline, caps.backend);
    try std.testing.expectEqualStrings("offline", echeia.cString(caps.backend_name));
    try std.testing.expect(caps.unavailable_reason == null);
    try std.testing.expectEqual(echeia.status_initialized, caps.status);
    try std.testing.expectEqual(@as(u32, 48000), caps.requested_sample_rate);
    try std.testing.expectEqual(@as(u32, 256), caps.requested_buffer_frames);
    try std.testing.expectEqual(@as(u32, 48000), caps.effective_sample_rate);
    try std.testing.expectEqual(@as(u32, 256), caps.effective_buffer_frames);
    try std.testing.expectEqual(@as(u32, 4), caps.max_voices);
    try std.testing.expectEqual(
        echeia.feature_offline | echeia.feature_renderer_info | echeia.feature_manual_render,
        caps.features,
    );
    try std.testing.expect(echeia.nowNs() > 0);

    const impulse = [_]f32{1.0};
    var pcm: echeia.Pcm = .{};
    pcm.samples = &impulse;
    pcm.frame_count = 1;
    pcm.sample_rate = 48000;
    pcm.channels = 1;

    var desc = echeia.defaultPlayDesc();
    desc.pcm = &pcm;
    desc.spatial = 0;
    const voice = echeia.play(engine, &desc, 0);
    try std.testing.expect(voice != 0);

    var out = std.mem.zeroes([16 * 2]f32);
    try std.testing.expectEqual(echeia.ok, echeia.offlineRender(engine, out[0..], 1_000_000));
    try expectNear(out[0], 1.0, 1e-6);
    try expectNear(out[1], 1.0, 1e-6);
    try expectNear(out[2], 0.0, 1e-6);
    try expectNear(out[3], 0.0, 1e-6);
}

test "sub-buffer scheduling, pending voices, and stop" {
    try requireDefaultRenderer();
    const engine = try makeOffline(4);
    defer echeia.destroy(engine);

    const impulse = [_]f32{1.0};
    var pcm: echeia.Pcm = .{};
    pcm.samples = &impulse;
    pcm.frame_count = 1;
    pcm.sample_rate = 48000;
    pcm.channels = 1;

    var desc = echeia.defaultPlayDesc();
    desc.pcm = &pcm;
    desc.spatial = 0;

    const anchor: u64 = 1_000_000_000;
    const ts128 = anchor + 128 * 1_000_000_000 / 48000;
    try std.testing.expect(echeia.play(engine, &desc, ts128) != 0);

    var out = std.mem.zeroes([256 * 2]f32);
    try std.testing.expectEqual(echeia.ok, echeia.offlineRender(engine, out[0..], anchor));
    for (out[0 .. 128 * 2]) |sample| {
        try expectNear(sample, 0.0, 1e-6);
    }
    try expectNear(out[128 * 2], 1.0, 1e-6);
    try expectNear(out[128 * 2 + 1], 1.0, 1e-6);

    // A timestamp beyond the block stays pending and produces silence.
    const pending = echeia.play(engine, &desc, anchor + 5_000_000_000);
    try std.testing.expect(pending != 0);
    for (&out) |*sample| sample.* = 0.0;
    try std.testing.expectEqual(echeia.ok, echeia.offlineRender(engine, out[0 .. 64 * 2], anchor));
    for (out[0 .. 64 * 2]) |sample| {
        try expectNear(sample, 0.0, 1e-6);
    }

    try std.testing.expectEqual(echeia.ok, echeia.stop(engine, pending));
    for (&out) |*sample| sample.* = 0.0;
    try std.testing.expectEqual(echeia.ok, echeia.offlineRender(engine, out[0 .. 64 * 2], anchor));
    for (out[0 .. 64 * 2]) |sample| {
        try expectNear(sample, 0.0, 1e-6);
    }

    try std.testing.expectEqual(@as(u64, 0), echeia.droppedCommands(engine));
    try std.testing.expectEqual(echeia.ok, echeia.stopAll(engine));
}

test "listener, master gain, and spatial pan" {
    try requireDefaultRenderer();
    const engine = try makeOffline(4);
    defer echeia.destroy(engine);

    var listener: echeia.Listener = .{};
    listener.position = .{ .x = 0.0, .y = 0.0, .z = 0.0 };
    listener.forward = .{ .x = 0.0, .y = 0.0, .z = -1.0 };
    listener.up = .{ .x = 0.0, .y = 1.0, .z = 0.0 };
    echeia.setListener(engine, &listener);

    echeia.setMasterGain(engine, 0.5);
    try expectNear(echeia.masterGain(engine), 0.5, 1e-6);

    const impulse = [_]f32{1.0};
    var pcm: echeia.Pcm = .{};
    pcm.samples = &impulse;
    pcm.frame_count = 1;
    pcm.sample_rate = 48000;
    pcm.channels = 1;

    var desc = echeia.defaultPlayDesc();
    desc.pcm = &pcm;
    desc.spatial = 0;

    // Non-spatial impulse is routed equally to both ears.
    try std.testing.expect(echeia.play(engine, &desc, 0) != 0);
    var out = std.mem.zeroes([16 * 2]f32);
    try std.testing.expectEqual(echeia.ok, echeia.offlineRender(engine, out[0..], 2_000_000));
    try expectNear(out[0], 0.5, 1e-6);
    try expectNear(out[1], 0.5, 1e-6);

    // A spatial source directly to the listener's right favors the right ear.
    echeia.setMasterGain(engine, 1.0);
    try expectNear(echeia.masterGain(engine), 1.0, 1e-6);
    desc.position = .{ .x = 1.0, .y = 0.0, .z = 0.0 };
    desc.spatial = 1;
    try std.testing.expect(echeia.play(engine, &desc, 0) != 0);
    for (&out) |*sample| sample.* = 0.0;
    try std.testing.expectEqual(echeia.ok, echeia.offlineRender(engine, out[0..], 2_000_000));

    var left_energy: f32 = 0.0;
    var right_energy: f32 = 0.0;
    var frame: usize = 0;
    while (frame < 16) : (frame += 1) {
        const left = out[frame * 2];
        const right = out[frame * 2 + 1];
        left_energy += left * left;
        right_energy += right * right;
    }
    try std.testing.expect(left_energy + right_energy > 0.01);
    try std.testing.expect(right_energy > left_energy);
}
