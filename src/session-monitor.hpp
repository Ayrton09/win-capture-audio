#pragma once

#include <functional>
#include <windows.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>

#include <malloc.h>

#include <atomic>
#include <mutex>
#include <thread>
#include <string>
#include <memory>
#include <optional>
#include <unordered_map>
#include <set>
#include <vector>

#include <wil/com.h>
#include <wrl/implements.h>

#include "common.hpp"

using namespace Microsoft::WRL;

namespace SessionEvents {
enum SessionEvents {
	Shutdown = WM_USER,
	DeviceAdded,
	DeviceRemoved,
	SessionAdded,
	SessionExpired,
};
}

struct SessionKey {
	DWORD pid;
	std::wstring id;

	SessionKey(DWORD pid, const std::wstring &id) : pid{pid}, id{id} {}
	bool operator==(const SessionKey &) const = default;
};

namespace std {
template<> struct hash<SessionKey> {
	size_t operator()(const SessionKey &k) const
	{
		return hash<DWORD>()(k.pid) ^ hash<std::wstring>()(k.id);
	}
};
}

// How the notification callbacks hand their events to the monitor thread.
//
// Windows calls them on its own threads and they must not block, so an event
// is pushed onto a lock-free list and the monitor is woken; no callback ever
// waits for the monitor or for another callback. The monitor's message queue
// is not used for this: it holds a fixed number of messages and rejects the
// rest, and an event - an application that started playing, a device that
// went away - is reported only once. There is a single list, so the monitor
// sees every event in the order it was handed over.
class MonitorEvents {
private:
	struct Node {
		SLIST_ENTRY entry; // must stay first
		UINT message;
		WPARAM wparam;
	};

	// Newest first; pushed by the callbacks, emptied by the monitor thread.
	SLIST_HEADER incoming;
	wil::unique_event wake;

	std::atomic<bool> open{false};
	std::atomic<long> posting{0};
	std::atomic<long> pending{0};
	// Events refused, by reason; the monitor thread reports them.
	std::atomic<long> dropped_full{0};
	std::atomic<long> dropped_no_memory{0};

	// Monitor thread only: what it has taken off the list, oldest first. The
	// same nodes, relinked; taking an event allocates nothing.
	PSLIST_ENTRY ordered = nullptr;

	// Events handed over and not yet taken. Far beyond anything a running
	// monitor falls behind by; only a monitor that never comes back could
	// reach it.
	static constexpr long max_pending = 100000;

	static void Free(Node *node) { _aligned_free(node); }

public:
	MonitorEvents() { InitializeSListHead(&incoming); }

	~MonitorEvents()
	{
		while (auto entry = InterlockedPopEntrySList(&incoming))
			Free(reinterpret_cast<Node *>(entry));

		while (ordered) {
			auto node = reinterpret_cast<Node *>(ordered);
			ordered = ordered->Next;
			Free(node);
		}
	}

	MonitorEvents(const MonitorEvents &) = delete;
	MonitorEvents &operator=(const MonitorEvents &) = delete;

	// On the monitor thread, before anything can post.
	void Open()
	{
		wake.create(wil::EventOptions::None);
		open = true;
	}

	// Signaled whenever an event has been handed over.
	HANDLE WakeHandle() { return wake.get(); }

	// False when the event was not taken; the caller still owns whatever
	// wparam points at. Never waits.
	bool Post(UINT message, WPARAM wparam)
	{
		++posting;
		bool taken = false;

		if (open) {
			if (++pending > max_pending) {
				--pending;
				++dropped_full;
			} else if (auto node = static_cast<Node *>(_aligned_malloc(
					   sizeof(Node), MEMORY_ALLOCATION_ALIGNMENT))) {
				node->message = message;
				node->wparam = wparam;
				InterlockedPushEntrySList(&incoming, &node->entry);
				taken = true;
			} else {
				--pending;
				++dropped_no_memory;
			}

			// Also for a refused event, so that the monitor reports it now
			// rather than whenever the next event happens to arrive.
			SetEvent(wake.get());
		}

		--posting;
		return taken;
	}

