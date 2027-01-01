// SPDX-License-Identifier: MPL-2.0
//! Thin Zig binding for Echeia.
//!
//! The C library is compiled into this module by `build.zig`; consumers only
//! need to import `echeia` and link libc.

const std = @import("std");

pub const c = @import("echeia_c");

pub const Engine = c.ech;
pub const Backend = c.ech_backend;
pub const EngineStatus = c.ech_engine_status;
pub const BackendConfig = c.ech_backend_config;
pub const BackendCaps = c.ech_backend_caps;
pub const BackendHost = c.ech_backend_host;
pub const BackendOps = c.ech_backend_ops;
pub const BackendDescriptor = c.ech_backend_descriptor;
pub const Capabilities = c.ech_capabilities;
pub const Config = c.ech_config;
pub const Vec3 = c.ech_vec3;
pub const Listener = c.ech_listener;
pub const Pcm = c.ech_pcm;
pub const PlayDesc = c.ech_play_desc;
pub const Voice = c.ech_voice;
pub const VoiceUpdate = c.ech_voice_update;
pub const RenderEvent = c.ech_render_event;
pub const RenderRenderer = c.ech_renderer;
pub const RendererInit = c.ech_renderer_init;
pub const RendererInfo = c.ech_renderer_info;
pub const RenderBlock = c.ech_render_block;
pub const RendererStats = c.ech_renderer_stats;
pub const renderer_abi_version: u32 = c.ECH_RENDERER_ABI_VERSION;
pub const render_event_payload_max: u32 = c.ECH_RENDER_EVENT_PAYLOAD_MAX;
pub const renderer_cap_pcm_sources: u32 = c.ECH_RENDERER_CAP_PCM_SOURCES;
pub const renderer_cap_output_guarded: u32 = c.ECH_RENDERER_CAP_OUTPUT_GUARDED;
pub const render_format_f32_interleaved: u32 = c.ECH_RENDER_FORMAT_F32_INTERLEAVED;
pub const render_event_user_min: u32 = c.ECH_RENDER_EVENT_USER_MIN;

pub const backend_none: Backend = c.ECH_BACKEND_NONE;
pub const backend_auto: Backend = c.ECH_BACKEND_AUTO;
pub const backend_pipewire: Backend = c.ECH_BACKEND_PIPEWIRE;
pub const backend_alsa: Backend = c.ECH_BACKEND_ALSA;
pub const backend_wasapi: Backend = c.ECH_BACKEND_WASAPI;
pub const backend_coreaudio: Backend = c.ECH_BACKEND_COREAUDIO;
pub const backend_offline: Backend = c.ECH_BACKEND_OFFLINE;
pub const backend_custom_min: Backend = c.ECH_BACKEND_CUSTOM_MIN;

pub const status_initialized: EngineStatus = c.ECH_STATUS_INITIALIZED;
pub const status_silent: EngineStatus = c.ECH_STATUS_SILENT;
pub const status_fallback: EngineStatus = c.ECH_STATUS_FALLBACK;
pub const status_renderer_failed: EngineStatus = c.ECH_STATUS_RENDERER_FAILED;

pub const feature_offline: u32 = c.ECH_BACKEND_FEATURE_OFFLINE;
pub const feature_realtime: u32 = c.ECH_BACKEND_FEATURE_REALTIME;
pub const feature_device_selection: u32 = c.ECH_BACKEND_FEATURE_DEVICE_SELECTION;
pub const feature_hotplug: u32 = c.ECH_BACKEND_FEATURE_HOTPLUG;
pub const feature_renderer_info: u32 = c.ECH_BACKEND_FEATURE_RENDERER_INFO;
pub const feature_manual_render: u32 = c.ECH_BACKEND_FEATURE_MANUAL_RENDER;

pub const min_event_capacity: u32 = c.ECH_MIN_EVENT_CAPACITY;
pub const max_event_capacity: u32 = c.ECH_MAX_EVENT_CAPACITY;
pub const default_event_capacity: u32 = c.ECH_DEFAULT_EVENT_CAPACITY;

pub const update_position: u32 = c.ECH_UPDATE_POSITION;
pub const update_gain: u32 = c.ECH_UPDATE_GAIN;
pub const update_pitch: u32 = c.ECH_UPDATE_PITCH;

pub const ok: c_int = c.ECH_OK;
pub const err_invalid: c_int = c.ECH_ERR_INVALID;
pub const err_full: c_int = c.ECH_ERR_FULL;
pub const err_unsupported: c_int = c.ECH_ERR_UNSUPPORTED;

