#include <windows.h>
#include <processthreadsapi.h>
#include <psapi.h>

#include <wil/result_macros.h>
#include <winuser.h>

#include "session-monitor.hpp"

static SessionMonitor *instance = nullptr;

void SessionMonitor::Create()
{
	instance = new SessionMonitor();
}

void SessionMonitor::Destroy()
{
	delete instance;
	instance = nullptr;
}

SessionMonitor *SessionMonitor::Instance()
{
	return instance;
}

DeviceWatcher::DeviceWatcher(std::wstring device_id, wil::com_ptr<IMMDevice> device,
			     MonitorEvents *events)
	: device_id{device_id},
	  device{device},
	  session_notification_client{events}
{
	THROW_IF_FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, NULL,
					 manager2.put_void()));

	THROW_IF_FAILED(manager2->RegisterSessionNotification(&session_notification_client));

	// From here on a throw must undo the registration above, or WASAPI keeps
	// calling into a callback whose owner was never fully constructed (the
	// destructor does not run when the constructor throws).
	try {
		THROW_IF_FAILED(manager2->GetSessionEnumerator(enumerator.put()));

		int num_sessions = 0;
		THROW_IF_FAILED(enumerator->GetCount(&num_sessions));

		for (int i = 0; i < num_sessions; ++i) {
			wil::com_ptr<IAudioSessionControl> session;
			THROW_IF_FAILED(enumerator->GetSession(i, session.put()));

			AudioSessionState state;
			THROW_IF_FAILED(session->GetState(&state));

			// Handed to the monitor directly once the watcher exists (this
			// runs on the monitor's own thread). They used to be posted to
			// its message queue, where a full queue lost them for good.
			if (state != AudioSessionStateExpired)
				initial_sessions.push_back(std::move(session));
		}
	} catch (...) {
		manager2->UnregisterSessionNotification(&session_notification_client);
		throw;
	}
}

DeviceWatcher::~DeviceWatcher()
{
	manager2->UnregisterSessionNotification(&session_notification_client);
}

static std::string WideToUtf8(const wchar_t *wide)
{
	if (!wide || !*wide)
		return {};

	auto num_chars = WideCharToMultiByte(CP_UTF8, 0, wide, -1, NULL, 0, NULL, NULL);
	if (num_chars <= 0)
		return {};

	std::string out(static_cast<std::size_t>(num_chars) - 1, '\0');
	WideCharToMultiByte(CP_UTF8, 0, wide, -1, out.data(), num_chars, NULL, NULL);
	return out;
}

// WASAPI session identifiers look like
//   {device-guid}|\Device\HarddiskVolume3\...\app.exe%b{instance-guid}
// so the executable name can be recovered from the identifier alone. That works
// even for elevated/protected processes (anti-cheat games) that OpenProcess
// cannot touch, which previously all showed up as "unknown".
static std::string ExecutableFromSessionId(const std::wstring &session_id)
{
	auto head = session_id.substr(0, session_id.rfind(L"%b"));

	auto slash = head.find_last_of(L"\\/");
	if (slash == std::wstring::npos || slash + 1 >= head.size())
		return {};

	return WideToUtf8(head.substr(slash + 1).c_str());
}

std::string SessionWatcher::ResolveExecutable()
{
	// Preferred: the real image name of the process.
	wil::unique_process_handle session_process{
		OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, false, pid)};

	if (session_process) {
		wchar_t name_buf[MAX_PATH] = {L'\0'};
		if (GetProcessImageFileNameW(session_process.get(), name_buf, MAX_PATH)) {
			auto path = WideToUtf8(name_buf);
			auto name = path.substr(path.find_last_of('\\') + 1);
			if (!name.empty())
				return name;
		}
	}

	// Fallback 1: parse it out of the session identifier.
	auto name = ExecutableFromSessionId(session_id);
	if (!name.empty())
		return name;

	// Fallback 2: whatever display name the application registered.
	wil::unique_cotaskmem_string display;
	if (SUCCEEDED(session_control->GetDisplayName(display.put()))) {
		auto display_name = WideToUtf8(display.get());
		if (!display_name.empty())
			return display_name;
	}

	warn("could not resolve an executable name for pid %lu", pid);
	return std::string("unknown");
}

