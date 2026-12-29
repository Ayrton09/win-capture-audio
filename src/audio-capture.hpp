#pragma once

#include <cstdio>
#include <optional>
#include <tuple>
#include <set>
#include <utility>
#include <vector>

#include <windows.h>
#include <mmreg.h>
#include <wil/resource.h>

#include <obs.h>
#include <util/darray.h>

#include "common.hpp"
#include "audio-capture-helper.hpp"
#include "session-monitor.hpp"

/* clang-format off */

#define SETTING_MODE                   "mode"

#define SETTING_EXECUTABLE_LIST        "executable_list"

#define SETTING_ACTIVE_SESSION_GROUP   "active_session_group"
#define SETTING_ACTIVE_SESSION_LIST    "active_session_list"
#define SETTING_ACTIVE_SESSION_ADD     "active_session_add"
#define SETTING_ACTIVE_SESSION_REFRESH "active_session_refresh"

#define SETTING_EXCLUDE                "exclude"
#define SETTING_INDEPENDENT_CHILDREN   "independent_children"
#define SETTING_INDEPENDENT_LIST       "independent_executable_list"
#define SETTING_LATENCY                "latency"
#define SETTING_STATUS                 "status"

#define TEXT_NAME                      obs_module_text("Name")

#define TEXT_MODE                      obs_module_text("Mode")
#define TEXT_MODE_SESSION              obs_module_text("Mode.Session")
#define TEXT_MODE_HOTKEY               obs_module_text("Mode.Hotkey")

#define TEXT_EXECUTABLE_LIST           obs_module_text("ExecutableList")

#define TEXT_ACTIVE_SESSION_GROUP      obs_module_text("ActiveSession.Group")
#define TEXT_ACTIVE_SESSION_LIST       obs_module_text("ActiveSession.List")
#define TEXT_ACTIVE_SESSION_ADD        obs_module_text("ActiveSession.Add")
#define TEXT_ACTIVE_SESSION_REFRESH    obs_module_text("ActiveSession.Refresh")

#define TEXT_EXCLUDE                   obs_module_text("Exclude")
#define TEXT_INDEPENDENT_CHILDREN      obs_module_text("IndependentChildren")
#define TEXT_INDEPENDENT_CHILDREN_HINT obs_module_text("IndependentChildren.Hint")
#define TEXT_INDEPENDENT_LIST          obs_module_text("IndependentList")
#define TEXT_INDEPENDENT_LIST_HINT     obs_module_text("IndependentList.Hint")
#define TEXT_LATENCY                   obs_module_text("Latency")
#define TEXT_LATENCY_NORMAL            obs_module_text("Latency.Normal")
#define TEXT_LATENCY_LOW               obs_module_text("Latency.Low")
#define TEXT_STATUS_CAPTURING          obs_module_text("Status.Capturing")
#define TEXT_STATUS_EXCLUDING          obs_module_text("Status.Excluding")
#define TEXT_STATUS_NONE               obs_module_text("Status.None")
#define TEXT_STATUS_NO_MATCH           obs_module_text("Status.NoMatch")
#define TEXT_STATUS_ERROR              obs_module_text("Status.Error")
#define TEXT_STATUS_OLD_WINDOWS        obs_module_text("Status.OldWindows")

#define TEXT_HOTKEY_START              obs_module_text("Hotkey.Start")
#define TEXT_HOTKEY_STOP               obs_module_text("Hotkey.Stop")

#define HOTKEY_START                   "hotkey_start"
#define HOTKEY_STOP                    "hotkey_stop"

/* clang-format on */

namespace CaptureEvents {
enum CaptureEvents { Shutdown = WM_USER, Update, SessionAdded, SessionExpired };
}

enum mode { MODE_SESSION, MODE_HOTKEY };

struct AudioCaptureConfig {
	enum mode mode = MODE_SESSION;

	std::set<std::string> executables;

	// Hotkey mode's target, 0 when none. The process rather than the window
	// the hotkey was pressed on: the capture covers the process tree, and
	// should not end because that one window was closed. The creation time
	// (0 when it could not be read) tells the process from a later one that
	// was handed the same id.
	DWORD hotkey_pid = 0;
	ULONGLONG hotkey_process_created = 0;

	bool exclude = false;
	bool independent_children = false;
	std::set<std::string> independent_executables;
};

class AudioCapture {
private:
	std::thread worker_thread;
	DWORD worker_tid;
	wil::unique_event worker_ready{wil::EventOptions::ManualReset};

	wil::critical_section config_section;
	AudioCaptureConfig config;

	obs_hotkey_pair_id hotkey_pair;
	obs_source_t *source;

	std::optional<Mixer> mixer;

	// Owned by the worker thread; pids_section guards the writes so the UI
	// thread can snapshot it for the status line.
	wil::critical_section pids_section;
	std::set<DWORD> pids;

	// When true, `pids` holds the single process tree being excluded and the
	// helper captures everything else; otherwise `pids` are captured directly.
	bool capture_exclude = false;

	// Settings (exclude, independent children, executables) used for the
	// running session mode capture. Worker thread only.
	using CaptureDecision = std::tuple<bool, bool, std::set<std::string>, std::set<std::string>>;
	std::optional<CaptureDecision> decided_for;

	// Set when an update could not read the process list; the worker then
	// runs another one after a short wait. Worker thread only.
	bool retry_update = false;

	void StartCapture(const std::set<DWORD> &new_pids, bool exclude);
	void StopCapture();

	void WorkerUpdate();

	bool Tick(const MSG &msg);
	void Run();

public:
	obs_source_t *GetSource() { return source; }

	// pids minus every ancestor of an `exclude` pid, minus everything that
	// descends from an `excluded_trees` pid, reduced to the tops of the
	// process trees that remain, except selected force-independent PIDs
	// (or all remaining PIDs when the legacy independent_children flag is set).
	// Both exclusion filters still apply. Nothing when the process list
	// cannot be read.
	static std::optional<std::set<DWORD>>
	DeDuplicateCaptureList(const std::set<DWORD> &pids, const std::set<DWORD> &exclude = {},
			       const std::set<DWORD> &excluded_trees = {}, bool independent_children = false,
			       const std::set<DWORD> &independent_pids = {});

	void Update(obs_data_t *settings);

	std::tuple<std::string, std::string>
	MakeSessionOptionStrings(std::set<DWORD> pids, const std::string &executable, bool added);

	void FillActiveSessionList(obs_property_t *session_list, obs_property_t *session_add);
	void AppendUnmatchedPatterns(std::string &text,
				     const std::unordered_map<SessionKey, std::string> &sessions);
	void UpdateStatus(obs_properties_t *ps);
	std::pair<std::set<DWORD>, bool> GetCaptureState();
	void AppendCaptureErrors(std::string &text, const std::set<DWORD> &captured, bool exclude,
				 const std::unordered_map<SessionKey, std::string> &sessions);
	std::set<std::string> GetExecutables(obs_data_t *settings, const char *key = SETTING_EXECUTABLE_LIST);
	std::vector<std::string> GetAddableExecutables(obs_data_t *settings);

	bool IsUwpWindow(HWND window);
	HWND GetUwpActualWindow(HWND parent_window);

	void HotkeyStart();
	void HotkeyStop();

	AudioCapture(obs_data_t *settings, obs_source_t *source);
	~AudioCapture();
};
