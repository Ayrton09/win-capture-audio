# Changelog

## 2.4.1 — 2026-12-29

### Fixed

- **Exclude mode captured an excluded application if another excluded one had
  started it through a third program.** Windows leaves out an application and
  the programs it starts directly, not the ones those start in turn, but the
  plugin took that for the whole process tree. The source now captures the
  other applications one by one in that case, as it already did for unrelated
  excluded applications.
- **A listed application was silent if another listed one had started it
  through a third program**, for the same reason: it was taken as covered by
  the first one's capture. An add-on started by a flight simulator through its
  own boot program, for example. It now gets a capture of its own, and nothing
  is captured twice.
- The status line showed the previous state after adding or removing an
  application, until the list was refreshed or the dialog reopened. It now
  waits for the change to be applied, for a quarter of a second at most.
- If Windows reported a packet and then had none to give, the capture used
  memory that was never filled in, which could pass noise on to the mixer or
  crash OBS.
- **Uninstalling with OBS open left the plugin half installed.** Everything was
  removed except the DLL OBS had loaded, so OBS went on loading it, without its
  texts and with no entry left in Windows to uninstall it. The uninstaller now
  asks to close OBS first, and removes nothing until it is closed.

### Docs

- The README says what Windows captures along with an application: the programs
  it starts directly.

## 2.4.0 — 2026-12-12

### Fixed

- **Exclude mode could capture everything if session monitoring was not
  available.** An empty session list was always read as "none of the excluded
  applications is running", also when the monitor had failed to start, was
  still listing the sessions that already existed, or had stopped. The source
  then captured the whole system, excluded applications included. It now
  captures nothing until the list can be trusted. A source that captures
  listed applications keeps what it was capturing, unless its settings have
  changed since.
- The sessions that already exist when the plugin loads, or when a device is
  connected, are listed directly instead of through the monitor's message
  queue, where a full queue could lose them.
- If Windows could not list the running processes, or the list ended early,
  the plugin went on as if processes had no parent: programs started by an
  excluded application came back into an exclude-mode capture, an application
  and the programs it had started were captured twice, and the check that
  keeps OBS itself out was skipped. An exclude-mode source now stops until the
  list can be read, and the hotkey ignores the press. A source that captures
  listed applications keeps what it was capturing, unless its settings have
  changed since. The source tries again on its own, after 2 seconds at first
  and then less often.
- A notification from Windows (an application that started playing, a session
  that ended, a device that came or went) was dropped if the monitor's message
  queue was full at that moment, and nothing reported it again: an excluded
  application that started then could stay in an exclude-mode capture.
  Notifications no longer go through that queue: each one is kept and
  handled, in order, as soon as the monitor gets to it.
- **Exclude mode with several excluded applications captured the programs
  they had started.** With one excluded application running, Windows leaves
  out its whole process tree. With two or more, the source captures the other
  applications one by one, and a program started by an excluded application
  under a different executable name was captured. It is now left out in both
  cases.
- OBS could wait forever while loading the plugin, or be terminated when a
  capture started, if COM failed to initialize on one of the plugin's threads.
  Both are now logged as errors.
- A worker thread whose message queue was full when it was told to stop never
  received the request, and OBS would hang waiting for it.
- Session and device watchers are released on the monitor's own thread when
  it stops, instead of later on the thread that unloads the plugin.
- Audio discarded because the mixer was not keeping up is now reported in the
  log.

### Build

- The SDK bootstrap script verified the headers' SHA-256 only when it had to
  rebuild the SDK, so a cached SDK was accepted for any hash. The hash is now
  part of what makes a cached SDK current, and a run that fails half way no
  longer leaves a cache that looks complete.

## 2.3.9 — 2026-12-03

### Fixed

- **Application mode could capture OBS itself.** A wildcard that matched
  `obs64.exe`, or a listed program that OBS had been started from (a launcher,
  for instance), captured OBS's process tree and with it everything OBS was
  monitoring - doubled audio, or feedback if the source itself was monitored.
  OBS and the processes it descends from are now left out in every mode, as
  the hotkey already did, and OBS is no longer offered in the *Session*
  dropdown.
- **Hotkey mode stopped capturing when the window was closed.** The capture
  was tied to the window the hotkey was pressed on, so closing it (or the
  application recreating it) ended the capture at the next unrelated audio
  event, although the application was still running. It now follows the
  process and ends when you press the other hotkey or the application exits.
  Pressing the capture hotkey at an instant with no foreground window no
  longer stops a running capture either.