SessionWatcher::SessionWatcher(MonitorEvents *events,
			       const wil::com_ptr<IAudioSessionControl> &session_control)
	: session_control{session_control}
{
	wil::unique_cotaskmem_string session_id_raw;
	THROW_IF_FAILED(GetSessionControl2()->GetSessionIdentifier(session_id_raw.put()));

	session_id = session_id_raw.get();

	THROW_IF_FAILED(GetSessionControl2()->GetProcessId(&pid));

	notification_client.emplace(events, SessionKey(pid, session_id));

	THROW_IF_FAILED(
		session_control->RegisterAudioSessionNotification(&notification_client.value()));

	executable = ResolveExecutable();
	debug("registered new session: [%d] %s", pid, executable.c_str());
}

SessionWatcher::~SessionWatcher()
{
	session_control->UnregisterAudioSessionNotification(&notification_client.value());
	debug("session expired: [%d] %s", pid, executable.c_str());
}

void SessionMonitor::Init()
{
	enumerator = wil::CoCreateInstance<MMDeviceEnumerator, IMMDeviceEnumerator>();
	THROW_IF_FAILED(
		enumerator->RegisterEndpointNotificationCallback(&device_notification_client));

	wil::com_ptr<IMMDeviceCollection> collection;
	THROW_IF_FAILED(
		enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, collection.put()));

	UINT num_devices = 0;
	THROW_IF_FAILED(collection->GetCount(&num_devices));

	for (UINT i = 0; i < num_devices; ++i) {
		// Same rule as AddDevice: one endpoint that cannot be read must not
		// abort the enumeration and leave every other device unmonitored.
		try {
			wil::com_ptr<IMMDevice> device;
			THROW_IF_FAILED(collection->Item(i, device.put()));

			wil::unique_cotaskmem_string device_id;
			THROW_IF_FAILED(device->GetId(device_id.put()));

			AddDevice(std::wstring(device_id.get()), device);
		} catch (const wil::ResultException &e) {
			error("skipping device %u: %s", i, e.what());
		}
	}
}

void SessionMonitor::UnInit()
{
	// Non-throwing on purpose: this runs on failure paths and at shutdown, where
	// the enumerator may not exist or the callback may never have registered.
	if (enumerator)
		enumerator->UnregisterEndpointNotificationCallback(&device_notification_client);
}

void SessionMonitor::DrainQueue()
{
	// Events not handled when the worker exits own heap payloads (see the
	// notification clients): release them instead of leaking at shutdown.
	events.Close();

	MSG msg;
	while (PeekMessageA(&msg, reinterpret_cast<HWND>(-1), 0, 0, PM_REMOVE)) {
	}

	while (events.Take(msg)) {
		switch (msg.message) {
		case SessionEvents::DeviceAdded:
		case SessionEvents::DeviceRemoved:
			delete reinterpret_cast<std::wstring *>(msg.wParam);
			break;

		case SessionEvents::SessionAdded:
			reinterpret_cast<IAudioSessionControl *>(msg.wParam)->Release();
			break;

		case SessionEvents::SessionExpired:
			delete reinterpret_cast<SessionKey *>(msg.wParam);
			break;
		}
	}
}

// Runs on the worker, before it leaves its COM scope: everything holding a COM
// interface is released on the thread that created it, and no callback is
// left registered that could post to a queue nobody reads any more.
void SessionMonitor::Teardown()
{
	{
		auto lock = sessions_lock.lock();
		ready = false;
		sessions_list.clear();
	}

	UnInit();
	session_watchers.clear();
	device_watchers.clear();
	DrainQueue();
	enumerator.reset();

	// Sources still registered (none when the plugin is unloading) would
	// otherwise keep a capture decided from a list nobody updates any more.
	auto lock = callbacks_lock.lock();
	for (auto [client_tid, msgs] : callbacks)
		PostThreadMessageA(client_tid, std::get<1>(msgs), 0, 0);
}

void SessionMonitor::MarkReady()
{
	{
		auto lock = sessions_lock.lock();
		ready = true;
	}

	// Sources that updated before this point skipped their capture; have
	// them look again now that the list can be trusted.
	auto lock = callbacks_lock.lock();
	for (auto [client_tid, msgs] : callbacks)
		PostThreadMessageA(client_tid, std::get<0>(msgs), 0, 0);
}

