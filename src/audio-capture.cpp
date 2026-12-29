#include <cstdint>
#include <cmath>
#include <cstdio>
#include <algorithm>
#include <atomic>
#include <functional>
#include <optional>
#include <string>
#include <format>
#include <set>
#include <unordered_map>
#include <vector>

#include <windows.h>
#include <stringapiset.h>
#include <processthreadsapi.h>
#include <mmreg.h>
#include <audiopolicy.h>
#include <audioclientactivationparams.h>
#include <tlhelp32.h>
#include <psapi.h>

#include <obs.h>
#include <obs-module.h>
#include <obs-data.h>
#include <obs-properties.h>
#include <util/bmem.h>
#include <util/platform.h>
#include <util/dstr.h>
#include <winuser.h>

#include "wil/result.h"
#include "wil/result_macros.h"

#include "audio-capture.hpp"
#include "audio-capture-helper-manager.hpp"

AudioCaptureHelperManager helper_manager;

// Set by obs_module_load (plugin.cpp).
extern bool windows_supports_process_loopback;

// Sources currently alive; read by obs_module_unload (plugin.cpp).
std::atomic<int> live_audio_captures{0};

// Case folding must be Unicode-aware: executable names are UTF-8 and Windows
// filenames case-fold beyond ASCII, so a byte-wise tolower() would fail to
// match names containing accented or non-Latin letters.
static std::wstring Utf8ToLowerWide(const char *utf8)
{
	int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
	if (n <= 1)
		return {};

	std::wstring wide(static_cast<std::size_t>(n) - 1, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wide.data(), n);
	CharLowerBuffW(wide.data(), static_cast<DWORD>(wide.size()));
	return wide;
}

// Wildcard match over pre-folded wide strings: '*' spans any run, '?' any
// single character.
static bool WildcardMatch(const wchar_t *pattern, const wchar_t *str)
{
	const wchar_t *star = nullptr;
	const wchar_t *star_str = nullptr;

	while (*str) {
		if (*pattern == *str || *pattern == L'?') {
			++pattern;
			++str;
		} else if (*pattern == L'*') {
			star = pattern++;
			star_str = str;
		} else if (star) {
			pattern = star + 1;
			str = ++star_str;
		} else {
			return false;
		}
	}

	while (*pattern == L'*')
		++pattern;

	return *pattern == L'\0';
}

static bool MatchesAnyExecutable(const std::set<std::string> &patterns, const std::string &executable)
{
	auto folded = Utf8ToLowerWide(executable.c_str());

	for (const auto &pattern : patterns) {
		if (WildcardMatch(Utf8ToLowerWide(pattern.c_str()).c_str(), folded.c_str()))
			return true;
	}

	return false;
}

// Full parent map of every process in the system. The map must cover
// non-session processes too: a session pid's capture-relevant ancestor can sit
// behind any number of session-less intermediates (game -> launcher -> child),
// and a parents-of-sessions-only map cannot see across them.
//
// Nothing when the process list cannot be read, or cannot be read to its end.
// An empty or cut short map would say that processes have no parent, and every
// decision built on it - what an excluded application started, what OBS
// descends from, which captures already cover one another - would quietly
// come out wrong.
static std::optional<std::unordered_map<DWORD, DWORD>> GetProcessParents()
{
	std::unordered_map<DWORD, DWORD> parent_map;

	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snapshot == INVALID_HANDLE_VALUE) {
		warn("CreateToolhelp32Snapshot failed (%lu)", GetLastError());
		return std::nullopt;
	}

	wil::unique_handle handle{snapshot};

	PROCESSENTRY32W info;
	info.dwSize = sizeof(PROCESSENTRY32W);

	for (bool ret = Process32FirstW(handle.get(), &info); ret;
	     ret = Process32NextW(handle.get(), &info))
		parent_map[info.th32ProcessID] = info.th32ParentProcessID;

	// A complete walk ends with ERROR_NO_MORE_FILES, and always contains at
	// least this process.
	const DWORD end = GetLastError();
	if (end != ERROR_NO_MORE_FILES || !parent_map.contains(GetCurrentProcessId())) {
		warn("reading the process list failed (%lu)", end);
		return std::nullopt;
	}

	return parent_map;
}

// Calls visit(ancestor) for each proper ancestor of pid, nearest first, until
// visit returns true (found) or the chain ends. Bounded and cycle-guarded:
// a stale snapshot can contain parent cycles from pid reuse.
static bool AnyAncestor(const std::unordered_map<DWORD, DWORD> &parents, DWORD pid,
			const std::function<bool(DWORD)> &visit)
{
	std::set<DWORD> seen;
	DWORD current = pid;

	for (int depth = 0; depth < 64; ++depth) {
		auto it = parents.find(current);
		if (it == parents.end())
			return false;

		DWORD parent = it->second;
		if (parent == 0 || parent == current || !seen.insert(parent).second)
			return false;

		if (visit(parent))
			return true;

		current = parent;
	}

	return false;
}

enum class ProcessState { Gone, Unknown, Alive };

// Whether pid still names a running process, and when that process was created
// (0 unless Alive). Unknown: it exists but cannot be queried.
static ProcessState QueryProcess(DWORD pid, ULONGLONG &created)
{
	created = 0;

	wil::unique_process_handle process{
		OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, false, pid)};
	if (!process)
		return GetLastError() == ERROR_ACCESS_DENIED ? ProcessState::Unknown
							     : ProcessState::Gone;

	DWORD exit_code = 0;
	if (GetExitCodeProcess(process.get(), &exit_code) && exit_code != STILL_ACTIVE)
		return ProcessState::Gone;

	FILETIME creation, exit, kernel, user;
	if (!GetProcessTimes(process.get(), &creation, &exit, &kernel, &user))
		return ProcessState::Unknown;

	created = (static_cast<ULONGLONG>(creation.dwHighDateTime) << 32) | creation.dwLowDateTime;
	return ProcessState::Alive;
}

