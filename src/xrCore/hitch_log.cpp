#include "stdafx.h"
#pragma hdrstop

#include "hitch_log.h"

namespace hitch
{
volatile int g_on = 0;

namespace
{
	// Loads come from several threads at once, calls from the game and main threads
	xrCriticalSection lock;
	frame_stats current = {};

	thread_local load_scope* top = nullptr;

	void copy_name(char (&dst)[96], const char* src)
	{
		if (!src)
			src = "?";
		// Keep the tail of long paths, where the file name is
		const size_t len = xr_strlen(src);
		if (len >= sizeof(dst))
			src += len - (sizeof(dst) - 1);
		strncpy_s(dst, sizeof(dst), src, _TRUNCATE);
	}
}

load_scope::load_scope(load_kind k, const char* n)
	: active(g_on != 0), kind(k), name(n), start(0), nested(0), bytes(0), parent(nullptr)
{
	if (!active)
		return;
	parent = top;
	top = this;
	start = CPU::QPC();
}

load_scope::~load_scope()
{
	if (!active)
		return;
	const u64 total = CPU::QPC() - start;
	top = parent;
	if (parent)
		parent->nested += total;
	const u64 self = total > nested ? total - nested : 0;

	xrCriticalSectionGuard guard(&lock);
	load_stat& s = current.load[kind];
	++s.count;
	s.ticks += self;
	s.bytes += bytes;
	if (self >= s.worst_ticks)
	{
		s.worst_ticks = self;
		copy_name(s.worst, name);
	}
}

bool add_call(call_kind k, u64 ticks)
{
	xrCriticalSectionGuard guard(&lock);
	call_stat& s = current.call[k];
	++s.count;
	s.ticks += ticks;
	if (ticks <= s.worst_ticks)
		return false;
	s.worst_ticks = ticks;
	s.worst[0] = 0;
	return true;
}

void name_call(call_kind k, u64 ticks, const char* name)
{
	xrCriticalSectionGuard guard(&lock);
	call_stat& s = current.call[k];
	if (s.worst_ticks == ticks)
		copy_name(s.worst, name);
}

void add_span(span_kind k, u64 ticks)
{
	xrCriticalSectionGuard guard(&lock);
	current.span[k] += ticks;
}

void take(frame_stats& out)
{
	xrCriticalSectionGuard guard(&lock);
	out = current;
	current = {};
}

float ms(u64 ticks)
{
	return float(double(ticks) * 1000.0 / double(CPU::qpc_freq));
}
} // namespace hitch
