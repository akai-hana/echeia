// SPDX-License-Identifier: MPL-2.0
const std = @import("std");
const echeia = @import("echeia");

fn expectNear(actual: f32, expected: f32, tolerance: f32) !void {
    try std.testing.expect(@abs(actual - expected) <= tolerance);
}

fn makeOffline(comptime max_voices: u32) !*echeia.Engine {
    var cfg = echeia.defaultConfig();
    cfg.backend = echeia.backend_offline;
    cfg.max_voices = max_voices;
    return echeia.create(&cfg) orelse error.UnexpectedNull;
}

test "version constants and defaults mirror echeia.h" {
    try std.testing.expectEqual(@as(u32, 0), echeia.version_major);
    try std.testing.expectEqual(@as(u32, 1), echeia.version_minor);
    try std.testing.expectEqual(@as(u32, 0), echeia.version_patch);
    try std.testing.expectEqualStrings("0.1.0", echeia.version_string);

    try std.testing.expectEqual(@as(echeia.Backend, 0), echeia.backend_none);
    try std.testing.expectEqual(@as(echeia.Backend, 1), echeia.backend_auto);
    try std.testing.expectEqual(@as(echeia.Backend, 2), echeia.backend_pipewire);
    try std.testing.expectEqual(@as(echeia.Backend, 3), echeia.backend_alsa);
    try std.testing.expectEqual(@as(echeia.Backend, 4), echeia.backend_wasapi);
    try std.testing.expectEqual(@as(echeia.Backend, 5), echeia.backend_coreaudio);
    try std.testing.expectEqual(@as(echeia.Backend, 6), echeia.backend_offline);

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

    const desc = echeia.defaultPlayDesc();
    try std.testing.expect(desc.pcm == null);
    try expectNear(desc.gain, 1.0, 1e-6);
    try expectNear(desc.pitch, 1.0, 1e-6);
    try expectNear(desc.min_distance, 1.0, 1e-6);
    try expectNear(desc.max_distance, 64.0, 1e-6);
    try std.testing.expectEqual(@as(u8, 1), desc.spatial);
    try std.testing.expectEqual(@as(u8, 128), desc.priority);
}

test "offline engine renders an immediate mono impulse and reports capabilities" {
    const engine = try makeOffline(4);
    defer echeia.destroy(engine);

    const caps = echeia.capabilities(engine);
    try std.testing.expectEqual(echeia.backend_offline, caps.backend);
    try std.testing.expectEqualStrings("offline", echeia.cString(caps.backend_name));
    try std.testing.expect(caps.unavailable_reason == null);
    try std.testing.expectEqual(@as(u32, 48000), caps.sample_rate);
    try std.testing.expectEqual(@as(u32, 256), caps.buffer_frames);
    try std.testing.expectEqual(@as(u32, 4), caps.max_voices);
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