std::optional<std::set<DWORD>>
AudioCapture::DeDuplicateCaptureList(const std::set<DWORD> &pids,
				     const std::set<DWORD> &exclude_pids,
				     const std::set<DWORD> &excluded_trees,
				     bool independent_children, const std::set<DWORD> &independent_pids)
{
	auto process_parents = GetProcessParents();
	if (!process_parents)
		return std::nullopt;

	const auto &parents = *process_parents;

	// WASAPI process loopback captures the whole process tree, so any
	// candidate that is an ancestor of an excluded pid - at any depth, not
	// just the direct parent - would pull the excluded audio back in.
	std::set<DWORD> candidates = pids;
	for (auto excluded : exclude_pids) {
		AnyAncestor(parents, excluded, [&](DWORD ancestor) {
			candidates.erase(ancestor);
			return false;
		});
	}

	// The other direction: a candidate started by an excluded application
	// belongs to that application's tree, whatever its executable is called.
	// Windows leaves the whole tree out when it excludes one natively, and
	// the per-application fallback has to agree with it.
	std::erase_if(candidates, [&](DWORD pid) {
		return AnyAncestor(parents, pid,
				   [&](DWORD ancestor) { return excluded_trees.contains(ancestor); });
	});

	// Some applications are not audible through their selected ancestor's
	// Windows loopback capture. Allow separate helpers for matching PIDs,
	// but only after applying both exclusion/feedback filters above.
	if (independent_children)
		return candidates;

	// A candidate whose ancestor chain reaches another candidate is covered
	// by that ancestor's capture; only chain-tops become capture roots.
	std::set<DWORD> roots;
	for (auto pid : candidates) {
		bool covered = AnyAncestor(parents, pid, [&](DWORD ancestor) {
			return candidates.contains(ancestor);
		});

		if (!covered || independent_pids.contains(pid))
			roots.insert(pid);
	}

	// Snapshot-stale parent cycles could mark every candidate as covered by
	// another; capture everything rather than silently capturing nothing.
	if (roots.empty() && !candidates.empty())
		return candidates;

	return roots;
}

void AudioCapture::StartCapture(const std::set<DWORD> &new_pids, bool exclude)
{
	// Switching between include and exclude means every existing helper is the
	// wrong kind; drop them all before registering the new ones.
	if (exclude != capture_exclude)
		StopCapture();

	for (auto pid : pids) {
		if (new_pids.contains(pid))
			continue;

		helper_manager.UnRegisterMixer(pid, capture_exclude, &mixer.value());
	}

	for (auto new_pid : new_pids) {
		if (pids.contains(new_pid))
			continue;

		helper_manager.RegisterMixer(new_pid, exclude, &mixer.value());
	}

	auto lock = pids_section.lock();
	pids = new_pids;
	capture_exclude = exclude;
}

void AudioCapture::StopCapture()
{
	for (auto pid : pids)
		helper_manager.UnRegisterMixer(pid, capture_exclude, &mixer.value());

	decided_for.reset();

	auto lock = pids_section.lock();
	pids.clear();
	capture_exclude = false;
}

// One snapshot of both: read separately, a mode switch on the worker in
// between would pair the old pids with the new mode.
std::pair<std::set<DWORD>, bool> AudioCapture::GetCaptureState()
{
	auto lock = pids_section.lock();
	return {pids, capture_exclude};
}