pub const version_major: u32 = c.ECH_VERSION_MAJOR;
pub const version_minor: u32 = c.ECH_VERSION_MINOR;
pub const version_patch: u32 = c.ECH_VERSION_PATCH;
pub const version_string: []const u8 = c.ECH_VERSION_STRING;
pub const has_default_renderer: bool = c.ECH_HAS_DEFAULT_RENDERER != 0;

pub fn hasDefaultRendererRuntime() bool {
    return c.ech_has_default_renderer() != 0;
}

pub fn defaultConfig() Config {
    return c.ech_config_default();
}

pub fn defaultPlayDesc() PlayDesc {
    return c.ech_play_desc_default();
}

/// Create and start an engine. `null` uses the C defaults. Returns null for
/// invalid/uncompiled explicit backends or allocation failure.
pub fn create(config: ?*const Config) ?*Engine {
    const raw: [*c]const Config = if (config) |ptr| ptr else null;
    return c.ech_create(raw);
}

/// Like `create`, writing a diagnostic message into `err_buf` on failure.
pub fn createEx(config: ?*const Config, err_buf: []u8) ?*Engine {
    const raw: [*c]const Config = if (config) |ptr| ptr else null;
    const err_ptr: [*c]u8 = if (err_buf.len == 0) null else err_buf.ptr;
    return c.ech_create_ex(raw, err_ptr, err_buf.len);
}

pub fn createWithRenderer(config: ?*const Config, renderer: ?*const RenderRenderer) ?*Engine {
    const raw: [*c]const Config = if (config) |ptr| ptr else null;
    const rend: [*c]const RenderRenderer = if (renderer) |ptr| ptr else null;
    return c.ech_create_with_renderer(raw, rend);
}

pub fn createWithRendererEx(config: ?*const Config, renderer: ?*const RenderRenderer, err_buf: []u8) ?*Engine {
    const raw: [*c]const Config = if (config) |ptr| ptr else null;
    const rend: [*c]const RenderRenderer = if (renderer) |ptr| ptr else null;
    const err_ptr: [*c]u8 = if (err_buf.len == 0) null else err_buf.ptr;
    return c.ech_create_with_renderer_ex(raw, rend, err_ptr, err_buf.len);
}

pub fn destroy(engine: *Engine) void {
    c.ech_destroy(engine);
}

/// Post a renderer-namespaced event (type >= ECH_RENDER_EVENT_USER_MIN).
pub fn postRenderEvent(engine: *Engine, event_type: u32, payload: ?*const anyopaque, payload_size: u32, timestamp_ns: u64) c_int {
    return c.ech_post_render_event(engine, event_type, payload, payload_size, timestamp_ns);
}

pub fn rendererInfo(engine: *const Engine) ?*const RendererInfo {
    const info = c.ech_renderer_info_get(engine);
    if (info == null) return null;
    return @ptrCast(info);
}

pub fn rendererName(engine: *const Engine) ?[]const u8 {
    const text = c.ech_renderer_name(engine);
    if (text == null) return null;
    return std.mem.span(@as([*:0]const u8, @ptrCast(text)));
}

pub fn rendererError(engine: *const Engine) ?[]const u8 {
    const text = c.ech_renderer_error(engine);
    if (text == null) return null;
    return std.mem.span(@as([*:0]const u8, @ptrCast(text)));
}

/// Immutable capabilities snapshot; the returned pointer is valid until
/// `destroy`, though a later renderer failure publishes a newer snapshot.
pub fn capabilities(engine: *const Engine) *const Capabilities {
    return @ptrCast(c.ech_capabilities_get(engine));
}

pub fn isReady(engine: *const Engine) bool {
    return c.ech_is_ready(engine) != 0;
}

/// Generic manual-clock render path for engines whose backend advertises
/// `feature_manual_render` (including OFFLINE).
pub fn render(engine: *Engine, out: []f32, anchor_ns: u64) c_int {
    if ((out.len & 1) != 0) return c.ECH_ERR_INVALID;
    const frames = out.len / 2;
    if (frames > std.math.maxInt(u32)) return c.ECH_ERR_INVALID;
    var dummy: f32 = 0.0;
    const ptr: [*]f32 = if (out.len == 0) @ptrCast(&dummy) else out.ptr;
    return c.ech_render(engine, ptr, @intCast(frames), anchor_ns);
}

