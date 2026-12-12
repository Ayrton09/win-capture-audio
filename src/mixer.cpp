#include "mixer.hpp"
#include <util/util_uint64.h>
#include "format-conversion.hpp"
#include "wil/result_macros.h"
#include <algorithm>
#include <basetsd.h>
#include <memory>
#include <processthreadsapi.h>
#include <threadpoollegacyapiset.h>
#include <avrt.h>
#include <winbase.h>
#include <winuser.h>

UINT64 Mixer::GetCurrentTimestamp()
{
	// The old implementation multiplied QPC ticks by (10000000 / frequency) in
	// integer arithmetic: exact only when QPC runs at 10 MHz, and *zero* (i.e. no
	// audio at all) on machines where the frequency is higher. os_gettime_ns is
	// the same QPC clock, scaled correctly by libobs.
	return os_gettime_ns() / 100;
}

// Single-floor 128-bit conversions: the old two-step ns round-trips lost up
// to ~100ns per call, and frames * 1e9 overflows UINT64 within days of
// accumulated frames.
//
// Durations round to the nearest frame rather than down: timestamps (ours via
// FramesToDuration, and WASAPI's) sit up to one 100ns unit short of the exact
// frame time, and flooring turned that into a whole frame - packets placed one
// frame off, one sample summed twice and a zero left behind. floor(2x) is
// odd exactly when x's fraction is >= 0.5, so this stays one 128-bit division.
std::size_t Mixer::DurationToFrames(UINT64 duration)
{
	return (std::size_t)((util_mul_div64(duration, 2ULL * format.nSamplesPerSec, 10000000ULL) + 1) /
			     2);
}

UINT64 Mixer::FramesToDuration(std::size_t frames)
{
	return util_mul_div64(frames, 10000000ULL, format.nSamplesPerSec);
}

void Mixer::AdoptTimeline(UINT64 timestamp)
{
	// mix_timestamp is always re-derived as anchor + FramesToDuration(total
	// consumed frames) - one floor of one product from a fixed origin - so
	// per-tick rounding error cannot ratchet into gaps or timestamp drift.
	mix_timestamp = timestamp;
	timeline_anchor = timestamp;
	timeline_frames = 0;
}

void Mixer::ProcessInput(UINT64 now, UINT64 input_timestamp, std::vector<float> &input_buffer)
{
	// A packet stamped ahead of the clock is a broken timestamp: capture
	// timestamps say when the audio was recorded, which is always in the past.
	// Adopting one as the timeline would make every correct packet after it
	// "late" and mute the source until the clock caught up with it.
	if (input_timestamp > now + 1000 * ms_in_ts) {
		if (now - last_future_warning >= 5000 * ms_in_ts) {
			warn("mix input packet stamped ahead of the clock - dropped");
			last_future_warning = now;
		}

		return;
	}

	// An empty mix normally starts a fresh timeline at the packet - except
	// for a packet older than what Tick has already handed to OBS (it drained
	// the mix just before this one arrived): adopting that would rewind OBS's
	// timestamps, so trim it against the frontier like any late packet below.
	if (mix.size() == 0 && input_timestamp >= mix_timestamp) {
		AdoptTimeline(input_timestamp);
		mix = std::move(input_buffer);

		return;
	}

	if (input_timestamp < mix_timestamp) {
		// Salvage whatever part of a late packet still overlaps the mix
		// window instead of dropping the whole thing; with several capture
		// helpers running, dropping made all but one process intermittent.
		auto skip = format.nChannels * DurationToFrames(mix_timestamp - input_timestamp);
		if (skip >= input_buffer.size()) {
			warn("late mix input packet - dropped");
			return;
		}

		input_buffer.erase(input_buffer.begin(), input_buffer.begin() + skip);
		input_timestamp = mix_timestamp;
	}

	auto offset = format.nChannels * DurationToFrames(input_timestamp - mix_timestamp);

	// A stalled tick timer or a wild input timestamp must not grow the mix
	// without bound; past this point something is broken, so restart cleanly.
	// (Not static: each Mixer's cap must follow its own format.)
	const std::size_t max_mix_samples = format.nChannels * DurationToFrames(5000 * ms_in_ts);
	if (offset + input_buffer.size() > max_mix_samples) {
		warn("mix buffer overflow - resetting");
		AdoptTimeline(input_timestamp);
		mix = std::move(input_buffer);
		return;
	}

	if (offset + input_buffer.size() > mix.size())
		mix.resize(offset + input_buffer.size());

	for (std::size_t i = 0; i < input_buffer.size(); ++i)
		mix[offset + i] += input_buffer[i];
}

void Mixer::ProcessInput()
{
	// Take the queued packets and mix them outside the lock: the capture
	// threads need it for every packet they submit, and should not wait
	// while the mix is summed and resized.
	std::queue<std::tuple<UINT64, std::vector<float>>> pending;

	auto lock = input_section.lock();
	pending.swap(input_queue);
	lock.reset();

	const UINT64 now = GetCurrentTimestamp();

	while (pending.size() > 0) {
		auto &[input_timestamp, input_buffer] = pending.front();
		ProcessInput(now, input_timestamp, input_buffer);
		pending.pop();
	}
}

std::size_t Mixer::TimestampToMixOffset(UINT64 timestamp)
{
	if (timestamp < mix_timestamp)
		return 0;

	return std::min<std::size_t>(mix.size() / format.nChannels,
				     DurationToFrames(timestamp - mix_timestamp));
}