void AudioCapture::WorkerUpdate()
{
	retry_update = false;

	auto config_lock = config_section.lock();
	auto config = this->config;
	config_lock.reset();

	if (config.mode == MODE_HOTKEY) {
		// Whatever is captured from here on was picked with the hotkey, not
		// worked out from the session mode settings.
		decided_for.reset();

		if (config.hotkey_pid == 0) {
			StopCapture();
			return;
		}

		ULONGLONG created = 0;
		auto state = QueryProcess(config.hotkey_pid, created);
		if (state == ProcessState::Gone ||
		    (state == ProcessState::Alive && config.hotkey_process_created != 0 &&
		     created != config.hotkey_process_created)) {
			// The process has exited (or its id already belongs to another
			// one). Forget the target, so a later process that gets the
			// same id is never taken for it.
			auto lock = config_section.lock();
			if (this->config.hotkey_pid == config.hotkey_pid &&
			    this->config.hotkey_process_created == config.hotkey_process_created) {
				this->config.hotkey_pid = 0;
				this->config.hotkey_process_created = 0;
			}
			lock.reset();

			StopCapture();
			return;
		}

		StartCapture({config.hotkey_pid}, false);
		return;
	}

	// What to do when what should be captured cannot be worked out: no session
	// list that can be trusted, or no process list. Anything that leaves
	// applications out is stopped, because guessing there can let an excluded
	// application into the recording. A capture of listed applications was
	// decided from good information and is harmless to keep, so it stays as
	// it is until the next update can decide again - but only while it still
	// answers the settings it was decided for: after a change it would be
	// capturing what the user has just taken off the list.
	const bool independent_children = !config.exclude && config.independent_children;
	const auto independent_executables = config.exclude || independent_children
		? std::set<std::string>{} : config.independent_executables;
	const CaptureDecision wanted{config.exclude, independent_children, config.executables,
				     independent_executables};
	auto cannot_decide = [&] {
		if (config.exclude || capture_exclude || decided_for != wanted)
			StopCapture();
	};

	// Nothing tells us when the process list becomes readable again, so ask
	// again shortly instead of waiting for the next session to come or go.
	auto no_process_list = [&] {
		cannot_decide();
		retry_update = true;
	};

	auto start = [&](const std::set<DWORD> &new_pids, bool exclude) {
		StartCapture(new_pids, exclude);
		decided_for = wanted;
	};

	// An empty list from a monitor that is still starting, or that has
	// stopped, says nothing about what is playing: exclude mode would take it
	// for "none of the excluded applications is running" and capture the
	// whole system, the excluded applications included. The monitor notifies
	// us when it becomes ready and when it stops, which brings us back here.
	auto *monitor = SessionMonitor::Instance();
	auto ready_sessions = monitor ? monitor->GetReadySessions() : std::nullopt;
	if (!ready_sessions) {
		cannot_decide();
		return;
	}

	const auto &sessions = *ready_sessions;

	std::set<DWORD> capture_pids;
	std::set<DWORD> exclude_pids;
	std::set<DWORD> independent_pids;

	const DWORD self = GetCurrentProcessId();

	for (auto &[key, executable] : sessions) {
		// Never treat OBS's own sessions (audio monitoring) as capturable,
		// in either mode: a wildcard that matches obs64.exe, or exclude
		// mode's enumeration fallback, would feed OBS's output back into
		// the capture. The native single-tree exclude path already gets
		// this right when it excludes our own process.
		if (key.pid == self)
			continue;

		if ((!MatchesAnyExecutable(config.executables, executable)) ^ config.exclude) {
			exclude_pids.insert(key.pid);
			continue;
		}

		capture_pids.insert(key.pid);
		if (MatchesAnyExecutable(independent_executables, executable))
			independent_pids.insert(key.pid);
	}

	if (config.exclude) {
		if (exclude_pids.size() > 0) {
			// Windows can capture "everything except this process tree"
			// natively, with a single client. That is both cheaper than one
			// helper per application and more complete: it also covers
			// system sounds and anything that never shows up as a tracked
			// audio session.
			//
			// The API takes a single target, so this only applies when the
			// excluded executables resolve to one process tree; otherwise
			// fall back to enumerating everything that should be captured.
			auto excluded_roots = AudioCapture::DeDuplicateCaptureList(exclude_pids);
			if (!excluded_roots) {
				no_process_list();
				return;
			}

			if (excluded_roots->size() == 1) {
				start(*excluded_roots, true);
				return;
			}
		} else {
			// None of the excluded executables is running. Enumerating
			// sessions here (like the multi-tree case below) would make the
			// capture depend on whether the excluded application is alive:
			// system sounds and sessionless applications would drop out
			// until it starts playing. Keep the native whole-system capture
			// by excluding our own process tree instead - it always exists,
			// can never match a target, and keeps OBS's own audio
			// monitoring out of the capture.
			start({self}, true);
			return;
		}
	}

	// A capture covers the target's whole process tree, so a target OBS
	// descends from (a launcher, a terminal) would bring OBS's monitoring
	// output in with it. Listing our own process as excluded drops every
	// such ancestor, the same way the hotkey refuses them.
	auto keep_out = config.exclude ? exclude_pids : std::set<DWORD>();
	keep_out.insert(self);

	auto roots = AudioCapture::DeDuplicateCaptureList(
		capture_pids, keep_out, config.exclude ? exclude_pids : std::set<DWORD>(),
		independent_children, independent_pids);
	if (!roots) {
		no_process_list();
		return;
	}

	if (roots->size() == 0) {
		StopCapture();
		return;
	}

	// Log explicit PID selections when this diagnostic override is active or
	// when an include-mode selection removes matching PIDs. Avoid logging
	// repeatedly if the settings and active capture roots have not changed.
	if (!config.exclude && (independent_children || !independent_pids.empty() || *roots != capture_pids) &&
	    (decided_for != wanted || *roots != pids)) {
		auto pid_list = [](const std::set<DWORD> &ids) {
			std::string result;
			for (auto pid : ids) {
				if (!result.empty())
					result += ", ";
				result += std::to_string(pid);
			}
			return result;
		};
		info("include selection: independent children=%s; matched PIDs=[%s]; forced PIDs=[%s]; capture PIDs=[%s]",
		     independent_children ? "on" : "off", pid_list(capture_pids).c_str(),
		     pid_list(independent_pids).c_str(), pid_list(*roots).c_str());
	}

	start(*roots, false);
}

bool AudioCapture::Tick(const MSG &msg)
{
	bool shutdown = false;

	switch (msg.message) {
	case CaptureEvents::Shutdown:
		debug("shutting down");
		shutdown = true;

		break;

	case CaptureEvents::Update:
	case CaptureEvents::SessionAdded:
	case CaptureEvents::SessionExpired: {
		// One update reads the current state, so it answers every request
		// already queued: an application starting up posts a burst of
		// session events, and each one used to cost a full process
		// snapshot. Shutdown sits outside this range and stays queued.
		MSG pending;
		while (PeekMessage(&pending, reinterpret_cast<HWND>(-1), CaptureEvents::Update,
				   CaptureEvents::SessionExpired, PM_REMOVE))
			;

		WorkerUpdate();
		break;
	}

	default:
		warn("unexpected event id, ignoring");
		break;
	}

	return shutdown;
}

void AudioCapture::Run()
{
	// Force message queue creation
	MSG msg;
	PeekMessageA(&msg, NULL, WM_USER, WM_USER, PM_NOREMOVE);

	worker_ready.SetEvent();

	// Before current thread is running, any message won't be sent successfully.
	// So here send Update again to make sure Tick() can be called once.
	PostThreadMessageA(GetCurrentThreadId(), CaptureEvents::Update, NULL, NULL);

	// How long to wait before an update that could not read the process list
	// is tried again. Doubles while it keeps failing, so a lasting failure
	// costs a snapshot and a log line once a minute, not every two seconds.
	constexpr DWORD first_retry_delay = 2000;
	constexpr DWORD max_retry_delay = 60000;
	DWORD retry_delay = first_retry_delay;

	bool shutdown = false;
	while (!shutdown) {
		bool timed_retry = false;

		if (!retry_update) {
			retry_delay = first_retry_delay;

			auto ret = GetMessage(&msg, reinterpret_cast<HWND>(-1), 0, 0);
			if (ret == 0 || ret == -1) {
				debug("shutting down");
				break;
			}
		} else if (PeekMessage(&msg, reinterpret_cast<HWND>(-1), 0, 0, PM_REMOVE)) {
			if (msg.message == WM_QUIT) {
				debug("shutting down");
				break;
			}
		} else {
			// Nothing queued: sleep until a message arrives or the retry is
			// due. The wait only wakes for messages posted after the peek
			// above, which is why the queue is checked first.
			if (MsgWaitForMultipleObjects(0, nullptr, FALSE, retry_delay,
						      QS_POSTMESSAGE) != WAIT_TIMEOUT)
				continue;

			retry_delay = std::min(retry_delay * 2, max_retry_delay);
			timed_retry = true;
		}

		// An escaping exception would std::terminate all of OBS; one failed
		// update must not kill the worker for the rest of the session.
		try {
			if (timed_retry)
				WorkerUpdate();
			else
				shutdown = Tick(msg);
		} catch (const wil::ResultException &e) {
			error("failed to process event %u: %s", msg.message, e.what());
		} catch (const std::exception &e) {
			error("failed to process event %u: %s", msg.message, e.what());
		}
	}

	StopCapture();
}

