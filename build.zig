// SPDX-License-Identifier: MPL-2.0
const std = @import("std");

const c_flags = &.{ "-std=c11", "-Wall", "-Wextra", "-Wpedantic" };
const core_sources = &.{
    "src/echeia.c",
    "src/echeia_mix.c",
    "src/echeia_default.c",
    "src/echeia_offline.c",
};

const BackendOptions = struct {
    pipewire: bool = true,
    alsa: bool = true,
};

fn hasPkgConfig(b: *std.Build, package: []const u8) bool {
    if (!std.process.can_spawn) return false;
    return switch (b.runFallible(
        &.{ "pkg-config", "--exists", package },
        .{ .stderr_behavior = .ignore, .stdout_limit = .limited(64) },
    )) {
        .success => true,
        else => false,
    };
}

fn addPlatformMacros(
    target: std.Build.ResolvedTarget,
    module: *std.Build.Module,
    options: BackendOptions,
) void {
    switch (target.result.os.tag) {
        .linux => {
            if (options.pipewire) module.addCMacro("ECHEIA_HAS_PIPEWIRE", "1");
            if (options.alsa) module.addCMacro("ECHEIA_HAS_ALSA", "1");
        },
        .windows => module.addCMacro("ECHEIA_HAS_WASAPI", "1"),
        .macos => module.addCMacro("ECHEIA_HAS_COREAUDIO", "1"),
        else => {},
    }
}

fn addPlatformBackend(
    target: std.Build.ResolvedTarget,
    module: *std.Build.Module,
    options: BackendOptions,
) void {
    addPlatformMacros(target, module, options);
    switch (target.result.os.tag) {
        .linux => {
            if (options.pipewire) {
                module.addCSourceFiles(.{
                    .files = &.{"src/echeia_pipewire.c"},
                    .flags = c_flags,
                });
                module.linkSystemLibrary("libpipewire-0.3", .{
                    .use_pkg_config = .yes,
                });
            }
            if (options.alsa) {
                module.addCSourceFiles(.{
                    .files = &.{"src/echeia_alsa.c"},
                    .flags = c_flags,
                });
                module.linkSystemLibrary("alsa", .{
                    .use_pkg_config = .force,
                });
            }
            module.linkSystemLibrary("pthread", .{});
            module.linkSystemLibrary("m", .{});
        },
        .windows => {
            module.addCSourceFiles(.{
                .files = &.{"src/echeia_wasapi.c"},
                .flags = c_flags,
            });
            module.linkSystemLibrary("ole32", .{});
            module.linkSystemLibrary("oleaut32", .{});
            module.linkSystemLibrary("uuid", .{});
        },
        .macos => {
            module.addCSourceFiles(.{
                .files = &.{"src/echeia_coreaudio.c"},
                .flags = c_flags,
            });
            module.linkFramework("AudioToolbox", .{});
            module.linkFramework("CoreAudio", .{});
            module.linkFramework("CoreFoundation", .{});
        },
        else => {},
    }
}

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});
    // On native Linux, default each optional backend to whether its pkg-config
    // development package is present, matching the CMake build. Explicit
    // `-Dpipewire=...` / `-Dalsa=...` options override the probe, including
    // for cross-compilation (where AUTO defaults to disabled because the
    // host probe cannot prove target libraries exist).
    const native_linux = target.result.os.tag == .linux and target.query.isNative();
    const pipewire_option = b.option(
        bool,
        "pipewire",
        "Enable PipeWire backend on Linux (default: auto-detect when native)",
    );
    const alsa_option = b.option(
        bool,
        "alsa",
        "Enable ALSA backend on Linux (default: auto-detect when native)",
    );
    const backend_options = BackendOptions{
        .pipewire = pipewire_option orelse
            (native_linux and hasPkgConfig(b, "libpipewire-0.3")),
        .alsa = alsa_option orelse
            (native_linux and hasPkgConfig(b, "alsa")),
    };

    // Zig 0.17 removed @cImport; translate the public header into a module.
    const translate_c = b.addTranslateC(.{
        .root_source_file = b.path("include/echeia.h"),
        .target = target,
        .optimize = optimize,
    });
    translate_c.addIncludePath(b.path("include"));
    const c_mod = translate_c.addModule("echeia_c");

    // Static C library containing the core mixer and platform backend. The
    // Zig binding module and the C tests link this artifact instead of
    // recompiling the C sources.
    const lib_mod = b.createModule(.{
        .target = target,
        .optimize = optimize,
        .link_libc = true,
    });
    lib_mod.addIncludePath(b.path("include"));
    lib_mod.addCSourceFiles(.{ .files = core_sources, .flags = c_flags });
    addPlatformBackend(target, lib_mod, backend_options);
    const lib = b.addLibrary(.{
        .name = "echeia",
        .linkage = .static,
        .root_module = lib_mod,
    });
    b.installArtifact(lib);
    lib.installHeader(b.path("include/echeia.h"), "echeia.h");
    lib.installHeader(b.path("include/echeia_renderer.h"),
                      "echeia_renderer.h");
    b.installFile("man/echeia.3", "share/man/man3/echeia.3");

    // Zig module: imports the translated header and wraps the static library.
    const mod = b.addModule("echeia", .{
        .root_source_file = b.path("bindings/echeia.zig"),
        .target = target,
        .optimize = optimize,
        .link_libc = true,
    });
    mod.addImport("echeia_c", c_mod);
    mod.addIncludePath(b.path("include"));
    mod.linkLibrary(lib);

    // Zig binding tests.
    const zig_tests = b.addTest(.{
        .root_module = b.createModule(.{
            .root_source_file = b.path("tests/echeia_zig_test.zig"),
            .target = target,
            .optimize = optimize,
        }),
    });
    zig_tests.root_module.addImport("echeia", mod);
    const run_zig_tests = b.addRunArtifact(zig_tests);

    // C tests compile the test file and link the static library. The CMake
    // build additionally enables the allocator wrap guard on Linux.
    const c_tests = b.addExecutable(.{
        .name = "test_echeia",
        .root_module = b.createModule(.{
            .target = target,
            .optimize = optimize,
            .link_libc = true,
        }),
    });
    c_tests.root_module.addIncludePath(b.path("include"));
    c_tests.root_module.addIncludePath(b.path("src"));
    c_tests.root_module.addCSourceFile(.{
        .file = b.path("tests/test_echeia.c"),
        .flags = c_flags,
    });
    addPlatformMacros(target, c_tests.root_module, backend_options);
    c_tests.root_module.linkLibrary(lib);
    const run_c_tests = b.addRunArtifact(c_tests);

    const test_step = b.step("test", "Run C and Zig tests");
    test_step.dependOn(&run_zig_tests.step);
    test_step.dependOn(&run_c_tests.step);
}