- A packet with a timestamp ahead of the clock could mute the source until
  the clock caught up with it, logging a "late packet" warning for every
  packet in the meantime. Such packets are now dropped.
- Exclude mode with none of the listed applications running showed
  "Capturing everything except: obs64.exe" in the status line. It shows the
  listed applications.
- The "data discontinuity" and "timestamp error" warnings are logged once per
  stream instead of once per packet.
- A failure while a source was being created could terminate OBS instead of
  just failing to create the source.
- The mixer's input queue is bounded, so it cannot grow without limit if its
  worker stops draining it.
- A burst of audio-session events (an application starting up) is handled
  with one update instead of one per event, and capture threads no longer
  wait while the mixer sums its input.
- Installer: on upgrade it removes exactly the uninstaller files that 2.3.0 -
  2.3.3 left next to the plugin, instead of anything matching `unins*`.
- Translations: the executable list was labelled "to capture" in Spanish,
  which is wrong in exclude mode; grammar and punctuation fixes in French,
  Russian, Ukrainian, Turkish and Chinese. The installer's Spanish message
  uses the same form of address as the rest of the installer.

### Docs

- README: the plugin's hotkeys are listed under the source's name, and the
  *Show*/*Hide* entries belong to the scene; the zip's paths for a portable
  OBS 29.1-32 include the top-level folder; control names match the dialog.

### Build

- The released DLL is linked without incremental linking and with unused and
  duplicate code removed; it is about a third of its previous size.
- The linker warning about mixed C runtime libraries is no longer suppressed,
  and the version resource declares its code page.
- CI: the runner image is named instead of following `windows-latest`; the
  check that refuses to touch a published release now also stops when the
  check itself fails; Dependabot waits a week before proposing a new action
  release.

## 2.3.8 — 2026-11-20

### Fixed

- **OBS 32.0.4+ could silence every monitored source in the stream and
  recording, and crash later (regression in 2.3.7).** 2.3.7 gave the source a
  `device_id` so that OBS would not monitor it onto its own capture. From OBS
  32.0.4, libobs also takes any such source as the capture of the monitoring
  device: after the monitoring device was changed (or a profile with another
  one was loaded), every source set to "Monitor and Output" was removed from
  the stream and recording while this source was active, and libobs kept a
  pointer to the source that went stale once it was deleted. It also muted
  monitoring of this source in include and hotkey mode, where there was
  nothing to protect. The setting and the flag are gone; restart OBS once
  after updating if you changed the monitoring device during a 2.3.7 session.
  As before 2.3.7, don't monitor an exclude-mode source (see the README).
- **Hotkey mode no longer captures OBS through its parent process.** Pressing
  the capture hotkey with the desktop or taskbar focused captured
  `explorer.exe`'s process tree, which contains OBS, and with it OBS's own
  output. Processes OBS descends from are now ignored like OBS's own windows.
- A source destroyed while OBS was shutting down could still let the plugin
  delete the session monitor under it.
- Capture and mixer threads now leave the multimedia scheduler explicitly
  when they end.

### Docs

- Troubleshooting: the crackling advice pointed at a setting that does not
  exist there and in the wrong direction.
- Zip installs over a 2.2.x copy inside the OBS folder: the old DLL must be
  deleted on OBS 28-32.
- Portable OBS: only 29.1 and newer ignore `%ProgramData%`; 28.0-29.0 read
  both places.
- Exclude mode: documented the several-excluded-applications fallback and
  that monitoring an exclude-mode source feeds back.
- Building: CMake 3.24+ and elevation for `cmake --install` are mentioned;
  a plugin disabled in OBS 32's Plugin Manager is covered in troubleshooting.

### Build

- CI actions moved to their Node 24 releases (checkout v7, upload-artifact v7,
  download-artifact v8, action-gh-release v3), still pinned to exact commits.
  The previous Node 20 releases only ran because GitHub was forcing them onto
  Node 24. Downloaded build artifacts are now checked against their digest.
- WIL updated to its latest commit, which works around newer MSVC releases
  breaking the build of WIL's fail-fast path.
- The OBS 28.0.0 downloads the release build depends on (the OBS zip for
  `obs.dll`'s exports and the source tarball for the libobs headers) are now
  checked against pinned SHA-256 hashes, so a tampered download fails the
  build instead of ending up in the published DLL.
- Dependabot now watches the CI actions and the WIL submodule weekly.
- The release job refuses to touch a release that is already published, so a
  re-run cannot silently replace assets users have downloaded, and the libobs
  header hash check fails closed in CI instead of being skipped.

## 2.3.7 — 2026-11-06

### Fixed

- **Monitoring an exclude-mode source could feed it back into itself.** The
  source has always declared that OBS must not monitor it onto the device it
  captures, but libobs only honours that through a `device_id` setting, which
  this source never had, so the protection did nothing. It now behaves like
  OBS's own Desktop Audio: monitoring it to the default output device is
  muted. Monitoring to a different device is not covered.
- **Hotkey mode no longer captures OBS itself.** Pressing the capture hotkey
  while an OBS window was focused captured OBS's own process, monitoring
  output included, which could feed back into the source. OBS windows are now
  ignored, as OBS's own application audio capture does.
- **"Add executable" could add an application other than the one selected.**
  If the selected application's session had ended since the list was filled,
  the first other entry was added instead. The selected one is added now.
- **No crash at exit when a source outlives the plugin.** If a script or
  another plugin still holds one of these sources when OBS shuts down, libobs
  unloads the plugin first; the session monitor is now kept until exit
  instead of being deleted under that source.

### Docs

- Portable OBS installs never read `%ProgramData%`. The README now says where
  the files go for portable OBS 28-32 and 33+, and the release notes no longer
  point portable users at `%ProgramData%`.
- The comparison with OBS's built-in application capture no longer claims it
  stops when the application restarts (it reconnects); the real difference is
  that it needs a visible window to pick.
- Exclude mode: documented how OBS's own audio (monitoring, browser sources
  not controlled via OBS) is handled.

## 2.3.6 — 2026-10-29

### Fixed

- **The zip did not load in a portable OBS 33.** OBS 33 replaced its plugin
  loader: it now expects `<plugin>\<plugin>.dll` next to the `data` folder, and
  it only reads the older `bin\64bit` layout from `%ProgramData%` outside
  portable mode. OBS 28-32 only know `bin\64bit`. The installer and the zip
  now ship the DLL in both places; each OBS version loads exactly one copy
  (OBS 33 logs that it skipped the other).

## 2.3.5 — 2026-10-24

### Fixed

- **OBS could hang when a source was removed or OBS was closed.** If a source
  went away while its capture was still connecting to the audio service (at
  startup, or during a retry), the stop request could be lost and the capture
  thread kept waiting forever, freezing OBS. The stop request now always gets
  through.
- **Sub-sample timing errors in the mixer.** Converting timestamps to frame
  positions rounded down, so a packet whose timestamp sat a fraction under the
  exact frame time was placed one frame off: one sample summed twice and a
  zero left behind, a faint click. Positions now round to the nearest frame.
- **Sessions that ended too quickly could stay listed forever.** An audio
  session that expired before it was registered never reported its end, so it
  lingered in the session list (and in captures) until OBS restarted.
- **One unreadable audio device no longer disables session tracking.** A
  device that failed while being read at startup stopped the whole session
  monitor; it is now skipped like any other broken endpoint.
- **Hotkey mode no longer resumes an old capture after a mode change.**
  Switching a source out of hotkey mode and back used to pick up the last
  captured window again without pressing Start.
- The "MMCSS registration failed" log line reported 0 instead of the actual
  Windows error code.
- **A late packet arriving just after the mix drained could rewind OBS's
  timestamps.** It is now trimmed against what was already sent, like any
  other late packet.
- **Retries back off properly while the audio service is unresponsive.** An
  activation that timed out after 10 seconds counted as a capture that had
  been running, so the retry delay never grew past 2 seconds.
- Removing a source while its capture was still connecting no longer logs a
  bogus "capture failed" error, and a failed wait inside the capture loop is
  now reported (in the log and the status line) and retried instead of
  silently ending that capture.
- The status line could briefly pair the captured processes with the wrong
  mode right after switching between include and exclude.

### Installer

- If the previous version's uninstaller fails (for example because OBS is
  still running), setup now says so instead of carrying on silently.
  Silent installs only log it, so an unattended upgrade never waits on a
  dialog.

### Build

- The CI workflow's token is read-only by default and is no longer kept in
  the checkout.
- The release build fails if the pushed tag does not match the project
  version, instead of publishing files named after the previous release.
- Building from Git Bash no longer fails while assembling the libobs SDK
  (Git's own `tar` was picked up instead of Windows').
- README: OBS Studio 33 is supported.

## 2.3.4 — 2026-09-20

### New

- **Capture failures are shown in the properties dialog.** A capture that keeps
  failing used to be visible only in the OBS log, so the source just sat at
  "Not capturing" with no explanation. The status line now lists the failing
  targets with their error code ("Capture failing for: game.exe (0x88890004)"),
  which is also what a bug report needs.
- **Unsupported Windows versions are called out.** On builds older than
  Windows 10 2004, where per-application capture does not exist, the status
  line and the log say so instead of silently never capturing.
  Both messages are localized in all 15 languages.

### Fixed

- **No more error spam when the Windows audio service restarts.** The service
  re-announces every endpoint it knows, unplugged ones included, and each of
  those logged a "skipping device" error. Absent endpoints are now ignored
  until they actually become active.
- **Reference leak in the executable list.** Every entry of the list was
  fetched from OBS and never released, leaking one small settings object per
  entry on each source update and each time the properties dialog refreshed.

### Installer

- The previous version's uninstaller is now looked up in the machine-wide
  registry hives only. Setup runs elevated and executes that path; a per-user
  entry, which any unprivileged process can write, is no longer honoured.
- The uninstaller now lives in `Program Files\win-capture-audio` instead of
  next to the plugin. `%ProgramData%\obs-studio` is created by OBS without
  elevation and stays owned by the regular user, so an uninstaller stored there
  could be replaced by any unprivileged process and would then run as
  administrator on the next upgrade or uninstall. For the same reason, upgrades
  only run a previous version's uninstaller when it sits under Program Files
  (2.2.x); 2.3.x installs are upgraded in place and their old uninstaller is
  removed.

### Build

- CI actions are pinned to exact commits instead of moving tags.
- Removed an unused CI job and its helper script.

## 2.3.3 — 2026-08-25

### New

- **Glitch resistance under load.** The capture threads and the mixer thread
  now register with Windows' multimedia scheduler (MMCSS, "Pro Audio" class),
  the same mechanism OBS uses for its own audio threads. Under CPU contention
  (game + encoder) they keep their deadlines instead of getting starved, which
  is where crackling and popping came from.
- **The status line flags list entries that match nothing.** A typo'd
  executable name used to fail silently forever; the properties dialog now
  shows "No running session matches:" with the offending entries, so a wrong
  name is distinguishable from an app that just is not playing yet.
- **README: guide for apps that play audio from several processes** (Valorant
  and League voice chat, the new Microsoft Teams, launcher/game splits), plus
  the universal recipe for finding the right executable with the
  active-sessions list.

### Installer

- Upgrades no longer inherit the install directory recorded by a 2.2.x-era
  setup (`UsePreviousAppDir=no`): that path was inside the OBS root, where the
  modern layout cannot be loaded from.

## 2.3.2 — 2026-08-24

### Fixed

- **`obs_get_source_properties()` no longer crashes OBS.** libobs may call a
  source's `get_properties` with no instance (scripts and frontends querying
  the source *type*); the callback dereferenced the NULL context
  unconditionally. Instance-backed parts of the dialog are now skipped when
  there is no instance.
- **The "Add executable" button now actually works.** Two independent bugs:
  the added entry was never applied to the running capture (the settings were
  mutated without `obs_source_update`, so the change only showed in the UI
  until any other control was touched), and the value added was the combo's
  *stored* setting — empty or stale when the user never touched the dropdown —
  rather than what the widget displays. The button now applies the update
  immediately and adds what the user actually sees.
- **One broken audio endpoint no longer kills session monitoring.** A single
  failing device during startup enumeration (half-removed devices, misbehaving
  virtual cables) aborted the whole session monitor for the rest of the OBS
  session; sessions never listed and session-mode capture silently never
  started. Failing devices are now skipped, at startup and at hotplug alike.
- **Exclude mode no longer feeds OBS's own audio back into the capture.** The
  session-enumeration fallback treated OBS's own sessions (audio monitoring)
  as capturable, and the source lacked `OBS_SOURCE_DO_NOT_SELF_MONITOR`, so
  monitoring an exclude-mode source looped its audio into itself.
- **Mixer timeline no longer drifts.** Frame↔duration conversions double-floored
  on every tick, accumulating ~12–18 ms/hour of timestamp drift: a one-sample
  silence gap every few seconds and an audible resync after hours of
  continuous capture. The timeline is now derived from a fixed anchor with
  single-floor 128-bit conversions, which also removes a `UINT64` overflow
  after ~4 days of accumulated frames.
- **Tree deduplication now sees whole ancestor chains.** Only the direct
  parent of each audio session was considered, so a session-less intermediate
  process (game → launcher → child) caused doubled audio in include mode and
  leaks in exclude mode. Ancestors are now resolved against a full process
  snapshot, bounded and cycle-guarded.
- **Executable matching is Unicode-aware.** Case folding was byte-wise ASCII
  over UTF-8 strings, so names containing accented or non-Latin letters never
  matched case-insensitively the way Windows filenames do.
- **Wedged WASAPI activations can no longer hang OBS shutdown.** The wait for
  `ActivateAudioInterfaceAsync` was infinite and un-interruptible, and helper
  teardown ran under the global helper-map lock — one stuck audio service call
  could stall every other source and the plugin's unload. The wait is now
  bounded and shutdown-aware, and helpers are destroyed outside the lock.
- **Format-mismatched sources no longer read out of bounds.** Attaching a
  second source with a different audio format to an existing capture helper
  fed it raw frames sized for the other format; the mismatch is now refused
  loudly instead of warned about and allowed.
- **Remaining exception-safety gaps closed.** Non-COM exceptions on the
  capture worker thread now log instead of terminating OBS, and a device
  watcher that fails half-way through construction unregisters its WASAPI
  callback instead of leaving it dangling.

### Installer

- Old zip installs inside the OBS installation directory are now removed on
  install: OBS loads that legacy location first, so a stale DLL there silently
  shadowed the new version.

## 2.3.1 — 2026-08-22

### Fixed

- **Exclude mode no longer depends on the excluded application being alive.**
  When none of the excluded executables is running, the plugin previously fell
  back to enumerating audio sessions one by one, silently dropping system
  sounds and applications without a tracked session until the excluded
  application started playing — at which point the capture switched to the
  native whole-system path and those sources reappeared. Now the native
  `EXCLUDE_TARGET_PROCESS_TREE` capture stays active in that case too,
  targeting OBS's own process tree (which also keeps OBS's audio monitoring
  out of the capture). What you hear no longer changes with the excluded
  application's lifecycle.
- **A non-COM exception in a capture thread could crash all of OBS.** The
  capture thread's retry wrapper only caught `wil::ResultException`; anything
  else (e.g. `std::bad_alloc` while buffering) escaped the thread and
  terminated the process. The net is now as wide as the session monitor's.
- **The status line now names the captured executable in hotkey mode.** The
  captured root process (a browser or game-launcher main process) often has no
  audio session of its own — the sessions belong to child processes — so the
  status fell back to "1 pid(s)". The root's image name is now resolved
  directly ("Capturing: chrome.exe"); the pid count remains only for protected
  processes that cannot be opened.
- **Opening the properties dialog no longer stops an active hotkey capture.**
  Any settings update rebuilt the runtime config with an empty captured-window
  handle, so merely inspecting the source's properties silently deactivated
  the capture the hotkey had started. The captured window now survives
  settings updates; only the deactivate hotkey (or the window going away)
  stops it.
- **Capture retries now back off.** A helper whose target is permanently gone
  (hotkey mode, where no session event cleans it up) retried every 2 seconds
  forever, spamming the log. Retries now double up to 60 seconds — and reset
  as soon as a capture runs, so re-attach after a device change stays prompt.

### Build / CI

- The portable release zip is now versioned
  (`win-capture-audio-<version>.zip`), matching the installer's naming.

## 2.3.0 — 2026-07-28

Modernization release: builds and runs against OBS Studio 32.x on current Windows 10/11.
Verified end-to-end against OBS 32.2.1 on Windows 11 25H2 (source created, sessions listed,
audio captured, clean log). Based on upstream 2.2.3 (bozbez, 2022).

### New features

- **Native exclude capture.** Exclude mode now uses Windows'
  `PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE` when the excluded
  executables resolve to a single process tree: one capture client covers the
  whole system minus that application, instead of enumerating audio sessions and
  spawning a capture thread per application. It also picks up audio the old path
  missed entirely (system sounds, applications that had not opened a stream yet).
  This makes the common streaming setup work: capture an application in one
  source and everything-except-it in another, so it can be kept off a recording
  track without leaking back in through desktop audio.
- **Wildcard matching** in the executable list: entries like `League*.exe` or
  `obs*` now work, and matching is case-insensitive (Windows filenames are, and
  the old exact lookup silently was not).
- **Latency setting**: "Low (single application)" halves the mixer's alignment
  window (~40 ms → ~20 ms of added latency) for the common one-app case;
  "Normal" keeps the safer margin for mixing several applications.
- **Live status line** in the source properties showing exactly which
  executables are being captured.
- **Refresh button** for the active-session list — no more closing and
  reopening the properties dialog to see an application you just started.
- **Better names for protected processes**: sessions whose process cannot be
  opened (elevated games, anti-cheat) now get their executable name parsed out
  of the WASAPI session identifier, falling back to the session display name,
  instead of all showing up as "unknown".

### Build system (rewritten)

- **New CMake build that works without an OBS source build.** OBS's Windows installer ships
  no headers, import libraries or CMake package, so the old `find_package(libobs)` could never
  succeed on a normal machine. The build now runs `cmake/bootstrap-obs-sdk.ps1` automatically:
  it detects the installed OBS, downloads the *matching* obs-studio tag's libobs headers,
  hand-generates the CMake-produced `obsconfig.h`, and creates `obs.lib` from the installed
  `obs.dll`'s export table (`dumpbin`/`lib`), guaranteeing the import library can never drift
  from the binary the plugin loads into. A self-built libobs via `CMAKE_PREFIX_PATH` is still
  supported and takes precedence (`OBS::libobs` imported target either way).
- Linked against the modern `OBS::libobs` target name (the pre-OBS-28 `libobs` name is gone);
  added the previously missing `user32`/`ole32` link libraries that old toolchains pulled in
  implicitly.
- `cmake --install` installs to the modern per-plugin layout
  `%ProgramData%\obs-studio\plugins\win-capture-audio\{bin\64bit,data}` — the layout OBS 31/32
  actually scans (`%APPDATA%\obs-studio\plugins` is **not** searched on Windows). The legacy
  in-tree layout is still staged under `build/release/` for the Inno Setup installer.
- Generated files (`plugin-macros.generated.hpp`, `installer.generated.iss`) now go to the
  build tree instead of polluting the source tree; the git-hash step no longer errors in a
  non-git checkout; removed the cmd.exe-specific `if ==1` POST_BUILD hack that broke Ninja.
- C++20 with `/permissive- /utf-8`, `NOMINMAX`, `WIN32_LEAN_AND_MEAN`, `UNICODE`; builds
  warning-clean on MSVC 14.5x (VS 2026). 32-bit builds removed (OBS dropped them in 28).

### Compatibility with OBS 28–32

- Registered `obs_module_name` / `obs_module_description` / `OBS_MODULE_AUTHOR` so the OBS 32
  Plugin Manager displays the plugin properly.
- `OBS_SOURCE_DO_NOT_DUPLICATE` added to `output_flags` (prevents double audio when the source
  is duplicated into multiple scenes; matches every OBS built-in audio source).
- Switched to `obs_properties_add_button2` (`add_button` is deprecated in 32) and the
  OBS 28+ `OBS_ICON_TYPE_PROCESS_AUDIO_OUTPUT` icon.
- Missing transitive includes (`<optional>`, `<algorithm>`, `<vector>`, `<mmreg.h>`,
  `<climits>`) added — older MSVC STLs provided them by accident.

### Audio correctness

- **Fixed the master clock.** `Mixer::GetCurrentTimestamp` computed
  `QPC_ticks * (10000000 / QPC_frequency)` in integer arithmetic — exact only when QPC runs at
  10 MHz, and **zero** (i.e. *no audio, ever*) on machines where the frequency is higher.
  Replaced with libobs's correctly scaled `os_gettime_ns()`, which is the same clock WASAPI
  stamps capture buffers with.
- **Multi-channel formats fixed.** The WASAPI client was initialized with a bare
  `WAVEFORMATEX` (no channel mask), breaking layouts beyond stereo; it now passes a
  `WAVEFORMATEXTENSIBLE` with an explicit `KSAUDIO_SPEAKER_*` mask and float subformat,
  mirroring OBS's own process-loopback source. Additionally the OBS speaker layout was being
  converted to a channel *count* by casting the enum value, which is wrong for 4.1 and 7.1;
  it now uses `get_audio_channels()`.
- **Audio format is queried live** from `obs_get_audio_info()` (with its return value checked)
  instead of being snapshotted once by a global constructor at DLL load and kept forever.
- **Silent packets are forwarded as explicit silence** instead of being dropped, so the mixer
  timeline and OBS's view of the stream stay continuous through quiet periods.
- **Late packets are salvaged**: the portion of a late mixer input that still overlaps the mix
  window is mixed instead of the whole packet being discarded (with several captured
  processes, the old behavior made all but one of them intermittent).
- Mix buffer growth is now bounded (5 s cap with clean restart) so a stalled tick timer or a
  wild timestamp cannot grow memory without limit.

### Crash / correctness fixes

- `AudioCapture`'s constructor called `Update()` — which posts a thread message — *before*
  the worker thread or its thread id existed; reordered so the worker is up first.
- `SessionMonitor`'s worker could read its own thread id and the device-notification client's
  target tid before the constructor wrote them; both are now published from the worker thread
  itself before any COM registration, and the constructor waits for worker start-up.
- `DeDuplicateCaptureList` erased from a `std::set` while range-iterating it (undefined
  behavior), could spin forever on parent-pid cycles left by pid reuse, and double-captured
  grandchildren of captured roots. Rewritten with an explicit covered-set algorithm that
  terminates and dedups correctly.
- The WASAPI activation `CompletionHandler` was a stack-allocated COM object whose refcount
  the OS bypassed; it is now properly heap-allocated via `Microsoft::WRL::Make`.
- The capture thread died silently on the first failed HRESULT (device change, target exit).
  It now logs, tears down the client and retries every 2 s until shut down, so capture
  self-heals when the device or process comes back.
- One flaky device/session event could kill the session-monitor thread for the rest of the
  OBS session; per-event exceptions are now contained and logged.
- COM is initialized on the threads that actually perform COM work (capture thread and
  session-monitor worker) instead of on the constructing thread.
- Every `GetMessage` loop now handles the `-1` error return (previously treated as a valid
  message with an uninitialized `MSG`) and no longer overwrites the shutdown flag.
- Hotkey mode: a destroyed foreground window produced an indeterminate pid to capture; now
  detected and capture stopped. The hotkey pair is unregistered on source destruction.
- `audio_capture_create` catches all exceptions (previously only `wil::ResultException`,
  by value), so a `std::bad_alloc`/`system_error` during creation can no longer crash OBS.
- `CreateToolhelp32Snapshot` and `CreateTimerQueueTimer` failures are detected and logged;
  `GetProcessImageFileNameW`/`WideCharToMultiByte` failures fall back to `"unknown"` instead
  of producing empty/corrupt session names.
- Defensive null checks around `SessionMonitor::Instance()` for shutdown-ordering safety.

### Resource leaks

- `DeviceWatcher` enumeration leaked one COM reference per discovered session (double
  `AddRef`, single consume).
- `SessionMonitor::RemoveSession` leaked its heap `SessionKey` on both early-return paths
  (one of which is the *common* path); device-id strings leaked if their handler threw.
  All message payloads are now owned by `unique_ptr` on receipt.
- All COM callbacks now release/delete their posted payloads when `PostThreadMessage` fails,
  so a full message queue can no longer leak references.

### Hardening / robustness

- `DeviceWatcher`/`SessionWatcher` are non-copyable (they register their own address with
  WASAPI notification interfaces).
- `get_obs_format` validated: `SubFormat` is only read when the `WAVEFORMATEXTENSIBLE`
  extension block is actually present (`cbSize` check) instead of reading past the struct.
- Exceptions caught by const reference throughout; unused variables and narrowing warnings
  eliminated; builds clean at `/W4` except third-party headers.

### Performance

- `Mixer::Tick` consumes the mix head in place instead of allocating a fresh vector 100
  times per second.
- The silence path reuses a member buffer rather than allocating per packet.

### Documentation

- README rewritten: current installation layout, build instructions, comparison with OBS's
  built-in Application Audio Capture, troubleshooting against the actual OBS 32 behavior.
