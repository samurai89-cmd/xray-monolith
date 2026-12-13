#pragma once

// Hitch log: when a frame takes longer than hitch_log milliseconds, the engine writes
// where that frame's time went to the log. Off (0) by default, and nearly free when off.
//
// Loads (files, textures, models, sounds, shaders, spawns) are timed on any thread.
// Their time is exclusive: a texture read inside a model load counts for the texture,
// and the model gets the rest. Calls (scheduled updates, object updates, frame clients)
// are timed whole, and only the frame's total and its slowest call are kept.
namespace hitch
{
enum load_kind : u32
{
	load_file,
	load_texture,
	load_model,
	load_sound,
	load_shader_cache,
	load_shader_compile,
	load_spawn,
	load_count
};

enum call_kind : u32
{
	call_frame,    // seqFrame clients on the main thread
	call_update,   // CObject::UpdateCL
	call_schedule, // ISheduled::shedule_Update
	call_count
};

enum span_kind : u32
{
	span_game,    // the game task beside the render thread
	span_lua_gc,  // parallel Lua GC steps
	span_present, // Present, Streamline and the DX12 bridge included
	span_count
};

struct load_stat
{
	u32 count;
	u64 ticks;
	u64 bytes;
	u64 worst_ticks;
	char worst[96];
};

struct call_stat
{
	u32 count;
	u64 ticks;
	u64 worst_ticks;
	char worst[96];
};

struct frame_stats
{
	load_stat load[load_count];
	call_stat call[call_count];
	u64 span[span_count];
};

// Set while hitch_log is above 0. Hooks test it before taking any time stamp
XRCORE_API extern volatile int g_on;

// Times one load on this thread, minus the loads that run inside it. Does nothing
// when the log was off at its start
class XRCORE_API load_scope
{
	bool active;
	load_kind kind;
	const char* name;
	u64 start;
	u64 nested;
	u64 bytes;
	load_scope* parent;

public:
	load_scope(load_kind k, const char* n);
	~load_scope();
	void add_bytes(u64 b) { if (active) bytes += b; }
	load_scope(const load_scope&) = delete;
	load_scope& operator=(const load_scope&) = delete;
};

// Counts one call, true when it is the frame's slowest so far. Only then does the
// caller build its name and pass it to name_call, so names cost nothing otherwise
XRCORE_API bool add_call(call_kind k, u64 ticks);
XRCORE_API void name_call(call_kind k, u64 ticks, const char* name);
XRCORE_API void add_span(span_kind k, u64 ticks);

// Copies the stats gathered since the last take and starts a new frame
XRCORE_API void take(frame_stats& out);

XRCORE_API float ms(u64 ticks);
} // namespace hitch
