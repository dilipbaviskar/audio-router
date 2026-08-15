# audio-router

A native capture/route module that copies audio from the **default system
output device** into a **virtual cable device** (e.g. VB-CABLE / CABLE Input
on Windows, BlackHole on macOS), so other applications can consume your
system audio as an input device.

This mirrors the standard architecture used by tools like VoiceMeeter,
VB-Audio, and BlackHole: capture the default render device in loopback mode,
then render that captured stream into a second, virtual playback device.

## Layout

```
audio-router/
  CMakeLists.txt
  include/audio_router/
    common.h          # shared types, format, error handling
    ring_buffer.h      # lock-free SPSC ring buffer used capture-thread -> render-thread
    resampler.h         # minimal linear resampler for sample-rate/channel mismatches
  src/windows/
    wasapi_capture.h/.cpp   # IAudioClient loopback capture on default render device
    wasapi_render.h/.cpp    # IAudioClient render onto a named virtual device
    win_router.cpp           # wires capture -> ring buffer -> render, device enumeration
  src/macos/
    coreaudio_tap.h/.mm     # macOS 14.4+ Process/System Audio Tap capture
    mac_router.mm             # wires tap -> ring buffer -> AudioUnit render on virtual device
  src/main.cpp               # CLI entry point, picks platform backend
```

## How each platform actually works

### Windows — WASAPI loopback (fully supported, straightforward)

WASAPI loopback capture is a first-class, documented feature:

1. Enumerate the default **render** (output) endpoint via
   `IMMDeviceEnumerator::GetDefaultAudioEndpoint(eRender, eConsole)`.
2. Open an `IAudioClient` on it in **shared mode** with
   `AUDCLNT_STREAMFLAGS_LOOPBACK`. This gives you a capture stream of
   whatever is currently playing on that device, without needing a driver
   or virtual device on the input side.
3. Separately, enumerate render endpoints looking for your virtual cable's
   display name (e.g. `"CABLE Input (VB-Audio Virtual Cable)"`), open a
   *second* `IAudioClient` on it normally (not loopback), and push the
   captured frames into it via `IAudioRenderClient`.
4. A lock-free ring buffer decouples the two audio threads, and a small
   resampler handles the (common) case where the loopback mix format and
   the virtual cable's accepted format differ (e.g. 48kHz/2ch vs 44.1kHz/2ch).

This is a real, complete implementation — no stubs — in `src/windows/`.

### macOS — Core Audio Process/System Tap (macOS 14.4+)

Apple's `CATapDescription` / `AudioHardwareCreateProcessTap` API
(macOS 14.4+, "Core Audio Taps") lets you create a system-wide or
per-process audio tap and read it as a regular Core Audio device via an
**aggregate device**, without installing a kernel/HAL driver. That's what
`src/macos/coreaudio_tap.mm` uses:

1. Build a `CATapDescription` for the system-wide (or default) output mix.
2. Create the tap (`AudioHardwareCreateProcessTap`) and wrap it in an
   aggregate device (`AudioHardwareCreateAggregateDevice`) so it behaves
   like a normal input device with an `AudioDeviceIOProc`.
3. Register an IO proc on the aggregate device to pull captured frames
   into the same ring buffer used on Windows.
4. Open an `AudioUnit` (`kAudioUnitSubType_HALOutput`) bound to the virtual
   cable device (e.g. BlackHole, found by name via
   `AudioObjectGetPropertyData` on `kAudioHardwarePropertyDevices`), and
   feed it from the ring buffer in its render callback.

**Caveat:** the Process Tap API requires macOS 14.4+ and the app must
request the `com.apple.security.device.audio-input`-style TCC audio-capture
permission (system audio recording permission, prompted automatically the
first time `AudioHardwareCreateProcessTap` is called). On older macOS there
is no public loopback-capture API — the standard workaround (used by
Soundflower/BlackHole themselves) is to make the virtual device the
*default output* at the OS level and, if you also want to hear it, combine
it with real speakers via a **Multi-Output Device** created in
Audio MIDI Setup. That path requires no capture code at all since the OS
does the routing; it's noted in code comments where relevant, and the tap
path is used when available since it works without touching the user's
default device.

## Build

```
cmake -B build -S .
cmake --build build --config Release
```

On Windows this produces `audio_router.exe` linking against `ole32`,
`avrt`, and `mmdevapi` (all part of the Windows SDK, no external deps).

On macOS it links `CoreAudio.framework` and `AudioToolbox.framework` and
must be code-signed with the microphone/audio-capture entitlement to
receive the system audio permission prompt.

## Usage

```
audio_router --list-devices
audio_router --to "CABLE Input (VB-Audio Virtual Cable)"      # Windows
audio_router --to "BlackHole 2ch"                               # macOS
```

By default it captures whatever the OS currently reports as the default
output device and mirrors it into `--to` continuously until Ctrl+C,
re-detecting default-device changes (`IMMNotificationClient` on Windows /
`kAudioHardwarePropertyDefaultOutputDevice` listener on macOS) so it keeps
working if the user switches headphones/speakers mid-stream.
