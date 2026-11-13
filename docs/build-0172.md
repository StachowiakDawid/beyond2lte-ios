# Builds 0160–0172: display copy path, USB bring-up, idle CPU

Status: 0172 booted; its idle CPU result is below. Builds in this range:

| Build | Change | Result |
| --- | --- | --- |
| 0160 | `b2l_scanout` off by default | The panel follows iOS again. Direct scanout from 0148 never took effect on the panel, which kept showing the last copied frame (the Apple logo). Screenshots now read the panel memory itself. |
| 0161–0166 | USB device driver stages 1–2 (`b2l_usb`) | See [USB notes](usb-device-notes.md): controller running, pull-up seen, reset and connect-done at full speed, then no setup packets. Suspect: the MAX77705 USB switch. |
| 0163 | Kernel watchdog calibration fallback | A cold boot can make the loader refuse its measurement. The kernel now measures and arms itself. Feeding every 2 s. |
| 0164–0170 | CPU profiler (`bootarg b2l_perf=1`) and per-syscall histograms for traced processes | Per process every 10 s: CPU ms, system ms, BSD syscalls, Mach traps, threads. |
| 0171 | Bluetooth HAL plugin disabled by moving its Info.plist at boot | Kernel panic before the first log flush; the volume was left unchanged. Abandoned. |
| 0172 | Development sandbox refuses audiomxd any open inside `BTAudioHALPlugin.driver` | Idle load falls from 16% of 8 cores to 1–3% |

## The idle CPU loop

audiomxd's Bluetooth HAL plugin looks up `com.apple.BTAudioHALPlugin.xpc`. That
service belongs to bluetoothd, which is disabled because there is no Bluetooth
controller. Each failed look-up was retried at once, about 10,000 times a
second. launchd answered every request:

1. `kevent_id`
2. `__mac_syscall("Sandbox", 2)`, a sandbox check on the requester
3. `proc_info(PIDINFO, audiomxd, 13)`
4. `bsdthread_ctl`

Per 10 s, that was about 600,000 syscalls and 8.6 s of CPU in launchd, and
3.5 s in audiomxd.

0172's `mpo_vnode_check_open` returns ENOENT for audiomxd inside that bundle,
so the plugin never loads. Nothing on disk changes; `b2l_bt_audio=1` allows it
again.

| At idle, per 10 s | 0168 | 0172 |
| --- | --- | --- |
| Total load | 16% of 8 CPUs | 1–3% |
| launchd | 8.6 s | 0.03–0.2 s |
| audiomxd | 3.5 s | not among the busiest |

Boot: the first iOS frame came at 111 s, against 114–116 s, and the boot-time
CPU peak ended about 10 s earlier.

## Still open

- **dasd:** about 9.7 s per 10 s for roughly 60 s after the lock screen.
- **Boot latency:** backboardd is running at 67 s, but the first frame comes at
  110 s, with the CPU only about 30% busy. At 79 s SpringBoard's main thread
  had been waiting 7 s for a Mach reply. Unified-log timestamps are not
  calibrated on this platform, so the kernel log is the timeline.
- **Diagnostic overhead:** `b2l_diag=1` (loader default) logs about 30,000 IPC
  records per boot.

## Builds 0173–0176: boot latency

| Build | Change | Result |
| --- | --- | --- |
| 0173 | `b2l_diag_enabled()`: one cached switch; `b2l_diag_off=1` from plans | Diagnostics off, two runs each: first frame about 2 s and lock screen about 5 s earlier (130.5–135.9 s against 134.5–141.0 s) |
| 0174 | `B2L SLOW` (`bootarg b2l_slow=1`): SpringBoard and backboardd waits over 500 ms, with the receiving process | SpringBoard's main thread waits about 40 s on launchd, and backboardd threads 38 s on launchd and 30 s on notifyd. All are released at the first frame (~111 s). |
| 0175 | Firmware drops `b2l_diag=1` from the loader command line. Trial: the sandbox refuses SBRendererService exec. | Refusal changed nothing (the 40 s launchd wait remained) and was reverted |
| 0176 | 0175 without the refusal | First frame 115 s, lock screen 137 s, idle load 3%, no diagnostic IPC records. Lock screen, home screen and Settings render correctly. |

SBRendererService does abort at boot: no Metal, and "Software renderer is
unsupported". The unified-log timeline cannot be trusted for timing, though:
SpringBoard's clock line shows 240 s of uptime at a decoded time of 72.5 s. So
what launchd holds SpringBoard on for 40 s is still unknown. Next: record
launchd's own reply latency per request type in the kernel, the same way
`B2L SLOW` does for SpringBoard.