void SessionMonitor::AddDevice(MSG msg)
{
	std::unique_ptr<std::wstring> id(reinterpret_cast<std::wstring *>(msg.wParam));

	wil::com_ptr<IMMDevice> device;
	THROW_IF_FAILED(enumerator->GetDevice(id->c_str(), device.put()));

	wil::com_ptr<IMMEndpoint> endpoint = device.query<IMMEndpoint>();
	EDataFlow data_flow;
	THROW_IF_FAILED(endpoint->GetDataFlow(&data_flow));

	if (data_flow != eRender)
		return;

	// OnDeviceAdded fires for every endpoint the audio service knows about,
	// including unplugged ones (all of them at once when the service
	// restarts). Those cannot be activated; skip them quietly instead of
	// logging an error per absent device. A later OnDeviceStateChanged to
	// ACTIVE brings them back through this same path.
	DWORD state = 0;
	THROW_IF_FAILED(device->GetState(&state));
	if (state != DEVICE_STATE_ACTIVE)
		return;

	AddDevice(*id, device);
}

void SessionMonitor::AddDevice(std::wstring id, wil::com_ptr<IMMDevice> device)
{
	// One broken endpoint (half-removed device, misbehaving virtual cable)
	// must not take down session monitoring for every other device - this
	// runs both from startup enumeration and from hotplug events.
	try {
		auto [it, inserted] = device_watchers.try_emplace(id, id, device, &events);
		if (!inserted)
			return;

		debug("registered new device: %ls", id.c_str());

		for (auto &session : it->second.TakeInitialSessions())
			AddSession(session);
	} catch (const wil::ResultException &e) {
		error("skipping device %ls: %s", id.c_str(), e.what());
	}
}

void SessionMonitor::RemoveDevice(MSG msg)
{
	std::unique_ptr<std::wstring> id(reinterpret_cast<std::wstring *>(msg.wParam));
	RemoveDevice(*id);
}

void SessionMonitor::RemoveDevice(std::wstring id)
{
	if (!device_watchers.contains(id))
		return;

	device_watchers.erase(id);
	debug("removed device: %ls", id.c_str());
}

void SessionMonitor::AddSession(MSG msg)
{
	// The message owns one reference; take it over.
	wil::com_ptr<IAudioSessionControl> session_control;
	session_control.attach(reinterpret_cast<IAudioSessionControl *>(msg.wParam));

	AddSession(session_control);
}

void SessionMonitor::AddSession(const wil::com_ptr<IAudioSessionControl> &session_control)
{
	std::wstring session_id;
	DWORD pid;

	std::string executable;

	try {
		auto session_control2 = session_control.query<IAudioSessionControl2>();
		if (session_control2->IsSystemSoundsSession() == S_OK)
			return;

		wil::unique_cotaskmem_string session_id_raw;
		THROW_IF_FAILED(session_control2->GetSessionIdentifier(session_id_raw.put()));

		session_id = std::wstring(session_id_raw.get());
		THROW_IF_FAILED(session_control2->GetProcessId(&pid));

		if (session_watchers.contains({pid, session_id}))
			return;

		auto [it, inserted] = session_watchers.try_emplace({pid, session_id}, &events,
								   session_control);

		if (!inserted)
			return;

		// A session can expire while its SessionAdded message is still
		// queued; its expiry callback then never fires and it would stay
		// listed for good. Checking after the watcher registered closes the
		// gap: a later expiry is reported through the callback.
		AudioSessionState state;
		if (SUCCEEDED(session_control->GetState(&state)) &&
		    state == AudioSessionStateExpired) {
			session_watchers.erase(it);
			return;
		}

		executable = it->second.GetExecutable();
	} catch (wil::ResultException e) {
		error("unable to add session: %s", e.what());
		return;
	}

	{
		auto lock = sessions_lock.lock();
		sessions_list.emplace(SessionKey(pid, session_id), executable);
	}

	{
		auto lock = callbacks_lock.lock();
		for (auto [client_tid, msgs] : callbacks)
			PostThreadMessageA(client_tid, std::get<0>(msgs), 0, 0);
	}
}

void SessionMonitor::RemoveSession(MSG msg)
{
	std::unique_ptr<SessionKey> session_key(reinterpret_cast<SessionKey *>(msg.wParam));

	if (!session_watchers.contains(*session_key))
		return;

	auto num_removed = session_watchers.erase(*session_key);

	if (num_removed == 0)
		return;

	{
		auto lock = sessions_lock.lock();
		auto itr = sessions_list.find(*session_key);
		if (itr != sessions_list.end())
			sessions_list.erase(itr);
	}

	{
		auto lock = callbacks_lock.lock();
		for (auto [client_tid, msgs] : callbacks)
			PostThreadMessageA(client_tid, std::get<1>(msgs), 0, 0);
	}
}