void AudioCapture::Update(obs_data_t *settings)
{
	AudioCaptureConfig new_config = {
		.mode = (mode)obs_data_get_int(settings, SETTING_MODE),
		.exclude = obs_data_get_bool(settings, SETTING_EXCLUDE),
		.independent_children = obs_data_get_bool(settings, SETTING_INDEPENDENT_CHILDREN),
	};

	if (new_config.mode == MODE_SESSION) {
		new_config.executables = GetExecutables(settings);
		new_config.independent_executables = GetExecutables(settings, SETTING_INDEPENDENT_LIST);
	}

	if (mixer)
		mixer->SetLowLatency(obs_data_get_int(settings, SETTING_LATENCY) == 1);

	auto lock = config_section.lock();
	// The captured process is runtime state set by the hotkey, not a setting:
	// carry it across settings updates, or merely opening the properties
	// dialog silently stops an active hotkey capture. Only while the source
	// stays in hotkey mode, though: leaving it ends that capture, and coming
	// back must wait for a fresh Start press.
	if (config.mode == MODE_HOTKEY && new_config.mode == MODE_HOTKEY) {
		new_config.hotkey_pid = config.hotkey_pid;
		new_config.hotkey_process_created = config.hotkey_process_created;
	}
	config = std::move(new_config);
	lock.reset();

	PostThreadMessageA(worker_tid, CaptureEvents::Update, NULL, NULL);
}

static void audio_capture_update(void *data, obs_data_t *settings)
{
	auto *ctx = static_cast<AudioCapture *>(data);
	ctx->Update(settings);
}

bool AudioCapture::IsUwpWindow(HWND window)
{
	wchar_t name[256] = {L'\0'};

	if (!GetClassNameW(window, name, sizeof(name) / sizeof(wchar_t)))
		return false;

	return wcscmp(name, L"ApplicationFrameWindow") == 0;
}

HWND AudioCapture::GetUwpActualWindow(HWND parent_window)
{
	DWORD parent_pid;
	HWND child_window;

	GetWindowThreadProcessId(parent_window, &parent_pid);
	child_window = FindWindowEx(parent_window, NULL, NULL, NULL);

	while (child_window != NULL) {
		DWORD child_pid;
		GetWindowThreadProcessId(child_window, &child_pid);

		if (child_pid != parent_pid)
			return child_window;

		child_window = FindWindowEx(parent_window, child_window, NULL, NULL);
	}

	return NULL;
}

void AudioCapture::HotkeyStart()
{
	auto window = GetForegroundWindow();
	if (AudioCapture::IsUwpWindow(window))
		window = AudioCapture::GetUwpActualWindow(window);

	// OBS's own windows (main window, projectors, this dialog) are never a
	// target: capturing OBS's process tree picks up everything it monitors,
	// this source included, and feeds it back in. OBS's own application
	// audio capture rejects them the same way. The same goes for any process
	// OBS descends from - the desktop and taskbar (explorer.exe), a launcher
	// or terminal - since their tree contains OBS.
	DWORD window_pid = 0;
	if (window)
		GetWindowThreadProcessId(window, &window_pid);
	const DWORD self = GetCurrentProcessId();

	// Without the process list there is no telling whether the target's tree
	// contains OBS; leave things as they are and let the user press again.
	auto parents = GetProcessParents();
	if (window_pid != 0 && window_pid != self && !parents) {
		info("ignoring hotkey: could not read the process list");
		return;
	}

	const bool contains_obs =
		window_pid == self ||
		(window_pid != 0 &&
		 AnyAncestor(*parents, self, [&](DWORD ancestor) { return ancestor == window_pid; }));

	ULONGLONG created = 0;
	if (window_pid != 0 && !contains_obs)
		QueryProcess(window_pid, created);

	// Check the mode under the same lock that stores the target, so a
	// concurrent switch away from hotkey mode cannot be undone by us.
	auto lock = config_section.lock();
	if (config.mode != MODE_HOTKEY)
		return;

	if (window_pid == 0) {
		// No foreground window at this instant (focus is changing hands), or
		// a UWP frame whose application is suspended. Nothing to switch to:
		// leave a running capture alone instead of stopping it.
		lock.reset();
		info("ignoring hotkey: no foreground application to capture");
		return;
	}

	if (contains_obs) {
		lock.reset();
		info("ignoring hotkey: the foreground window's process tree contains OBS");
		return;
	}

	config.hotkey_pid = window_pid;
	config.hotkey_process_created = created;
	lock.reset();

	PostThreadMessageA(worker_tid, CaptureEvents::Update, NULL, NULL);
}

void AudioCapture::HotkeyStop()
{
	auto lock = config_section.lock();
	if (config.mode != MODE_HOTKEY)
		return;

	config.hotkey_pid = 0;
	config.hotkey_process_created = 0;
	lock.reset();

	PostThreadMessageA(worker_tid, CaptureEvents::Update, NULL, NULL);
}