## Build 0177: where the 40 s goes

0177 keeps a user backtrace from each send of a `B2L SLOW` thread and logs it
(`B2L SLOWBT`) with the wait, plus the shared cache address (`B2L SLOWCACHE`,
0x189cb4000 on that boot). The frames were matched against the local symbols
of the 23G90 cache in the root image (`out/analysis/symbt.py`).

| Thread | Waited | Frames |
| --- | --- | --- |
| SpringBoard main (255) | 41.4 s on launchd | `FBSystemShell _initWithOptions:` → `BKSSystemShellService initWithConfigurator:` → `BKSDisplayServicesGetMainScreenInfo` |
| backboardd 500 | 38.4 s on launchd | `ensure_displays` → `query_displays` → `CASGetDisplays` |
| backboardd 615, the CA render server thread | 30.4 s on notifyd | `CA::Render::Server::server_thread` → `CA::WindowServer::Display::post_display_changed_callback` → libnotify |

The two launchd waits are messages to services whose owner (backboardd) has
not checked in yet, so launchd holds them. backboardd cannot check in until
its own render server answers `CASGetDisplays`, and the render server thread
is waiting on notifyd. notifyd is not busy at the time; it was not among the
busiest processes in any 10 s profile. So notifyd is blocked on something
itself, from about 81 s to 111 s.

0178 adds notifyd to the traced processes and two more records:
`B2L SLOWSEND` (a send that itself blocked over 500 ms, such as one to a full
queue) and `B2L SLOWSYS` (a BSD syscall over 500 ms, excluding calls that
block by design). The send timing is patch 0068.

## Build 0178: notifyd is not the cause

With notifyd traced, its longest wait was 6.5 s, and it had no blocked sends
or slow syscalls. The render server thread's "30 s on notifyd" is a pairing
artefact: `notify_post` is one-way, and the thread's next receive is its own
server loop, idle until the first client message arrives at about 112 s.

So the chain ends in backboardd itself. `CASGetDisplays` and
`BKSDisplayServicesGetMainScreenInfo` both sit in launchd until backboardd
checks those services in, and that happens at about 111 s. 0179 logs
lock, semaphore and select waits over 5 s for SpringBoard and backboardd, to
find what backboardd's check-in path waits on.

## Builds 0179–0180: our own 12 s

0179 also logged lock, semaphore and select waits over 5 s for SpringBoard
and backboardd. There were none in backboardd before the first frame, so it is
idle in its event loop, not stuck on a lock.

In all three runs (0177–0179), though, one backboardd thread spends 12.0 s
(12024, 12014, 12017 ms) in a single `io_connect_method`: opening the GPU
client. It ends exactly when the kernel logs `GPU: client opened by pid 62` and
`translator ready`. The first client open ran `B2LMali::acpmStart()`, which
holds eight 1.5 s bring-up pauses (`B2L_GPU_LOG_DRAIN_MS`, left from when a
firmware access could freeze the board and each line had to reach the log
first). Another pause in `coresUp()` made the first GPU draw take 1.52 s.

The CPU boost thread was also started from `acpmStart()`, so all three CPU
clusters stayed at boot clocks (1.05/1.22/1.38 GHz, against 1.59/2.00/2.08 GHz)
until about 83 s.

0180:

- The pauses run only with `b2l_diag=1`.
- `acpmStart()`, including the boost thread, runs in the GPU stage thread right
  after the self-test (about 30 s), before the user client is published.
  Thermal limits are unchanged.

## Builds 0181–0184: the 30 s is a Metal device poll