/// Monotonic nanosecond clock shared with all Echeia timestamps.
pub fn nowNs() u64 {
    return c.ech_now_ns();
}

/// Publish the latest listener snapshot from the producer thread.
pub fn setListener(engine: *Engine, listener: *const Listener) void {
    c.ech_set_listener(engine, listener);
}

pub fn setMasterGain(engine: *Engine, gain: f32) void {
    c.ech_set_master_gain(engine, gain);
}

pub fn masterGain(engine: *const Engine) f32 {
    return c.ech_master_gain(engine);
}

pub fn play(engine: *Engine, desc: *const PlayDesc, timestamp_ns: u64) Voice {
    return c.ech_play(engine, desc, timestamp_ns);
}

pub fn playAt(engine: *Engine, desc: *const PlayDesc, timestamp_ns: u64) Voice {
    return c.ech_play_at(engine, desc, timestamp_ns);
}

pub fn playNow(engine: *Engine, desc: *const PlayDesc) Voice {
    return c.ech_play_now(engine, desc);
}

pub fn setVoicePosition(engine: *Engine, voice: Voice, position: Vec3) c_int {
    return c.ech_set_voice_position(engine, voice, position);
}

pub fn setVoiceGain(engine: *Engine, voice: Voice, gain: f32) c_int {
    return c.ech_set_voice_gain(engine, voice, gain);
}

pub fn setVoicePitch(engine: *Engine, voice: Voice, pitch: f32) c_int {
    return c.ech_set_voice_pitch(engine, voice, pitch);
}

pub fn lastError(engine: *const Engine) ?[]const u8 {
    const text = c.ech_last_error(engine);
    if (text == null) return null;
    return std.mem.span(@as([*:0]const u8, @ptrCast(text)));
}

pub fn stop(engine: *Engine, voice: Voice) c_int {
    return c.ech_stop(engine, voice);
}

pub fn stopAll(engine: *Engine) c_int {
    return c.ech_stop_all(engine);
}

pub fn updateVoice(engine: *Engine, voice: Voice, update: *const VoiceUpdate) c_int {
    return c.ech_update_voice(engine, voice, update);
}

/// Number of renderer events dropped because the SPSC event ring was full.
pub fn droppedCommands(engine: *const Engine) u64 {
    return c.ech_dropped_commands(engine);
}

/// Number of audio-thread voice-table rejections (not commands). Safe from
/// any thread.
pub fn droppedVoices(engine: *const Engine) u64 {
    return c.ech_dropped_voices(engine);
}

/// Startup/runtime backend error text, or null while healthy (including a
/// deliberately configured NONE backend). The returned slice is valid until
/// the engine is destroyed.
pub fn backendError(engine: *const Engine) ?[]const u8 {
    const text = c.ech_backend_error(engine);
    if (text == null) return null;
    return std.mem.span(@as([*:0]const u8, @ptrCast(text)));
}

/// Render interleaved stereo frames into `out` (out.len must be even). An
/// empty slice drains queued commands without producing audio frames. Never
/// allocates.
pub fn offlineRender(engine: *Engine, out: []f32, period_start_ns: u64) c_int {
    if ((out.len & 1) != 0) return c.ECH_ERR_INVALID;
    const frames = out.len / 2;
    if (frames > std.math.maxInt(u32)) return c.ECH_ERR_INVALID;
    var dummy: f32 = 0.0;
    const ptr: [*]f32 = if (out.len == 0) @ptrCast(&dummy) else out.ptr;
    return c.ech_offline_render(engine, ptr, @intCast(frames), period_start_ns);
}

// Optional single-engine convenience facade.
pub fn init() c_int {
    return c.ech_init();
}

pub fn shutdown() void {
    c.ech_shutdown();
}

pub fn globalEngine() ?*Engine {
    return c.ech_global();
}

pub fn playSimple(pcm: *const Pcm) Voice {
    return c.ech_play_simple(pcm);
}

pub fn stopSimple(voice: Voice) c_int {
    return c.ech_stop_simple(voice);
}

pub fn stopAllSimple() c_int {
    return c.ech_stop_all_simple();
}

pub fn simpleError() ?[]const u8 {
    const text = c.ech_simple_error();
    if (text == null) return null;
    return std.mem.span(@as([*:0]const u8, @ptrCast(text)));
}

/// Null-terminated C diagnostic string to a slice; null becomes "".
pub fn cString(text: [*c]const u8) []const u8 {
    if (text == null) return "";
    return std.mem.span(@as([*:0]const u8, @ptrCast(text)));
}