void SessionMonitor::Run()
{
	// All COM work happens on this thread.
	auto couninit = wil::CoInitializeEx();
	auto teardown = wil::scope_exit([&] { Teardown(); });

	// Written here rather than in the constructor so it is guaranteed visible
	// before any COM callback can post to us.
	worker_tid = GetCurrentThreadId();
	device_notification_client.SetEvents(&events);

	// Force message queue creation
	MSG msg;
	PeekMessageA(&msg, NULL, WM_USER, WM_USER, PM_NOREMOVE);

	events.Open();

	worker_ready.SetEvent();

	try {
		Init();
	} catch (const wil::ResultException &e) {
		// Without a device enumerator there is nothing to monitor; leave no
		// half-registered COM callbacks behind.
		error("session monitor init failed: %s", e.what());
		return;
	}

	// Init has listed every session that already existed.
	MarkReady();

	bool shutdown = false;
	while (!shutdown) {
		// Thread messages only carry the request to stop; the events come
		// through their own list. Both are looked at before waiting, so
		// whatever arrives in between is still signaled when the wait starts.
		if (PeekMessage(&msg, reinterpret_cast<HWND>(-1), 0, 0, PM_REMOVE)) {
			if (msg.message == WM_QUIT) {
				debug("shutting down");
				break;
			}
		} else if (!events.Take(msg)) {
			HANDLE wake = events.WakeHandle();
			if (MsgWaitForMultipleObjects(1, &wake, FALSE, INFINITE, QS_ALLINPUT) ==
			    WAIT_FAILED) {
				error("session monitor wait failed (%lu)", GetLastError());
				break;
			}

			continue;
		}

		// One flaky device or session must not kill the monitor for the
		// rest of the OBS session.
		try {
			switch (msg.message) {
			case SessionEvents::Shutdown:
				debug("shutting down");
				shutdown = true;
				break;

			case SessionEvents::DeviceAdded:
				AddDevice(msg);
				break;

			case SessionEvents::DeviceRemoved:
				RemoveDevice(msg);
				break;

			case SessionEvents::SessionAdded:
				AddSession(msg);
				break;

			case SessionEvents::SessionExpired:
				RemoveSession(msg);
				break;
			}
		} catch (const wil::ResultException &e) {
			error("failed to process event %u: %s", msg.message, e.what());
		} catch (const std::exception &e) {
			error("failed to process event %u: %s", msg.message, e.what());
		}
	}
}

void SessionMonitor::SafeRun()
{
	// The constructor waits for this event. Run sets it once the thread id is
	// published; set it on every way out as well, or a failure before that
	// point (COM refusing to initialize) leaves the constructor, and with it
	// OBS's module loading, waiting forever.
	auto signal_ready = worker_ready.SetEvent_scope_exit();

	try {
		Run();
	} catch (const wil::ResultException &e) {
		error("session monitor stopped: %s", e.what());
	} catch (const std::exception &e) {
		error("session monitor stopped: %s", e.what());
	}
}

SessionMonitor::SessionMonitor()
{
	worker_thread = std::thread(&SessionMonitor::SafeRun, this);

	// Run() publishes worker_tid; wait for it so Instance() users can safely
	// register callbacks the moment Create() returns.
	worker_ready.wait();
}

SessionMonitor::~SessionMonitor()
{
	worker_ready.wait();
	if (worker_tid != 0)
		PostShutdownMessage(worker_tid, SessionEvents::Shutdown);
	worker_thread.join();
}

void SessionMonitor::RegisterEvent(DWORD client_tid, UINT session_added, UINT session_expired)
{
	auto lock = callbacks_lock.lock();
	callbacks[client_tid] = {session_added, session_expired};
}

void SessionMonitor::UnRegisterEvent(DWORD client_tid)
{
	auto lock = callbacks_lock.lock();
	auto itr = callbacks.find(client_tid);
	if (itr != callbacks.end())
		callbacks.erase(itr);
}

std::unordered_map<SessionKey, std::string> SessionMonitor::GetSessions()
{
	auto lock = sessions_lock.lock();
	return sessions_list;
}

std::optional<std::unordered_map<SessionKey, std::string>> SessionMonitor::GetReadySessions()
{
	auto lock = sessions_lock.lock();
	if (!ready)
		return std::nullopt;

	return sessions_list;
}
