#include <algorithm>
#include <functional>
#include <windows.h>
#include <avrt.h>

#include <stdint.h>
#include <stdbool.h>
#include <inttypes.h>
#include <string>
#include <vector>
#include <stdexcept>

#include <wil/result.h>
#include <wil/result_macros.h>
#include <wil/resource.h>

#include "audio-capture-helper.hpp"
#include "format-conversion.hpp"

AUDIOCLIENT_ACTIVATION_PARAMS AudioCaptureHelper::GetParams()
{
	auto mode = exclude ? PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE
			    : PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;

	return {
		.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK,
		.ProcessLoopbackParams =
			{
				.TargetProcessId = pid,
				.ProcessLoopbackMode = mode,
			},
	};
}

PROPVARIANT
AudioCaptureHelper::GetPropvariant(AUDIOCLIENT_ACTIVATION_PARAMS *params)
{
	return {
		.vt = VT_BLOB,
		.blob =
			{
				.cbSize = sizeof(*params),
				.pBlobData = (BYTE *)params,
			},
	};
}

// KSAUDIO_SPEAKER_* values from ksmedia.h, spelled out because ksmedia.h cannot
// be included alongside the COM headers this file needs. Matches the layouts
// libobs maps each channel count to (media-io/audio-io.h).
static DWORD GetChannelMask(WORD channels)
{
	switch (channels) {
	case 1:
		return 0x4; // KSAUDIO_SPEAKER_MONO
	case 2:
		return 0x3; // KSAUDIO_SPEAKER_STEREO
	case 3:
		return 0xB; // KSAUDIO_SPEAKER_2POINT1
	case 4:
		return 0x107; // KSAUDIO_SPEAKER_SURROUND
	case 5:
		return 0x10F; // KSAUDIO_SPEAKER_SURROUND | SPEAKER_LOW_FREQUENCY
	case 6:
		return 0x60F; // KSAUDIO_SPEAKER_5POINT1_SURROUND
	case 8:
		return 0x63F; // KSAUDIO_SPEAKER_7POINT1_SURROUND
	}

	return 0;
}

void AudioCaptureHelper::InitClient()
{
	auto params = GetParams();
	auto propvariant = GetPropvariant(&params);

	wil::com_ptr<IActivateAudioInterfaceAsyncOperation> async_op;

	// The completion handler is a COM object and outlives this scope from the
	// system's point of view: keep it heap-allocated and refcounted rather than
	// on the stack.
	auto completion_handler = Make<CompletionHandler>();
	THROW_IF_NULL_ALLOC(completion_handler.Get());

	THROW_IF_FAILED(ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
						    __uuidof(IAudioClient), &propvariant,
						    completion_handler.Get(), &async_op));

	// Never wait unbounded on the audio service: a wedged activation would
	// otherwise hang this thread forever, and with it our destructor's join
	// and (transitively) every other source's helper registration. The
	// refcounted completion handler safely outlives an abandoned wait.
	HANDLE waits[] = {completion_handler->event_finished.get(),
			  events[HelperEvents::Shutdown].get()};
	auto wait_result = WaitForMultipleObjects(ARRAYSIZE(waits), waits, FALSE, 10000);
	if (wait_result == WAIT_FAILED)
		THROW_LAST_ERROR();
	if (wait_result != WAIT_OBJECT_0)
		THROW_WIN32(wait_result == WAIT_TIMEOUT ? ERROR_TIMEOUT : ERROR_CANCELLED);

	THROW_IF_FAILED(completion_handler->activate_hr);

	client = completion_handler->client;

	// A bare WAVEFORMATEX carries no channel mask, which breaks layouts beyond
	// stereo. Mirror what OBS's own process-loopback source passes: an
	// extensible format with an explicit mask and float subformat.
	WAVEFORMATEXTENSIBLE wfext = {};
	wfext.Format = format;
	wfext.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
	wfext.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
	wfext.Samples.wValidBitsPerSample = format.wBitsPerSample;
	wfext.dwChannelMask = GetChannelMask(format.nChannels);
	wfext.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;

	THROW_IF_FAILED(
		client->Initialize(AUDCLNT_SHAREMODE_SHARED,
				   AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
				   5 * 10000000, 0, &wfext.Format, NULL));

	THROW_IF_FAILED(client->SetEventHandle(events[HelperEvents::PacketReady].get()));
}

