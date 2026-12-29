# win-capture-audio

[![Release](https://img.shields.io/github/v/release/Ayrton09/win-capture-audio?label=release)](../../releases/latest)
[![Downloads](https://img.shields.io/github/downloads/Ayrton09/win-capture-audio/total?label=downloads)](../../releases)
[![Build](https://github.com/Ayrton09/win-capture-audio/actions/workflows/build.yml/badge.svg)](../../actions/workflows/build.yml)
[![OBS Studio 28–33](https://img.shields.io/badge/OBS%20Studio-28%E2%80%9333-302e31?logo=obsstudio&logoColor=white)](https://obsproject.com/)
[![License: GPL-2.0](https://img.shields.io/badge/license-GPL--2.0-blue)](LICENSE)

**Capture the audio of individual Windows applications in OBS Studio**: by executable name, mixed into one source, with exclude and hotkey modes. No virtual audio cables, no per-window fiddling.

This is a modernized fork of [bozbez/win-capture-audio](https://github.com/bozbez/win-capture-audio) (unmaintained since 2022), updated to build and run against **OBS Studio 28–33** on current Windows 10/11, with a substantial number of threading, COM-lifetime and audio-timing fixes. See the [CHANGELOG](CHANGELOG.md) for everything that changed.

[Features](#features) · [Installation](#installation) · [Quick start](#quick-start) · [Usage](#usage) · [Troubleshooting](#troubleshooting) · [Building](#building)

## Features

- 🎯 **Capture by executable name.** Pick applications by their `.exe`, not by a window, so capture keeps working when the application restarts. Names are case-insensitive and accept wildcards (`League*.exe`).
- 🎛️ **Several applications in one source.** Their audio is mixed and timestamp-aligned into a single OBS source.
- 🚫 **Exclude mode.** Capture *everything except* the listed applications, the usual way to keep music off a recording track while it still plays on stream. Works whether or not the excluded application is running.
- ⌨️ **Hotkey mode.** Capture whichever application is in the foreground when you press a hotkey, and release it with another.
- ⏱️ **Latency setting.** Lower the mixer's alignment window when capturing a single application; keep the safer margin when mixing several.
- 📊 **Live status and refresh.** The properties dialog shows what is actually being captured (`Capturing: chrome.exe`), and the active-session list can be refreshed without reopening it.
- 🔁 **Automatic re-attach.** Capture recovers on its own when an application restarts or the audio device changes.
- 🌍 **15 languages.**

### Compared to OBS's built-in "Application Audio Capture (BETA)"

|                               | win-capture-audio                      | OBS built-in              |
| ----------------------------- | -------------------------------------- | ------------------------- |
| Select application by         | executable name, wildcards             | window                    |
| Apps without a visible window | ✅ (tray, background)                  | ❌ needs a window to pick |
| Applications per source       | as many as you like, mixed and aligned | exactly one               |
| Exclude mode                  | ✅                                     | ❌                        |
| Hotkey mode                   | ✅                                     | ❌                        |

Internally both use [ActivateAudioInterfaceAsync](https://learn.microsoft.com/en-us/windows/win32/api/mmdeviceapi/nf-mmdeviceapi-activateaudiointerfaceasync) with [AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS](https://learn.microsoft.com/en-us/windows/win32/api/audioclientactivationparams/ns-audioclientactivationparams-audioclient_process_loopback_params).

## Requirements

- OBS Studio **28–33** (tested against 33.0)
- Windows **10 2004** or later / Windows 11

## Installation

Grab the latest [release](../../releases/latest) and use one of the two:

- **Setup installer** (recommended for a regular OBS install). It removes any older version automatically, including 2.2.x installs inside the OBS directory.
- **Zip.** Extract it into `%ProgramData%\obs-studio\plugins\`. If an older version (2.2.x) sits inside the OBS folder (`obs-studio\obs-plugins\64bit\win-capture-audio.dll`), delete it first: OBS 28–32 load that copy before the new one and ignore the new one. The installer does this for you.

Then restart OBS and add an **"Application Audio Output Capture"** source.

Windows SmartScreen may warn about the installer because the binaries are not code-signed: choose "More info" → "Run anyway". Every release comes with a `SHA256SUMS.txt` to check the download against.

<details>
<summary><b>Portable OBS</b></summary>

A portable OBS 29.1 or newer never reads `%ProgramData%`, so neither of the options above reaches it:

- **Portable OBS 33 or newer:** extract the zip into the `plugins\` folder next to OBS's `bin\` folder (create it if it does not exist).
- **Portable OBS 29.1–32:** these only load plugins from inside the OBS folder. From the `win-capture-audio` folder inside the zip, copy `bin\64bit\win-capture-audio.dll` into OBS's `obs-plugins\64bit\`, and the contents of `data\` into `data\obs-plugins\win-capture-audio\`.
- **Portable OBS 28.0–29.0** reads both places: use the in-folder layout above, and make sure there is no second copy in `%ProgramData%`.

</details>

<details>
<summary><b>Where the files end up</b></summary>

```
C:\ProgramData\obs-studio\plugins\win-capture-audio\
├── win-capture-audio.dll           (OBS 33 and newer)
├── bin\64bit\win-capture-audio.dll (OBS 28–32)
└── data\locale\*.ini
```

OBS 33 changed where it looks for plugins, and OBS 28–32 only know the old place, so the DLL ships in both. Each OBS version loads exactly one copy; OBS 33 notes in its log that it skipped the second one.

The old layout inside the OBS installation directory (`obs-studio\obs-plugins\64bit\` + `obs-studio\data\obs-plugins\win-capture-audio\`) also still works.

</details>

## Quick start

1. In OBS, click **+** under *Sources* and add **Application Audio Output Capture**.
2. Start the application you want and make it play something.
3. In the source's properties, pick it in the *Session* dropdown and click *Add executable*.
4. The status line at the top changes to `Capturing: <application>.exe`, and the source's meter in the audio mixer starts moving.

From then on the source finds that application by name: it keeps working after the application or OBS restarts.

## Usage

The source has two modes, chosen in its properties: capturing a list of executables (optionally inverted, to capture everything *but* the list), and capturing whatever is in the foreground when you press a hotkey.

### Capture specific applications

Leave the mode on *"Capture audio sessions from a selection of executables"* and fill the *Executables* list:

- **From what is running:** pick an application in the *Session* dropdown under *"Add from currently active sessions"* and click *Add executable*. *Refresh list* picks up applications that started playing after you opened the dialog.
- **By hand:** click **+** next to the list and type a name. Names are case-insensitive, and `*` and `?` work as wildcards: `League*.exe`, `Riot*.exe`.

An application only appears in the dropdown while it has an audio stream open, but an entry typed by hand works whether or not the application is running.

OBS itself is never captured, and neither is a program OBS was started from (a launcher, for instance): capturing an application takes everything it started along with it, and that would include OBS.

**Force independent capture for these executables (advanced):** By default Windows process loopback captures a process and its descendants, so matching descendants are deduplicated. If a selected application is audible on its own but goes silent when a selected ancestor is also captured, add that executable to this override list. It must also match the main executable list; the same matching rules apply. Only the matching processes bypass tree deduplication, after the existing OBS feedback protection. All other executables retain automatic deduplication. If an ancestor already captures the child, forcing it can duplicate audio. Leave the override list empty for the standard behavior. The previous global override remains available for existing configurations: turn it off to use selective overrides. Neither override changes exclude mode or hotkey mode.

### Capture everything except some applications

Same mode, with *"Capture all audio EXCEPT sessions from the selected executables"* ticked. The list now holds what to leave out.

> **Disable Desktop Audio.** Exclude mode *replaces* OBS's "Desktop Audio" source rather than filtering it: no plugin can remove an application from Desktop Audio, since that source captures the mixed output of the sound device. Turn Desktop Audio off in Settings → Audio, or you will hear everything twice.

Things to know about exclude mode, all down to Windows only being able to leave out one process tree per capture:

- **OBS's own audio.** While the excluded applications that are running form a single process tree, the capture leaves out *that* tree, so whatever OBS itself plays is captured too, including audio monitoring. **Don't set an exclude-mode source to "Monitor and Output" or "Monitor Only"**: it would capture its own monitored output and feed back. While no excluded application is running, OBS's own process is the one left out instead.
- **Several excluded applications at once.** If two or more unrelated excluded applications are running, Windows cannot leave out both, so the source falls back to capturing every other application's audio session one by one. In that state OBS's own audio is not captured, and neither are system sounds or programs without an audio session of their own. Programs started by an excluded application are left out in both cases, whatever their executable is called.
- **Browser sources.** A Browser Source with *"Control audio via OBS"* unticked plays from OBS's process, so with the points above whether it is captured depends on which excluded applications are running. Tick *"Control audio via OBS"* and it goes through OBS's mixer like any other source, always.

### Hotkey mode

1. Switch the mode to *"Capture foreground window with hotkey"*.
2. In **Settings → Hotkeys**, find the section with the source's own name and assign *"Capture foreground window"* and *"Deactivate capture"*. They sit next to *Mute*/*Unmute*. The *Show*/*Hide* entries listed under each scene are something else: they only toggle the source's visibility.
3. Focus the application you want and press the capture hotkey.

The capture follows that application, not the window: it goes on until you press the other hotkey or the application exits, even if the window you pressed it on is closed.

Pressing the hotkey while an OBS window, the desktop or taskbar, or the program that launched OBS is focused does nothing: capturing any of those would capture OBS itself.

### Latency

The source waits a moment before handing audio to OBS, so that packets from several applications can be lined up with each other.

- **Normal (multiple applications):** about 40 ms. Use it whenever the source captures more than one application, and in exclude mode.
- **Low (single application):** about 20 ms. Fine for one application; with several it can drop packets that arrive late.

### The status line

The line at the top of the properties dialog says what the source is doing right now:

| It says | Meaning |
| --- | --- |
| `Capturing: chrome.exe, Spotify.exe` | These applications are being captured. |
| `Capturing everything except: Spotify.exe` | Exclude mode is active and leaving these out. |
| `Not capturing` | Nothing to capture right now: no listed application is playing audio, or no hotkey capture is active. |
| `No running session matches: spotfy.exe` | This entry matches nothing that is playing: a typo, or an application that is not running yet. |
| `Capture failing for: game.exe (0x…)` | Windows refused the capture. Include the code when you report it. |

It is refreshed when the dialog opens, when the list changes and when you click *Refresh list*.

### Apps that play audio from more than one process

Some applications route part of their audio through a separate process with a different executable name, so one list entry does not cover everything:

| Application | What's missing | What to add |
| --- | --- | --- |
| Valorant / League of Legends | voice chat plays from Riot's client, not the game | `Riot*.exe` (or use hotkey mode on the game) |
| Microsoft Teams (new) | runs as its own process, not `Teams.exe` | `ms-teams.exe` |
| Games behind launchers | launcher sounds vs. game audio are separate trees | one entry per executable |

The universal trick: while the missing audio is actually playing, open the source's properties and look at the *Session* dropdown. Whatever process is producing that audio appears there under its real name; add it.

## Troubleshooting

- **"Windows protected your PC" when running the installer.** The binaries are not code-signed, so SmartScreen has no reputation for them. Choose "More info" → "Run anyway", and verify the download against the `SHA256SUMS.txt` published with each release if you want to be sure it was not tampered with.
- **The source type is not in the list.** Check the OBS log (Help → Log Files) for a `[win-capture-audio]` line. If there is none, look for a "Skipping module 'win-capture-audio'" line: on OBS 32 and newer that means the plugin is disabled in Tools → Plugin Manager. If there is no such line either, the DLL is in the wrong directory (see [where the files end up](#installation)).
- **No audio captured.** Make sure the target application is actually playing audio and appears in the Windows volume mixer. The capture attaches per audio session; an application that has not opened an audio stream yet has nothing to capture. Then read [the status line](#the-status-line).
- **Only part of an application's audio is captured.** See [apps that play audio from more than one process](#apps-that-play-audio-from-more-than-one-process).
- **Everything is heard twice.** Desktop Audio is still enabled next to an exclude-mode source. Turn it off in Settings → Audio.
- **Hotkey does nothing.** Make sure you bound the plugin's own hotkeys (*"Capture foreground window"* / *"Deactivate capture"*) under the source's own name, not the *Show*/*Hide* entries listed under the scene, and that the source is in hotkey mode.
- **Crackling or dropouts.** Set the source's *Latency* to *Normal*, and make sure OBS's *Low Latency Audio Buffering Mode* checkbox (in Settings; its tab depends on the OBS version) is off: OBS itself warns that it can make sources glitch. If it persists, report it with a log.

Found a bug? [Open an issue](../../issues) and attach your OBS log. For a security problem, see [SECURITY.md](SECURITY.md) instead.

## Building

Requirements: Visual Studio 2022 or later (MSVC C++ workload), CMake 3.24 or later (Visual Studio's bundled copy works from a *Developer PowerShell/Command Prompt*), and an installed copy of OBS Studio.

```
git submodule update --init
cmake -S . -B build -A x64
cmake --build build --config RelWithDebInfo
```

There is no libobs SDK on Windows: OBS's installer ships no headers or import libraries. The build instead runs [cmake/bootstrap-obs-sdk.ps1](cmake/bootstrap-obs-sdk.ps1) automatically, which:

1. detects your installed OBS Studio and its exact version,
2. downloads the matching `obs-studio` tag's libobs headers, and
3. generates `obs.lib` directly from your installed `obs.dll`'s export table,

so the plugin is always built against exactly the OBS binary it will load into. A build made this way is meant for that OBS version and newer ones; it may not load on an older OBS.

To install into `%ProgramData%` after building (from an elevated prompt if the folder was created by the installer):

```
cmake --install build --config RelWithDebInfo
```

If you have a self-built OBS instead, point `CMAKE_PREFIX_PATH` at it and the usual `find_package(libobs)` path is used.

Release binaries are built by CI against the **OBS 28.0.0** headers on purpose: libobs is forward-compatible, and declaring the oldest supported API lets one binary load on every OBS release from 28 through 33.

## Credits & license

Originally written by [bozbez](https://github.com/bozbez); maintained in this fork by [Ayrton09](https://github.com/Ayrton09).

GPLv2, see [LICENSE](LICENSE).