static bool hotkey_start(void *data, obs_hotkey_pair_id id, obs_hotkey_t *hotkey, bool pressed)
{
	if (!pressed)
		return false;

	auto *ctx = static_cast<AudioCapture *>(data);
	ctx->HotkeyStart();

	return true;
}

static bool hotkey_stop(void *data, obs_hotkey_pair_id id, obs_hotkey_t *hotkey, bool pressed)
{
	if (!pressed)
		return false;

	auto *ctx = static_cast<AudioCapture *>(data);
	ctx->HotkeyStop();

	return true;
}

AudioCapture::AudioCapture(obs_data_t *settings, obs_source_t *source) : source{source}
{
	mixer.emplace(source, helper_manager.GetFormat());

	// The worker must exist before Update() posts to it; the old order posted
	// CaptureEvents::Update to an uninitialized thread id.
	worker_thread = std::thread(&AudioCapture::Run, this);
	worker_tid = GetThreadId(worker_thread.native_handle());
	worker_ready.wait();

	// From here on the worker is running. If anything below throws, it has to
	// be stopped before the exception leaves: destroying a std::thread that is
	// still joinable terminates the whole process, where OBS expects a failed
	// create to just return nothing.
	try {
		if (auto *monitor = SessionMonitor::Instance())
			monitor->RegisterEvent(worker_tid, CaptureEvents::SessionAdded,
					       CaptureEvents::SessionExpired);

		Update(settings);
	} catch (...) {
		if (auto *monitor = SessionMonitor::Instance())
			monitor->UnRegisterEvent(worker_tid);

		PostShutdownMessage(worker_tid, CaptureEvents::Shutdown);
		worker_thread.join();
		throw;
	}

	hotkey_pair = obs_hotkey_pair_register_source(source, HOTKEY_START, TEXT_HOTKEY_START,
						      HOTKEY_STOP, TEXT_HOTKEY_STOP, hotkey_start,
						      hotkey_stop, this, this);

	live_audio_captures.fetch_add(1);
}

static void *audio_capture_create(obs_data_t *settings, obs_source_t *source)
{
	try {
		return new AudioCapture(settings, source);
	} catch (const wil::ResultException &e) {
		error("failed to create context: %s", e.what());
	} catch (const std::exception &e) {
		error("failed to create context: %s", e.what());
	}

	return nullptr;
}

AudioCapture::~AudioCapture()
{
	obs_hotkey_pair_unregister(hotkey_pair);

	if (auto *monitor = SessionMonitor::Instance())
		monitor->UnRegisterEvent(worker_tid);

	if (worker_thread.joinable()) {
		worker_ready.wait();
		PostShutdownMessage(worker_tid, CaptureEvents::Shutdown);
		worker_thread.join();
	}

	// Last: until the worker has stopped, this source still uses the session
	// monitor, and obs_module_unload must not see it as gone.
	live_audio_captures.fetch_sub(1);
}

static void audio_capture_destroy(void *data)
{
	auto *ctx = static_cast<AudioCapture *>(data);
	delete ctx;
}

static bool mode_callback(obs_properties_t *ps, obs_property_t *p, obs_data_t *settings)
{
	auto mode = obs_data_get_int(settings, SETTING_MODE);

	p = obs_properties_get(ps, SETTING_EXECUTABLE_LIST);
	obs_property_set_visible(p, mode == MODE_SESSION);

	p = obs_properties_get(ps, SETTING_ACTIVE_SESSION_GROUP);
	obs_property_set_visible(p, mode == MODE_SESSION);

	p = obs_properties_get(ps, SETTING_EXCLUDE);
	obs_property_set_visible(p, mode == MODE_SESSION);

	p = obs_properties_get(ps, SETTING_INDEPENDENT_CHILDREN);
	obs_property_set_visible(p, mode == MODE_SESSION &&
					    !obs_data_get_bool(settings, SETTING_EXCLUDE));

	p = obs_properties_get(ps, SETTING_INDEPENDENT_LIST);
	obs_property_set_visible(p, mode == MODE_SESSION &&
					    !obs_data_get_bool(settings, SETTING_EXCLUDE));
	obs_property_set_enabled(p, !obs_data_get_bool(settings, SETTING_INDEPENDENT_CHILDREN));

	return true;
}

std::tuple<std::string, std::string>
AudioCapture::MakeSessionOptionStrings(std::set<DWORD> pids, const std::string &executable,
				       bool added = false)
{
	auto pids_string = std::string();

	if (pids.size() > 0) {
		auto it = std::begin(pids);
		pids_string.append(std::format("{}", *it));

		++it;
		for (auto end = std::end(pids); it != end; ++it)
			pids_string.append(std::format(", {}", *it));
	} else {
		pids_string.append("*");
	}

	if (!added)
		return {std::format("[{}] {}", pids_string, executable), executable};

	// Atomic: properties can be built off the UI thread too (obs-websocket
	// serves its requests from a thread pool).
	static std::atomic<int> id{0};
	return {std::format("[{}] {} (added)", pids_string, executable),
		std::format("{}", id.fetch_add(1))};
}

static bool executable_list_callback(void *data, obs_properties_t *ps, obs_property_t *p,
				     obs_data_t *settings)
{
	auto *ctx = static_cast<AudioCapture *>(data);
	if (!ctx)
		return true;

	auto *active_session_list = obs_properties_get(ps, SETTING_ACTIVE_SESSION_LIST);
	auto *active_session_add = obs_properties_get(ps, SETTING_ACTIVE_SESSION_ADD);

	obs_property_list_clear(active_session_list);
	ctx->FillActiveSessionList(active_session_list, active_session_add);
	ctx->UpdateStatus(ps);

	return true;
}

static bool session_refresh_callback(obs_properties_t *ps, obs_property_t *p, void *data)
{
	auto *ctx = static_cast<AudioCapture *>(data);
	if (!ctx)
		return true;

	auto *active_session_list = obs_properties_get(ps, SETTING_ACTIVE_SESSION_LIST);
	auto *active_session_add = obs_properties_get(ps, SETTING_ACTIVE_SESSION_ADD);

	obs_property_list_clear(active_session_list);
	ctx->FillActiveSessionList(active_session_list, active_session_add);
	ctx->UpdateStatus(ps);

	return true;
}