	// The oldest event, if any. Monitor thread only.
	bool Take(MSG &msg) noexcept
	{
		if (long lost = dropped_full.exchange(0))
			error("%ld audio session event(s) were lost while the session monitor "
			      "was not responding",
			      lost);

		if (long lost = dropped_no_memory.exchange(0))
			error("%ld audio session event(s) were lost: out of memory", lost);

		if (!ordered) {
			// The list comes off newest first; turn it around in place.
			auto entry = InterlockedFlushSList(&incoming);
			while (entry) {
				auto next = entry->Next;
				entry->Next = ordered;
				ordered = entry;
				entry = next;
			}
		}

		if (!ordered)
			return false;

		auto node = reinterpret_cast<Node *>(ordered);
		ordered = ordered->Next;

		msg = {};
		msg.message = node->message;
		msg.wParam = node->wparam;
		Free(node);
		--pending;
		return true;
	}

	// No event is taken from here on: every Post that returns after this has
	// either left its event where Take still finds it, or refused it. Monitor
	// thread only.
	void Close()
	{
		open = false;
		while (posting != 0)
			YieldProcessor();
	}
};

class DeviceNotificationClient
	: public RuntimeClass<RuntimeClassFlags<ClassicCom>, FtmBase, IMMNotificationClient> {
private:
	MonitorEvents *events = nullptr;

public:
	void SetEvents(MonitorEvents *monitor_events) { events = monitor_events; }

	STDMETHOD(OnDefaultDeviceChanged)
	(EDataFlow flow, ERole role, LPCWSTR device_id) { return S_OK; }

	STDMETHOD(OnDeviceAdded)(LPCWSTR device_id)
	{
		auto id = new std::wstring(device_id);
		if (!events->Post(SessionEvents::DeviceAdded, reinterpret_cast<WPARAM>(id)))
			delete id;
		return S_OK;
	}

	STDMETHOD(OnDeviceRemoved)(LPCWSTR device_id)
	{
		auto id = new std::wstring(device_id);
		if (!events->Post(SessionEvents::DeviceRemoved, reinterpret_cast<WPARAM>(id)))
			delete id;
		return S_OK;
	}

	STDMETHOD(OnDeviceStateChanged)(LPCWSTR device_id, DWORD new_state)
	{
		auto id = new std::wstring(device_id);
		UINT code = new_state == DEVICE_STATE_ACTIVE ? SessionEvents::DeviceAdded
							     : SessionEvents::DeviceRemoved;

		if (!events->Post(code, reinterpret_cast<WPARAM>(id)))
			delete id;

		return S_OK;
	}

	STDMETHOD(OnPropertyValueChanged)
	(LPCWSTR device_id, const PROPERTYKEY key) { return S_OK; }
};

class SessionNotificationClient
	: public RuntimeClass<RuntimeClassFlags<ClassicCom>, FtmBase, IAudioSessionNotification> {

private:
	MonitorEvents *events;

public:
	SessionNotificationClient(MonitorEvents *events) : events{events} {};

	STDMETHOD(OnSessionCreated)(IAudioSessionControl *session)
	{
		session->AddRef();
		if (!events->Post(SessionEvents::SessionAdded, reinterpret_cast<WPARAM>(session)))
			session->Release();
		return S_OK;
	}
};

class SessionEventNotificationClient
	: public RuntimeClass<RuntimeClassFlags<ClassicCom>, FtmBase, IAudioSessionEvents> {
private:
	MonitorEvents *events;
	SessionKey session_key;

public:
	SessionEventNotificationClient(MonitorEvents *events, const SessionKey &session_key)
		: events{events}, session_key{session_key}
	{
	}

	STDMETHOD(OnChannelVolumeChanged)
	(DWORD channel_count, float *new_channel_volume_array, DWORD changed_channel,
	 LPCGUID event_context)
	{
		return S_OK;
	}

	STDMETHOD(OnDisplayNameChanged)
	(LPCWSTR new_display_name, LPCGUID event_context) { return S_OK; }

	STDMETHOD(OnGroupingParamChanged)
	(LPCGUID new_grouping_param, LPCGUID event_context) { return S_OK; }

	STDMETHOD(OnIconPathChanged)
	(LPCWSTR new_icon_path, LPCGUID event_context) { return S_OK; }

	STDMETHOD(OnSessionDisconnected)(AudioSessionDisconnectReason reason)
	{
		auto session_key_msg = new SessionKey(session_key);
		if (!events->Post(SessionEvents::SessionExpired, reinterpret_cast<WPARAM>(session_key_msg)))
			delete session_key_msg;
		return S_OK;
	}

	STDMETHOD(OnSimpleVolumeChanged)
	(float new_volume, BOOL new_mute, LPCGUID event_context) { return S_OK; }

	STDMETHOD(OnStateChanged)(AudioSessionState new_state)
	{
		if (new_state == AudioSessionStateExpired) {
			auto session_key_msg = new SessionKey(session_key);
			if (!events->Post(SessionEvents::SessionExpired, reinterpret_cast<WPARAM>(session_key_msg)))
				delete session_key_msg;
		}

		return S_OK;
	}
};