void AudioCaptureHelper::InitCapture()
{
	InitClient();
	THROW_IF_FAILED(
		client->GetService(__uuidof(IAudioCaptureClient), capture_client.put_void()));
}

void AudioCaptureHelper::RegisterMixer(Mixer *mixer)
{
	auto lock = mixers_section.lock();
	mixers.insert(mixer);
}

bool AudioCaptureHelper::UnRegisterMixer(Mixer *mixer)
{
	auto lock = mixers_section.lock();
	mixers.erase(mixer);

	return mixers.size() == 0;
}

void AudioCaptureHelper::ForwardToMixers(UINT64 qpc_position, BYTE *data, UINT32 num_frames)
{
	auto lock = mixers_section.lock();

	for (auto *mixer : mixers)
		mixer->SubmitPacket(qpc_position, reinterpret_cast<float *>(data), num_frames);
}

void AudioCaptureHelper::ForwardPacket()
{
	UINT32 num_frames = 0;
	THROW_IF_FAILED(capture_client->GetNextPacketSize(&num_frames));

	while (num_frames > 0) {
		BYTE *new_data = nullptr;
		DWORD flags = 0;
		UINT64 qpc_position = 0;

		// AUDCLNT_S_BUFFER_EMPTY is a success HRESULT; the process-loopback
		// mixer can drain between GetNextPacketSize and GetBuffer and leave
		// new_data, num_frames and flags untouched. Do not forward or call
		// ReleaseBuffer when no buffer was acquired.
		const HRESULT hr = capture_client->GetBuffer(&new_data, &num_frames, &flags, NULL,
							     &qpc_position);
		THROW_IF_FAILED(hr);
		if (hr == AUDCLNT_S_BUFFER_EMPTY)
			break;

		if (num_frames > 0) {
			if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
				// Forward explicit silence instead of a gap: the mixer keeps a
				// continuous timeline and OBS never sees the stream stall.
				silence_buffer.assign((std::size_t)num_frames * format.nChannels,
						      0.0f);
				ForwardToMixers(qpc_position,
						reinterpret_cast<BYTE *>(silence_buffer.data()),
						num_frames);
			} else if (new_data) {
				ForwardToMixers(qpc_position, new_data, num_frames);
			}
		}

		if ((flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) && !warned_discontinuity) {
			warn("data discontinuity flag set");
			warned_discontinuity = true;
		}

		if ((flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) && !warned_timestamp_error) {
			warn("timestamp error flag set");
			warned_timestamp_error = true;
		}

		THROW_IF_FAILED(capture_client->ReleaseBuffer(num_frames));
		THROW_IF_FAILED(capture_client->GetNextPacketSize(&num_frames));
	}
}

void AudioCaptureHelper::Capture(ULONGLONG &stream_started)
{
	InitCapture();
	THROW_IF_FAILED(client->Start());
	stream_started = GetTickCount64();
	last_error = S_OK;
	warned_discontinuity = false;
	warned_timestamp_error = false;

	bool shutdown = false;
	while (!shutdown) {
		auto event_id = WaitForMultipleObjects(static_cast<DWORD>(events.size()),
						       events[0].addressof(), FALSE, INFINITE);

		switch (event_id) {
		case HelperEvents::PacketReady:
			ForwardPacket();
			break;

		case HelperEvents::Shutdown:
			shutdown = true;
			break;

		default:
			// Surface it like any other stream failure: the retry loop
			// and the status line both need to see it.
			if (event_id == WAIT_FAILED)
				THROW_LAST_ERROR();
			THROW_WIN32(ERROR_INVALID_STATE);
		}
	}

	client->Stop();
}