static bool session_add_callback(obs_properties_t *ps, obs_property_t *p, void *data)
{
	auto *ctx = static_cast<AudioCapture *>(data);
	if (!ctx)
		return false;

	auto *source = ctx->GetSource();
	auto *settings = obs_source_get_settings(source);

	// Add what the combo shows as selected. OBS stores the shown entry
	// whenever the combo is built, so the setting matches the widget; it is
	// only empty when nothing was offered. Its session may have ended since
	// the list was filled - add it anyway, it is still what the user picked
	// (falling back to another entry would capture an application they never
	// chose). Skip it only when the list already covers it.
	std::string executable = obs_data_get_string(settings, SETTING_ACTIVE_SESSION_LIST);
	if (executable.empty()) {
		auto addable = ctx->GetAddableExecutables(settings);
		executable = addable.empty() ? std::string() : addable.front();
	} else if (MatchesAnyExecutable(ctx->GetExecutables(settings), executable)) {
		executable.clear();
	}

	if (!executable.empty()) {
		auto *executable_list_array = obs_data_get_array(settings, SETTING_EXECUTABLE_LIST);

		if (obs_data_array_count(executable_list_array) == 0) {
			obs_data_array_release(executable_list_array);

			executable_list_array = obs_data_array_create();
			obs_data_set_array(settings, SETTING_EXECUTABLE_LIST, executable_list_array);
		}

		auto *executable_obj = obs_data_create();

		obs_data_set_bool(executable_obj, "hidden", false);
		obs_data_set_bool(executable_obj, "selected", false);
		obs_data_set_string(executable_obj, "value", executable.c_str());

		obs_data_array_push_back(executable_list_array, executable_obj);

		obs_data_release(executable_obj);
		obs_data_array_release(executable_list_array);

		// Mutating the settings object only feeds the UI; the live capture
		// reads a cached config that only the source's update callback
		// refreshes, so apply the change explicitly.
		obs_source_update(source, nullptr);
	}

	auto *active_session_list = obs_properties_get(ps, SETTING_ACTIVE_SESSION_LIST);
	auto *active_session_add = obs_properties_get(ps, SETTING_ACTIVE_SESSION_ADD);

	obs_property_list_clear(active_session_list);
	ctx->FillActiveSessionList(active_session_list, active_session_add);
	ctx->UpdateStatus(ps);

	obs_data_release(settings);

	return true;
}

std::set<std::string> AudioCapture::GetExecutables(obs_data_t *settings, const char *key)
{
	auto *executable_list_array = obs_data_get_array(settings, key);
	auto count = obs_data_array_count(executable_list_array);

	std::set<std::string> executables;

	for (std::size_t i = 0; i < count; ++i) {
		auto *item = obs_data_array_item(executable_list_array, i);
		auto *executable = obs_data_get_string(item, "value");

		executables.insert(std::string(executable));
		// obs_data_array_item hands out a reference.
		obs_data_release(item);
	}

	obs_data_array_release(executable_list_array);
	return executables;
}

// Executables the "Add" combo currently offers as enabled options, in the
// same order FillActiveSessionList lists them.
std::vector<std::string> AudioCapture::GetAddableExecutables(obs_data_t *settings)
{
	auto *monitor = SessionMonitor::Instance();
	auto sessions = monitor ? monitor->GetSessions()
				: std::unordered_map<SessionKey, std::string>{};
	auto patterns = GetExecutables(settings);

	std::set<std::string> unique;
	for (auto &[key, executable] : sessions) {
		// OBS's own sessions are never offered (see FillActiveSessionList).
		if (key.pid == GetCurrentProcessId())
			continue;

		if (!MatchesAnyExecutable(patterns, executable))
			unique.insert(executable);
	}

	std::vector<std::string> addable(unique.begin(), unique.end());
	std::sort(addable.begin(), addable.end(), [](const std::string &a, const std::string &b) {
		return astrcmpi(a.c_str(), b.c_str()) < 0;
	});

	return addable;
}

void AudioCapture::FillActiveSessionList(obs_property_t *session_list, obs_property_t *session_add)
{
	auto *settings = obs_source_get_settings(GetSource());

	auto *monitor = SessionMonitor::Instance();
	auto sessions = monitor ? monitor->GetSessions()
				: std::unordered_map<SessionKey, std::string>{};
	auto executables = GetExecutables(settings);

	// OBS's own sessions (audio monitoring) are left out: the capture never
	// targets OBS itself, so offering it would add an entry that does nothing.
	std::unordered_map<std::string, std::set<DWORD>> session_options;
	for (auto &[key, executable] : sessions) {
		if (key.pid != GetCurrentProcessId())
			session_options[executable].insert(key.pid);
	}

	std::vector<std::tuple<std::string, std::set<DWORD>>> enabled_session_options;
	std::vector<std::tuple<std::string, std::set<DWORD>>> disabled_session_options;

	for (auto &[executable, pids] : session_options) {
		if (MatchesAnyExecutable(executables, executable)) {
			disabled_session_options.push_back({executable, pids});
			continue;
		}

		enabled_session_options.push_back({executable, pids});
	}

	auto cmp = [](auto a, auto b) {
		return astrcmpi(std::get<0>(a).c_str(), std::get<0>(b).c_str()) < 0;
	};

	std::sort(enabled_session_options.begin(), enabled_session_options.end(), cmp);
	std::sort(disabled_session_options.begin(), disabled_session_options.end(), cmp);

	for (auto &[executable, pids] : enabled_session_options) {
		auto [name, val] = AudioCapture::MakeSessionOptionStrings(pids, executable);
		obs_property_list_add_string(session_list, name.c_str(), val.c_str());
	}

	for (auto &[executable, pids] : disabled_session_options) {
		auto [name, val] = AudioCapture::MakeSessionOptionStrings(pids, executable, true);
		auto idx = obs_property_list_add_string(session_list, name.c_str(), val.c_str());
		obs_property_list_item_disable(session_list, idx, true);
	}

	obs_property_set_enabled(session_add, enabled_session_options.size() != 0);
	obs_property_set_enabled(session_list, enabled_session_options.size() != 0);

	obs_data_release(settings);
}