0181 timed Mach semaphore waits and 0182 idle receives with their starting
stack. Neither showed backboardd's main thread: only CA's IOMFB callback
threads, idle for 30.5 s until 106 s. 0183 sampled the main thread's user stack
every 2 s from the kernel (`B2L MAINBT`, saved registers plus the frame chain
read through the task's map). From 77 s to 105 s every sample was:

```
CAMetalContextCreate_block_invoke+0xe0      usleep
CAMetalContextCreate
CA::WindowServer::AccelServer::renderer()
CA::WindowServer::AccelServer::AccelServer(IOMFBDisplay*, CFString)
CA::WindowServer::AppleDisplay::new_server()
-[CAWindowServer _detectDisplays]
```

The block polls `IOServiceGetMatchingServices(IOServiceMatching("IOAcceleratorES"))`
up to 300 times with `usleep(100000)` in between, then carries on the same way
whether a service was found or not. There is no Apple GPU, so it always ran
the full 30 s. Each sleep is 100 ms, which is why no wait timer caught it.

0184 publishes an empty `IOAcceleratorES` service from `B2LMali::start` (off
with `b2l_accel_stub=0`). It has none of Metal's device properties.

Tools added for this, all under `b2l_slow=1`: `B2L SLOWSEND`, `SLOWSYS`,
`SLOWSEMA`, `SLOWRECV`, `MAINBT`, and `out/analysis/symbt.py` and `disas.py` for
the shared cache.

### 0184 result (`tests/plans/check.txt`)

| | 0176 | 0184 |
| --- | --- | --- |
| First iOS frame | 115 s | **76 s** |
| Eight frames, lock screen up | 137 s | **117 s** |
| GPU client open (backboardd) | ~82 s | 65 s |
| Selector 74 to the next framebuffer call | 31 s | 1 s |

The kernel logged `IOAcceleratorES stub published` at start. The translator
ran (`GPU: self-test passed, translator running and hooked`). Lock screen,
home screen and Settings captured correctly. One run so far.

Together, 0180 (no bring-up pauses at GPU open, CPU boost from about 30 s)
and 0184 (no Metal poll) bring the first frame about 39 s earlier.

## Keyboard: Spotlight's arbiter connection times out

Plans `keyboard-app`, `keyboard-pill-log` and `keyboard-warm` on 0184:

- **Settings' search field:** the keyboard appears and is still up at 12 s.
  Keyboard input in apps works. The light keyboard has no key caps, and the
  floating search bar is missing: both are glass/material layers that the
  software path does not draw (most of those draws are CPU fallbacks).
- **Spotlight (Search pill):** the dark keyboard is drawn correctly at 2 s and
  gone by 6–8 s. Later opens of the same Spotlight process show the field
  with a cursor and no keyboard at all.

The unified log (logs only reach disk if the plan idles before its restart;
the export's `uuidtext/*` has to be moved to the archive root for the
decoder) gives the order:

| Time from InputUI's arbitration | Event |
| --- | --- |
| −24 ms | Spotlight starts arbitration; SpringBoard takes a `KeyboardManagement.message` assertion on it |
| 0 ms | InputUI starts arbitration. Spotlight reports main-thread hangs of 0.34, 0.66 and 1.15 s ("overlaps extended launch") |
| +48 ms | Spotlight only now receives `keyboardArbiterClientHandle` |
| +118 ms | SpringBoard: `[Spotlight handle] timed out with 1 assertions remaining, disconnecting`; Spotlight: `XPC connection interrupted`; keyboard hidden |
| +142 ms | Animated dismissal of the search screen |
| +168 ms | `spotlightMemoryBG` assertion: a consequence, not the cause |

So the keyboard is lost because Spotlight answers the arbiter too late while
it cold-launches under load. The boot-time CPU load is 75–92% until about
160 s, mostly identityservices (about 7.8 s of every 10, 6.6 s of it in the
kernel, few syscalls) and dasd. 0185 adds page faults and context switches to
the CPU profile, and samples identityservices' thread PCs.

### Why Spotlight answers late (0185–0186)

Opening Spotlight at about 220 s, with the system idle, still loses the
keyboard, so boot load is not the trigger. Once opened, Spotlight itself uses
about 11 s of CPU per 10 s. `trace Spotlight` shows one thread making
`faccessat` (466) about 12,000 times a second, every one failing with ENOENT on
`SFSymbols.framework/CoreGlyphsPriority.bundle/mic…` variants. The symbol is
in both catalogs (as `microphone.fill`; `mic.fill` is its alias).

The stack of that thread (0186 added a user backtrace to `B2L TRACE SAMPLE`):

```
_UIImageCollectImagePathsForPath           faccessat probes
-[UISystemKeyboardDockController configuredGlyphWithName:]
-[UISystemKeyboardDockController updateDockItemsVisibilityWithCustomDictationAction:]
-[UISystemKeyboardDockController updateDockItemsVisibility]
NSNotificationCenter post
-[UIDictationController postNotificationName:userInfo:]
-[UIDictationController dictationConnnectionDidChangeAvailability:]
-[UIDictationConnection dictationConnnectionDidChangeAvailability:]
```

So dictation availability reports a change hundreds of times a second, and
each report reloads the keyboard dock's microphone glyph on the main thread.
That keeps Spotlight from answering the keyboard arbiter in time.

Side finding: identityservices' boot-time CPU is big-number arithmetic in
libcorecrypto (`cczp_power_ws`, `ccn_gcd_update_ws`), apparently key
generation on every boot. The profiler's system/user split is unreliable on
this platform: that is user code but is counted as system time.

### The loop, end to end (0187–0188)

32-frame stacks of Spotlight's busy threads (sampler threshold lowered to 2000
calls, so `kevent_id` was sampled too):

