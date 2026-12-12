#pragma once

#include <atomic>
#include <thread>
#include <queue>
#include <vector>

#include <windows.h>
#include <mmreg.h>
#include <wil/resource.h>

#include <obs.h>

#include "common.hpp"

namespace MixerEvents {
enum MixerEvents {
	Shutdown = WM_USER,
	Tick,
};
}

class Mixer {
private:
	static const UINT64 ms_in_ts = 10000;

	// cutoff_end is how long we wait for late packets from other capture
	// helpers before shipping audio to OBS, i.e. the latency this source
	// adds. cutoff_start bounds how far back we still emit. Runtime-settable:
	// capturing a single application does not need the safety margin that
	// mixing several does.
	std::atomic<UINT64> cutoff_start{120 * ms_in_ts};
	std::atomic<UINT64> cutoff_end{40 * ms_in_ts};

	static const DWORD tick_interval = 10;

	obs_source_t *source;

	std::thread worker_thread;
	DWORD worker_tid;
	wil::unique_event worker_ready{wil::EventOptions::ManualReset};

	HANDLE timer = NULL;

	WAVEFORMATEX format;

	// Packets are 10ms each and the worker drains the queue every tick, so
	// this is never reached while it runs; it only bounds the memory held if
	// the worker stops draining (no tick timer, or stalled).
	static const std::size_t max_queued_packets = 2000;

	wil::critical_section input_section;
	std::queue<std::tuple<UINT64, std::vector<float>>> input_queue;

	// Packets discarded at the cap since the last warning about it, and when
	// that warning was logged. Guarded by input_section.
	std::size_t dropped_packets = 0;
	ULONGLONG last_drop_warning = 0;

	// When the last "timestamp ahead of the clock" warning was logged.
	UINT64 last_future_warning = 0;

	UINT64 mix_timestamp = 0;
	// Fixed origin of the current mix timeline (see AdoptTimeline).
	UINT64 timeline_anchor = 0;
	UINT64 timeline_frames = 0;
	std::vector<float> mix;

	UINT64 GetCurrentTimestamp();
	std::size_t DurationToFrames(UINT64 duration);
	UINT64 FramesToDuration(std::size_t frames);

	std::size_t TimestampToMixOffset(UINT64 timestamp);
	std::tuple<std::size_t, std::size_t> CalculateCutoff(UINT64 timestamp);

	void AdoptTimeline(UINT64 timestamp);
	void ProcessInput(UINT64 now, UINT64 input_timestamp, std::vector<float> &input_buffer);
	void ProcessInput();

	void Tick();
	void Run();

public:
	WAVEFORMATEX GetFormat() { return format; }

	// cutoff_start must stay strictly greater than cutoff_end (see Tick).
	void SetLowLatency(bool low)
	{
		static_assert(60 > 20 && 120 > 40, "cutoff_start must exceed cutoff_end");

		// Widen the window before narrowing it so the invariant holds even
		// for a worker tick that lands between these two stores.
		if (low) {
			cutoff_start = 60 * ms_in_ts;
			cutoff_end = 20 * ms_in_ts;
		} else {
			cutoff_end = 40 * ms_in_ts;
			cutoff_start = 120 * ms_in_ts;
		}
	}

	void SubmitPacket(UINT64 timestamp, float *data, UINT32 num_frames);

	Mixer(obs_source_t *source, WAVEFORMATEX format);
	~Mixer();
};