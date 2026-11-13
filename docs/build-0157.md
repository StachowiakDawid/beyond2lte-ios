# Build 0157: no clean tile writes (broke the GPU self-test)

Status: booted, but **the GPU path never ran**. Clearing bit 31 for every pass
also changed the kernel's clear job, and the boot self-test failed:
`run=0 job done … bad_pixels=4181760`. backboardd was not given the translator,
so every 0157 run drew on the CPU. Its band and soak results say nothing about
the GPU. [0159](build-0159.md) moves the change into the translator. The
opt-in A/B in 0155 is the valid evidence for the fix. Contains
everything in [build 0156](build-0156.md): the 16-row band log in the
translator and 16-character trace names.

## The band

On the GPU path, every unscrolled Settings frame had a black band at rows
2464–2479: 16 rows, tile aligned, full width.

| Run | Bands in 6 Settings frames |
| --- | --- |
| 0154, GPU | 6 |
| 0154, GPU, no batch joining | 6 |
| 0154, GPU, shadow only | 0 |
| 0154, CPU only | 0 |
| 0155, GPU | 3 |
| 0155, GPU, Clean Pixel Write off | **0** |

A batch's first quad copies the destination's existing pixels into the tile
buffer over the batch bounds. Render target word 1 bit 31, Clean Pixel Write
Enable, writes back even tiles no primitive reached, with the clear colour, so
a tile row where that quad was lost turned black. In the 0155 opt-in run with
the bit clear, GPU frames matched the CPU reference pixel for pixel; the only
differences were the cursor blink and the status-bar minute. This build
cleared it in `b2l_mali_clear_job`, which was the wrong place (see Status).

Why the quad is lost in that one tile row is still open. The 0156 `C` lines
show that every batch crossing the row is a single tall textured draw: up to
the full 2904 rows, with only the keep quad besides.

```
B2L GPU UI: C bounds=0,0-1440,2904 of 1440x2904 draws=1 quads=2: 0,0-1440,2904t50
B2L GPU UI: C bounds=1344,160-1440,2752 of 1440x2904 draws=1 quads=2: 1354,174-1440,2751t50
```

So the tiler drops both primitives for tile row 154 when it bins tall
primitives. With Clean Pixel Write off that row keeps its old pixels rather
than going black. The draw's own content is still missing in that strip, which
would show only where the content changed. Next experiment: restrict the
tiler hierarchy mask (`tiler[2] = 0xff`, all levels) and look for missing rows.

## Keyboard: InputUI is suspended about 30 ms after launch

From the 0156 unified log, on the first Spotlight open:

| Time | Event |
| --- | --- |
| +1.37 s | Spotlight's assertion launches InputUI. SpringBoard posts keyboard willShow/didShow. |
| +1.39 s | `startArbitration`; the remote-keyboard scene gets SpringBoard as parent. InputUI briefly becomes UserInteractiveNonFocal. |
| +1.42 s | Every assertion on InputUI is dropped. RunningBoard: `running-suspended`, "Suspending task". |
| +1.46 s | SpringBoard: "[remote-keyboard] Removing parent scene". |
| +1.51 s | Keyboard willHide/didHide; "Focused scene identity did change to: (null)". |

InputUI logs only at launch, including "RTI service will pause and wait for
scene to be foreground". Its `SystemUIScene` never becomes foreground, and at
SpringBoard start the scene logs "updated settings were not derived from the
scene's previous settings". Later keyboard requests reach a suspended
InputUI. The open question is why keyboard focus moves to no scene 100 ms after
arbitration starts. Candidates are backboardd's event deferring and focus
rules, and how the scene's foreground state is derived.

## Lock screen

PosterBoard now creates its store, and ExtensionKit's issue requests succeed,
including `com.apple.pluginkit.plugin-service` (type 1). Generic type-3 issues
without a resource are accepted since this build. The poster still does not
draw:

- MercuryPosterExtension logs "trying to update environment for a coordinator
  that isn't there" 281 times.
- SpringBoard reports "Poster scene is not ready for snapshotting (mid-update)".

## Device result (CPU path only, see Status)

- **Soak** (`tests/plans/soak-settings.txt`): 20 iterations of unlock, open
  Settings, scroll down and up, and Home. All 215 steps succeeded, and Settings
  opened every time (16–23 frames after each tap), with no crash, panic or
  watchdog reset. This is valid evidence for the CPU path's stability.
- **First Settings frame:** 2.5 s after the tap it shows only the status bar.
  That is the app's first launch.

`b2l-device.py test` now reports whether the self-test passed and the
translator ran, and warns when a GPU plan did not exercise the GPU.

## audiomxd spins on the Bluetooth audio plugin

In the 0156 boot, audiomxd wrote 1,225,452 log records. Its BTAudioPlugin
loops on:

```
Starting BTAudioPlugin -> Register audio plugin connection with bluetoothd
-> [com.apple.BTAudioHALPlugin.xpc] failed to do a bootstrap look-up: No such process
-> XPC server error: Connection invalid -> Invalidating all audio devices
```

That is 174,576 rounds in one boot, probably a CPU core held for the whole
run. `com.apple.bluetoothd` is disabled (`disable-unsupported-daemons.py`)
because it crash-loops without a Bluetooth controller, and that removes the
service the plugin keeps looking for. The fix belongs on the root: keep
audiomxd from loading the BT HAL plugin, rather than re-enabling bluetoothd.

## Corrections to 0153

- **Search key colour.** The grey search key is not GPU-specific: the CPU path
  shows it grey too while the field is empty. The blue key in the 0153 CPU
  run came from a different keyboard state.
- **Keyboard.** The keyboard appears on the first Spotlight open after boot
  and is missing on the second and third, on every path, CPU only included.
  InputUI starts once and does not crash.