```
AFNetworkAvailability _notifyObservers            (reports "changed")
 → AFDictationConnection networkAvailability:isAvailable: → _availabilityChanged
 → main queue: _tellSpeechDelegateAvailabilityChanged
 → UIDictationConnection/UIDictationController → NSNotificationCenter post
     ├ UISystemKeyboardDockController updateDockItemsVisibility
     │    → configuredGlyphWithName: "mic" → ~16 failing faccessat probes
     └ SPUISearchHeader updateDictationButtonEnabledStatus
          → AFDictationConnection dictationIsAvailableForLanguage:synchronous:
          → forcedOfflineDictationIsAvailableForLanguage:synchronous: (sync wait)
          → … AFNetworkAvailability addObserver:
```

From the disassembly of AssistantServices (23G90):

- `-[AFNetworkAvailability addObserver:]` calls `_startObservingAvailability`
  when the observer is the first one **or `_notifyToken == -1`**.
- `_startObservingAvailability` registers
  `notify_register_dispatch(nwi_state_get_notify_key(), &token, queue, block)`
  (`com.apple.system.SystemConfiguration.nwi`); on failure the token stays -1.
- `_availabilityChanged` calls `_updateState` (`nwi_state_copy`, interface
  flags) and only marks itself initialized when the token is valid. Until then
  every call notifies all observers as a change.

So, if that registration fails, every availability query restarts
observation, which reports a change, which queries availability again:
an endless loop on Spotlight's main thread. The keyboard arbiter's messages
wait behind it, time out, and Spotlight loses the keyboard.

Not yet known: why `notify_register_dispatch` fails for the nwi key in
Spotlight. Signal-type registrations in the same process succeed
(`Registered notify signal … (0)`), and configd does post
`com.apple.system.config.network_change.nwi`. Next: trace Spotlight's
notifyd registration messages and their status in the kernel, or check
whether dispatch-type (Mach port) registrations fail generally.

Possible ways around it, untested: turn dictation off in the prepared root
(`com.apple.assistant.support` / keyboard preferences, so the search header
and dock never query availability), or make the nwi registration succeed.

## Keyboard fixed: the root cause was a missing preference (0189–0191)

- 0189 logged failed `mach_port_construct` calls: 82, all in libxpc's
  `_xpc_try_mach_port_construct` when re-deriving a connection port. None in
  Spotlight; not the cause.
- 0190–0191 added a per-destination Mach send histogram (and backtraces) for
  traced processes. Each loop pass sent one XPC message to kbd
  (`setEnabledDictationLanguages:`) and one AppleKeyStore `io_connect_method`
  (device lock state), with no notifyd traffic, so the notify-token theory was
  wrong too.

The trigger, from AssistantServices 23G90:

```
-[AFDictationConnection forcedOfflineDictationIsAvailableForLanguage:synchronous:]
    if (_offlineLanguages == nil) {
        _offlineLanguages = [[AFPreferences …] offlineDictationStatus] keysOfEntriesPassingTest:…];
        dispatch_async(callbackQueue, ^{ [self _availabilityChanged]; });  // → delegate
    }
```

`offlineDictationStatus` reads `Offline Dictation Status` from
`com.apple.assistant.support`, which is never written on this phone. So the
cache stays nil and every availability query announces a change, and every
observer (the keyboard dock, `SPUISearchHeader`) queries again.

Fix, in `scripts/prepare-ios-root.py` and applied to the root image (delta
flash, about 2.5 minutes):

- `com.apple.assistant.support`: `Offline Dictation Status = {}`
- `com.apple.keyboard.preferences`: `DictationLanguagesEnabled = {en_US: true}`
  (kbd never stored the value Spotlight kept writing) and
  `DidShowContinuousPathIntroduction = true` (the one-time card, image not yet
  updated)

Result (`tests/plans/keyboard-spin5.txt`): Spotlight uses 0.5–4.5 s of CPU per 10 s
once at launch and then idles (it had used 11 s per 10 s). The keyboard
is up at 2 s and stays active. Spotlight's suggestions header now renders.