void AudioCapture::UpdateStatus(obs_properties_t *ps)
{
	auto *status = obs_properties_get(ps, SETTING_STATUS);
	if (!status)
		return;

	auto *monitor = SessionMonitor::Instance();
	auto sessions = monitor ? monitor->GetSessions()
				: std::unordered_map<SessionKey, std::string>{};

	auto [captured, exclude] = GetCaptureState();
	if (captured.empty()) {
		std::string text = TEXT_STATUS_NONE;
		AppendCaptureErrors(text, captured, false, sessions);
		AppendUnmatchedPatterns(text, sessions);
		obs_property_set_description(status, text.c_str());
		return;
	}

	// Exclude mode with none of the listed applications running: the capture
	// leaves out OBS's own process tree as a stand-in (see WorkerUpdate).
	// Naming obs64.exe here would read as if the list had been replaced; show
	// what the user asked to leave out.
	const bool exclude_placeholder = exclude && captured.size() == 1 &&
					 *captured.begin() == GetCurrentProcessId();

	std::set<std::string> names;
	if (exclude_placeholder) {
		auto *settings = obs_source_get_settings(GetSource());
		names = GetExecutables(settings);
		obs_data_release(settings);

		if (names.empty())
			names.insert("-");
	} else {
		for (auto &[key, executable] : sessions) {
			if (captured.contains(key.pid))
				names.insert(executable);
		}
	}

	if (names.empty()) {
		// No audio session carries the captured pid. Typical in hotkey
		// mode: the captured root is a browser/game launcher main process
		// whose audio sessions belong to child processes (the tree is
		// still captured). Resolve the root's own image name so the
		// status shows an executable instead of a bare pid count.
		for (auto pid : captured) {
			wil::unique_process_handle process{
				OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, false, pid)};
			if (!process)
				continue;

			wchar_t path[MAX_PATH] = {L'\0'};
			if (!GetProcessImageFileNameW(process.get(), path, MAX_PATH))
				continue;

			char utf8[MAX_PATH * 4] = {'\0'};
			os_wcs_to_utf8(path, 0, utf8, sizeof(utf8));

			std::string name{utf8};
			auto slash = name.find_last_of('\\');
			if (slash != std::string::npos)
				name = name.substr(slash + 1);

			if (!name.empty())
				names.insert(name);
		}
	}

	std::string text = exclude ? TEXT_STATUS_EXCLUDING : TEXT_STATUS_CAPTURING;
	if (names.empty()) {
		// Protected process (OpenProcess denied): fall back to the count.
		text += std::format(" {} pid(s)", captured.size());
	} else {
		bool first = true;
		for (auto &name : names) {
			text += first ? " " : ", ";
			text += name;
			first = false;
		}
	}

	AppendCaptureErrors(text, captured, exclude, sessions);
	AppendUnmatchedPatterns(text, sessions);
	obs_property_set_description(status, text.c_str());
}

// A capture that keeps failing used to be visible only in the log, leaving
// "it does not capture" with nothing to go on. Surface the failing targets
// and their HRESULT - the code is what a bug report needs - and say so
// outright when this Windows build predates process loopback.
void AudioCapture::AppendCaptureErrors(std::string &text, const std::set<DWORD> &captured,
				       bool exclude,
				       const std::unordered_map<SessionKey, std::string> &sessions)
{
	if (!windows_supports_process_loopback) {
		text += std::format("\n{}", TEXT_STATUS_OLD_WINDOWS);
		return;
	}

	std::string failing;
	for (auto pid : captured) {
		HRESULT hr = helper_manager.GetHelperError(pid, exclude);
		if (SUCCEEDED(hr))
			continue;

		// In exclude mode the pid is the tree being left out, not what
		// is being captured: naming it would read as the wrong culprit.
		std::string name;
		if (!exclude) {
			for (auto &[key, executable] : sessions) {
				if (key.pid == pid) {
					name = executable;
					break;
				}
			}

			if (name.empty())
				name = std::format("pid {}", pid);
		}

		failing += failing.empty() ? "" : ", ";
		failing += name.empty() ? std::format("0x{:08X}", static_cast<unsigned long>(hr))
					: std::format("{} (0x{:08X})", name,
						      static_cast<unsigned long>(hr));
	}

	if (!failing.empty())
		text += std::format("\n{} {}", TEXT_STATUS_ERROR, failing);
}

// A typo'd executable name fails silently forever - the list accepts it and
// nothing ever captures. Surface list entries that match no running session so
// the user can tell a wrong name from an app that just is not playing yet.
void AudioCapture::AppendUnmatchedPatterns(std::string &text,
					   const std::unordered_map<SessionKey, std::string> &sessions)
{
	auto *settings = obs_source_get_settings(GetSource());

	if (obs_data_get_int(settings, SETTING_MODE) != MODE_SESSION) {
		obs_data_release(settings);
		return;
	}

	auto patterns = GetExecutables(settings);
	obs_data_release(settings);

	std::string unmatched;
	for (const auto &pattern : patterns) {
		auto folded_pattern = Utf8ToLowerWide(pattern.c_str());

		bool hit = false;
		for (auto &[key, executable] : sessions) {
			if (WildcardMatch(folded_pattern.c_str(),
					  Utf8ToLowerWide(executable.c_str()).c_str())) {
				hit = true;
				break;
			}
		}

		if (!hit) {
			unmatched += unmatched.empty() ? "" : ", ";
			unmatched += pattern;
		}
	}

	if (!unmatched.empty())
		text += std::format("\n{} {}", TEXT_STATUS_NO_MATCH, unmatched);
}