class DeviceWatcher {
private:
	std::wstring device_id;
	wil::com_ptr<IMMDevice> device;

	wil::com_ptr<IAudioSessionManager2> manager2;
	wil::com_ptr<IAudioSessionEnumerator> enumerator;

	SessionNotificationClient session_notification_client;

	// The sessions that already existed when the watcher was created.
	std::vector<wil::com_ptr<IAudioSessionControl>> initial_sessions;

public:
	DeviceWatcher(std::wstring device_id, wil::com_ptr<IMMDevice> device,
		      MonitorEvents *events);

	std::vector<wil::com_ptr<IAudioSessionControl>> TakeInitialSessions()
	{
		return std::move(initial_sessions);
	}

	// The notification client member is registered with WASAPI by address, so
	// this object must never be copied or moved.
	DeviceWatcher(const DeviceWatcher &) = delete;
	DeviceWatcher &operator=(const DeviceWatcher &) = delete;

	~DeviceWatcher();
};

class SessionWatcher {
private:
	wil::com_ptr<IAudioSessionControl> session_control;
	std::optional<SessionEventNotificationClient> notification_client;

	DWORD pid;
	std::wstring session_id;
	std::string executable;

	std::string ResolveExecutable();

public:
	SessionWatcher(MonitorEvents *events,
		       const wil::com_ptr<IAudioSessionControl> &session_control);

	// Registered with WASAPI by address; must never be copied or moved.
	SessionWatcher(const SessionWatcher &) = delete;
	SessionWatcher &operator=(const SessionWatcher &) = delete;

	~SessionWatcher();

	wil::com_ptr<IAudioSessionControl> GetSessionControl() { return session_control; }

	wil::com_ptr<IAudioSessionControl2> GetSessionControl2()
	{
		return session_control.query<IAudioSessionControl2>();
	}

	DWORD GetPid() { return pid; }
	std::string GetExecutable() { return executable; }
};

class SessionMonitor {
private:
	wil::critical_section callbacks_lock;
	std::unordered_map<DWORD, std::tuple<UINT, UINT>> callbacks; // client - {added, expired}

	wil::critical_section sessions_lock;
	std::unordered_map<SessionKey, std::string> sessions_list;

	std::thread worker_thread;
	DWORD worker_tid = 0;
	wil::unique_event worker_ready{wil::EventOptions::ManualReset};

	// True once the sessions that existed at startup are all listed, and for
	// as long as the monitor keeps running. Stays false if it never started.
	std::atomic<bool> ready{false};

	// Declared before everything that posts to it.
	MonitorEvents events;

	DeviceNotificationClient device_notification_client;
	wil::com_ptr<IMMDeviceEnumerator> enumerator;

	std::unordered_map<std::wstring, DeviceWatcher> device_watchers;
	std::unordered_map<SessionKey, SessionWatcher> session_watchers;

	void Init();
	void UnInit();
	void DrainQueue();
	void Teardown();
	void MarkReady();

	void AddDevice(MSG msg);
	void AddDevice(std::wstring id, wil::com_ptr<IMMDevice> device);

	void RemoveDevice(MSG msg);
	void RemoveDevice(std::wstring id);

	void AddSession(MSG msg);
	void AddSession(const wil::com_ptr<IAudioSessionControl> &session_control);
	void RemoveSession(MSG msg);

	void Run();
	void SafeRun();

	SessionMonitor();

public:
	static void Create();
	static void Destroy();
	static SessionMonitor *Instance();

	~SessionMonitor();

	void RegisterEvent(DWORD client_tid, UINT session_added, UINT session_expired);
	void UnRegisterEvent(DWORD client_tid);

	std::unordered_map<SessionKey, std::string> GetSessions();

	// An empty session list only means "nothing is playing" while the monitor
	// is ready. Before the sessions that existed at startup are listed, or
	// once the monitor has stopped, it means "unknown", and exclude mode must
	// not read that as "nothing to leave out".
	bool IsReady() const { return ready.load(); }

	// The session list, or nothing while the monitor is not ready. One call
	// under one lock: checking IsReady() and then reading the list could see
	// the monitor stop in between and take the emptied list for a real one.
	std::optional<std::unordered_map<SessionKey, std::string>> GetReadySessions();
};