Testing notes: the first boot after a root flash shows a "Swipe up to open"
lock screen that ignores the plan's swipe. Unlocking is more reliable with
three rounds of `key home` and a swipe.

## Scrolling artifacts: capture tearing (0192)

`scroll-gpu2` / `scroll-cpu2` (Settings flings, three captures per fling) on
0191 showed duplicated and missing rows, on the GPU path and also on the CPU
path, so they were not a translator problem. `b2l_fb_capture` read panel
memory without waiting for a copy in progress, so a capture could mix two
frames.

0192: the capture claims the copier (`fBusy`) like a swap does, waiting for a
running copy and holding off the next one while it reads. Both runs repeated
on 0192: all 18 frames on each path are clean.

What remains visible while scrolling is the floating search bar: its glass
background is not drawn, on either path, so rows show through "Search". That
is the software renderer's missing material/backdrop, the same as the light
keyboard's key caps.

### Glass: Reduce Transparency (0192, root image)

iOS 26 glass materials are drawn only with Metal; CA's software renderer leaves
them out on both paths (`why=7`, kind not handled, is the CPU fallback, and the
CPU-only run looks the same). `scripts/prepare-ios-root.py` now turns on
Reduce Transparency (`com.apple.Accessibility`
`EnhancedBackgroundContrastEnabled = true`; Settings > Accessibility >
Display & Text Size), so UIKit uses opaque backgrounds instead of glass.
Applied to the root image with `DidShowContinuousPathIntroduction` (delta flash).

`tests/plans/glass-check.txt` (after `warmup.txt`, since the first boot after a
root flash ignores the unlock swipe):

- Light keyboard (Settings search field): key caps and keyboard background drawn.
- Settings, scrolled: opaque title bar; nothing shows through the bottom
  search area. The search pill's rounded outline is still not drawn.
- Spotlight: keyboard still up at 9 s, no slide-to-type card.

## Lock screen (0192–0193)

The 0192 unified log, from a lock-screen plan that idles before restarting:

- CollectionsPoster: `IOSurface creation failed: 0xE00002C7` 44 times, then
  `decodeImageImp failed`. Our IOSurface rejected every surface with
  `IOSurfacePlaneInfo` (planar YCbCr, used by the image decoders).
- MercuryPosterExtension (iOS 26's default poster, which also hosts the
  lock-screen time view): `couldn't set up coordinator:
  WallpaperCoordinatorError.unavailable`, then "trying to update environment
  for a coordinator that isn't there" on every update.

0193 supports planar surfaces. From IOSurface.framework 23G90 (it copies the
lock result to client+0x70): plane count at result+0x58, then one 0x98-byte
entry per plane from result+0x88. Each entry has width +0, height +8, offset
+0x18, bytes per row +0x20, size +0x28, bytes per element (u16) +0x30, and
element width and height (u8) +0x32/+0x33. 0x88 + 20 × 0x98 = 0xc68, the
result size. `tests/test_graphics_boundaries.py` checks a two-plane 4:2:0
layout (and the surface and framebuffer test stubs were brought up to date).

On 0193, chronod creates planar surfaces (`planes 2 … -> 0x0`) and
CollectionsPoster's IOSurface and decode errors are gone. The lock screen is
still black without a clock: Mercury renders with Metal, and there is no Metal
device. Next: a non-Metal poster (Collections/photo) as the lock screen.

## identityservicesd disabled (root image)

The 0193 log: identityservicesd generated its messaging identity 121 times in
one boot ("Generating identity …"). Each attempt made big-number keys (the
libcorecrypto `cczp_power_ws` time seen in the profiles) and then failed on a
keybag-protected P-256 key (`SecKeyCreateRandomKey … -26276`, "Failed to
generate a P-256 Key with access control"). iMessage/FaceTime registration
cannot work here (no activation, no network), so
`scripts/disable-unsupported-daemons.py` now also disables
`com.apple.identityservicesd`. Applied to the image by an in-place write of
launchd's `disabled.plist` (still root:root 0644) and a delta flash.

`tests/plans/perf-check.txt` after `warmup.txt`: identityservicesd is no longer
in any 10 s profile, and no new busy process replaces it. Settings, the light
keyboard and Spotlight's keyboard render as before. Idle load is 6% at 238 s.
dasd still uses 7–10 s of CPU per 10 s from about 100 s to 180 s.