static obs_properties_t *audio_capture_properties(void *data)
{
	auto *ctx = static_cast<AudioCapture *>(data);

	obs_properties_t *ps = obs_properties_create();

	// Live status line ("Capturing: chrome.exe, spotify.exe")
	obs_properties_add_text(ps, SETTING_STATUS, TEXT_STATUS_NONE, OBS_TEXT_INFO);

	// Mode setting (specific session or hotkey)
	auto *mode = obs_properties_add_list(ps, SETTING_MODE, TEXT_MODE, OBS_COMBO_TYPE_LIST,
					     OBS_COMBO_FORMAT_INT);

	obs_property_list_add_int(mode, TEXT_MODE_SESSION, MODE_SESSION);
	obs_property_list_add_int(mode, TEXT_MODE_HOTKEY, MODE_HOTKEY);

	obs_property_set_modified_callback(mode, mode_callback);

	// Executable list setting
	auto *executable_list =
		obs_properties_add_editable_list(ps, SETTING_EXECUTABLE_LIST, TEXT_EXECUTABLE_LIST,
						 OBS_EDITABLE_LIST_TYPE_STRINGS, NULL, NULL);

	obs_property_set_modified_callback2(executable_list, executable_list_callback, ctx);

	// Exclude setting
	auto *exclude = obs_properties_add_bool(ps, SETTING_EXCLUDE, TEXT_EXCLUDE);
	obs_property_set_modified_callback(exclude, mode_callback);

	// Advanced include-only workaround; keep default tree deduplication.
	auto *independent = obs_properties_add_bool(ps, SETTING_INDEPENDENT_CHILDREN,
						   TEXT_INDEPENDENT_CHILDREN);
	obs_property_set_long_description(independent, TEXT_INDEPENDENT_CHILDREN_HINT);
	obs_property_set_modified_callback(independent, mode_callback);

	auto *independent_list = obs_properties_add_editable_list(
		ps, SETTING_INDEPENDENT_LIST, TEXT_INDEPENDENT_LIST, OBS_EDITABLE_LIST_TYPE_STRINGS, NULL, NULL);
	obs_property_set_long_description(independent_list, TEXT_INDEPENDENT_LIST_HINT);

	// Latency setting
	auto *latency = obs_properties_add_list(ps, SETTING_LATENCY, TEXT_LATENCY,
						OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);

	obs_property_list_add_int(latency, TEXT_LATENCY_NORMAL, 0);
	obs_property_list_add_int(latency, TEXT_LATENCY_LOW, 1);

	// Active session group
	obs_properties_t *active_session_group = obs_properties_create();

	// Active session list
	auto *active_session_list = obs_properties_add_list(
		active_session_group, SETTING_ACTIVE_SESSION_LIST, TEXT_ACTIVE_SESSION_LIST,
		OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);

	// Add session button
	//
	// obs_properties_add_button is deprecated as of OBS 33: it leaves the callback's
	// void* to libobs, which passes the source's data pointer. add_button2 makes that
	// explicit instead of relying on the implicit behaviour.
	auto *active_session_add =
		obs_properties_add_button2(active_session_group, SETTING_ACTIVE_SESSION_ADD,
					   TEXT_ACTIVE_SESSION_ADD, session_add_callback, ctx);

	// Refresh button: sessions that appear while the dialog is open used to
	// require closing and reopening it.
	obs_properties_add_button2(active_session_group, SETTING_ACTIVE_SESSION_REFRESH,
				   TEXT_ACTIVE_SESSION_REFRESH, session_refresh_callback, ctx);

	// libobs may call get_properties with no instance (data == NULL), e.g.
	// obs_get_source_properties() from scripts or frontends querying the
	// source *type*; only instance-backed parts may touch ctx.
	if (ctx)
		ctx->FillActiveSessionList(active_session_list, active_session_add);

	// Active session group
	obs_properties_add_group(ps, SETTING_ACTIVE_SESSION_GROUP, TEXT_ACTIVE_SESSION_GROUP,
				 OBS_GROUP_NORMAL, active_session_group);

	if (ctx)
		ctx->UpdateStatus(ps);

	return ps;
}

static void audio_capture_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, SETTING_MODE, MODE_SESSION);

	auto *executable_list = obs_data_array_create();
	obs_data_set_default_array(settings, SETTING_EXECUTABLE_LIST, executable_list);
	obs_data_array_release(executable_list);

	auto *independent_list = obs_data_array_create();
	obs_data_set_default_array(settings, SETTING_INDEPENDENT_LIST, independent_list);
	obs_data_array_release(independent_list);

	obs_data_set_default_bool(settings, SETTING_EXCLUDE, false);
	obs_data_set_default_bool(settings, SETTING_INDEPENDENT_CHILDREN, false);
	obs_data_set_default_int(settings, SETTING_LATENCY, 0);
}

static const char *audio_capture_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return TEXT_NAME;
}

struct obs_source_info audio_capture_info = {
	.id = "audio_capture",

	.type = OBS_SOURCE_TYPE_INPUT,
	// No OBS_SOURCE_DO_NOT_SELF_MONITOR: libobs acts on it only through a
	// "device_id" setting naming an output device, and from OBS 32.0.4 a
	// matching source is also taken as the capture of the monitoring device -
	// every monitored source is then silenced in the outputs while this one is
	// active, and libobs keeps a raw pointer to it that only OBS's own audio
	// sources clear on destruction. This source captures processes, not a
	// device, so none of that fits; monitoring an exclude-mode source is
	// documented as feeding back instead.
	.output_flags = OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE,

	.get_name = audio_capture_get_name,

	.create = audio_capture_create,
	.destroy = audio_capture_destroy,

	.get_defaults = audio_capture_defaults,
	.get_properties = audio_capture_properties,

	.update = audio_capture_update,

	.icon_type = OBS_ICON_TYPE_PROCESS_AUDIO_OUTPUT,
};