std::tuple<std::size_t, std::size_t> Mixer::CalculateCutoff(UINT64 timestamp)
{
	const UINT64 start_window = cutoff_start.load(std::memory_order_relaxed);
	const UINT64 end_window = cutoff_end.load(std::memory_order_relaxed);

	if (timestamp < end_window)
		return {0, 0};

	if (timestamp < start_window)
		return {0, TimestampToMixOffset(timestamp - end_window)};

	auto start = TimestampToMixOffset(timestamp - start_window);
	auto end = TimestampToMixOffset(timestamp - end_window);

	return {start, end};
}

void Mixer::Tick()
{
	ProcessInput();

	if (mix.size() == 0)
		return;

	UINT64 current_timestamp = GetCurrentTimestamp();
	auto [start, end] = CalculateCutoff(current_timestamp);

	if (start * format.nChannels >= mix.size()) {
		mix.clear();
		return;
	}

	// end < start would make (end - start) wrap around as size_t and hand OBS a
	// gigantic frame count read past the buffer. It cannot happen while
	// cutoff_start > cutoff_end, but that invariant now depends on a runtime
	// setting, so do not leave it to trust.
	if (end <= start)
		return;

	obs_source_audio obs_packet = {
		.frames = static_cast<UINT32>(end - start),
		.speakers = get_obs_speaker_layout(&format),
		.format = get_obs_format(&format),
		.samples_per_sec = format.nSamplesPerSec,
		.timestamp = (mix_timestamp + FramesToDuration(start)) * 100,
	};

	obs_packet.data[0] = reinterpret_cast<BYTE *>(mix.data() + start * format.nChannels);
	obs_source_output_audio(source, &obs_packet);

	// Drop the consumed head in place; the old code allocated a fresh vector
	// on every tick (100x per second).
	mix.erase(mix.begin(), mix.begin() + end * format.nChannels);

	timeline_frames += end;
	mix_timestamp = timeline_anchor + FramesToDuration(timeline_frames);
}

void Mixer::Run()
{
	// Register with the multimedia scheduler: the 10ms tick has to hold its
	// deadline under CPU contention or the output stutters (see also the
	// THREAD_PRIORITY_HIGHEST fallback set by the constructor). Reverted on
	// the way out.
	DWORD mmcss_task = 0;
	HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmcss_task);
	if (!mmcss)
		warn("MMCSS registration failed (%lu)", GetLastError());
	auto mmcss_revert = wil::scope_exit([&] {
		if (mmcss)
			AvRevertMmThreadCharacteristics(mmcss);
	});

	// Force message queue creation
	MSG msg;
	PeekMessageA(&msg, NULL, WM_USER, WM_USER, PM_NOREMOVE);

	worker_ready.SetEvent();

	bool shutdown = false;
	while (!shutdown) {
		auto ret = GetMessage(&msg, reinterpret_cast<HWND>(-1), 0, 0);
		if (ret == 0 || ret == -1) {
			debug("shutting down");
			break;
		}

		switch (msg.message) {
		case MixerEvents::Shutdown:
			debug("shutting down");
			shutdown = true;
			break;

		case MixerEvents::Tick:
			Tick();
			break;
		}
	}
}

void Mixer::SubmitPacket(UINT64 timestamp, float *data, UINT32 num_frames)
{
	std::size_t report_dropped = 0;

	auto lock = input_section.lock();

	if (input_queue.size() >= max_queued_packets) {
		input_queue.pop();
		++dropped_packets;
	}

	auto &[_, buffer] = input_queue.emplace(timestamp, 0);
	buffer.assign(data, data + num_frames * format.nChannels);

	if (dropped_packets > 0) {
		const ULONGLONG now = GetTickCount64();
		if (last_drop_warning == 0 || now - last_drop_warning >= 5000) {
			report_dropped = dropped_packets;
			dropped_packets = 0;
			last_drop_warning = now;
		}
	}

	lock.reset();

	if (report_dropped > 0)
		warn("mix input queue full - %zu packet(s) discarded; the mixer is not keeping up",
		     report_dropped);
}

static void CALLBACK post_tick(PVOID param, BOOLEAN)
{
	auto worker_tid = static_cast<DWORD>(reinterpret_cast<uintptr_t>(param));
	PostThreadMessageW(worker_tid, MixerEvents::Tick, NULL, NULL);
}

Mixer::Mixer(obs_source_t *source, WAVEFORMATEX format) : source{source}, format{format}
{
	worker_thread = std::thread(&Mixer::Run, this);
	worker_tid = GetThreadId(worker_thread.native_handle());

	SetThreadPriority(worker_thread.native_handle(), THREAD_PRIORITY_HIGHEST);
	if (!CreateTimerQueueTimer(&timer, NULL, post_tick,
				   reinterpret_cast<void *>(static_cast<uintptr_t>(worker_tid)),
				   tick_interval, tick_interval, WT_EXECUTEINTIMERTHREAD))
		error("failed to create tick timer (%lu)", GetLastError());
}

Mixer::~Mixer()
{
	if (timer && !DeleteTimerQueueTimer(NULL, timer, INVALID_HANDLE_VALUE))
		warn("DeleteTimerQueueTimer failed (%lu)", GetLastError());

	worker_ready.wait();
	PostShutdownMessage(worker_tid, MixerEvents::Shutdown);
	worker_thread.join();
}