void AudioCaptureHelper::CaptureSafe()
{
	// This thread does all the COM work; initialize COM here, not on the thread
	// that constructed us. Nothing may throw out of this function - it is the
	// thread's entry point, and that would terminate OBS - so a failure here
	// is reported like any other capture failure instead.
	HRESULT com = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	if (FAILED(com)) {
		last_error = com;
		error("COM initialization failed for pid %lu (0x%08lX)", pid,
		      static_cast<unsigned long>(com));
		return;
	}
	auto couninit = wil::scope_exit([] { ::CoUninitialize(); });

	// Register with the multimedia scheduler so packet deadlines survive CPU
	// contention (game + encoder): plain-priority threads getting starved is
	// what audible crackling under load is made of. Reverted on the way out.
	DWORD mmcss_task = 0;
	HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmcss_task);
	if (!mmcss)
		warn("MMCSS registration failed (%lu)", GetLastError());
	auto mmcss_revert = wil::scope_exit([&] {
		if (mmcss)
			AvRevertMmThreadCharacteristics(mmcss);
	});

	// The stream dies when the device changes or the target exits
	// (AUDCLNT_E_DEVICE_INVALIDATED and friends). Retry until we are shut
	// down; if the session is truly gone the SessionMonitor will destroy us
	// shortly anyway. Hotkey mode has no such supervisor: a target that dies
	// without ever owning an audio session leaves us failing forever, so back
	// off instead of hammering the log every two seconds indefinitely.
	DWORD retry_delay = 2000;
	constexpr DWORD max_retry_delay = 60000;
	constexpr ULONGLONG live_capture_threshold = 10000;

	while (true) {
		// Set once the stream is running, so time spent in a slow or
		// timed-out activation never counts as live capture.
		ULONGLONG stream_started = 0;
		HRESULT failure = E_FAIL;
		std::string what;

		try {
			Capture(stream_started);
			// Release the stream here, inside this thread's COM scope,
			// not later on whichever thread destroys us.
			client = nullptr;
			capture_client = nullptr;
			return;
		} catch (const wil::ResultException &e) {
			failure = e.GetErrorCode();
			what = e.what();
		} catch (const std::exception &e) {
			// Anything escaping this thread would std::terminate all of
			// OBS; keep the net as wide as the session monitor's.
			what = e.what();
		}

		client = nullptr;
		capture_client = nullptr;

		// Being shut down mid-activation is not a capture failure.
		if (WaitForSingleObject(events[HelperEvents::Shutdown].get(), 0) == WAIT_OBJECT_0)
			return;

		last_error = failure;
		error("capture failed for pid %lu: %s", pid, what.c_str());

		// A capture that ran for a while before dying is a fresh failure
		// (device change, target exit), not another round of the same one:
		// re-attach promptly instead of continuing a grown backoff.
		if (stream_started != 0 && GetTickCount64() - stream_started >= live_capture_threshold)
			retry_delay = 2000;

		if (WaitForSingleObject(events[HelperEvents::Shutdown].get(), retry_delay) == WAIT_OBJECT_0)
			return;

		info("retrying capture for pid %lu", pid);
		retry_delay = std::min(retry_delay * 2, max_retry_delay);
	}
}

AudioCaptureHelper::AudioCaptureHelper(Mixer *mixer, WAVEFORMATEX format, DWORD pid, bool exclude)
	: pid{pid}, exclude{exclude}, mixers{mixer}, format{format}
{
	// Shutdown is manual-reset: it is waited on in more than one place
	// (activation, the capture loop, the retry backoff), and an auto-reset
	// event consumed by one of those waits would leave the others - and our
	// destructor's join - waiting forever.
	events[HelperEvents::PacketReady].create();
	events[HelperEvents::Shutdown].create(wil::EventOptions::ManualReset);

	capture_thread = std::thread(&AudioCaptureHelper::CaptureSafe, this);
}

AudioCaptureHelper::~AudioCaptureHelper()
{
	auto lock = mixers_section.lock();
	mixers.clear();
	lock.reset();

	events[HelperEvents::Shutdown].SetEvent();
	capture_thread.join();
}
