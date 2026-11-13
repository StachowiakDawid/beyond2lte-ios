# Build 0159: clean tile writes off for translator passes

Status: booted for four runs. In every run the self-test passed and the
translator ran and was hooked. Contains everything in [build 0158](build-0158.md).

The kernel's clear job and boot self-test again use Clean Pixel Write
(render target word 1 bit 31). The backboardd translator clears the bit on its
own passes, which always start with a keep quad over their bounds.
`b2l_gpu_ui_mode=4` keeps the bit, for comparison.

## Device result

| Run | Settings frames with the 16-row band |
| --- | --- |
| GPU, default | **0 of 6** |
| GPU, mode 4 (old behaviour) | 6 of 6 |
| GPU, mode 12 (old behaviour + 16–128 px bins) | 4 of 6 |

- **Against the CPU reference** (`b2l-compare.py` against 0154 CPU): Settings
  frames are pixel-identical. The only differences are timing: the text cursor,
  the status-bar minute, and Wi-Fi's "Off" label appearing.
- **Hierarchy mask:** restricting it does not remove the lost tile row, so
  large-bin binning is not the root cause. Why the tiler drops both primitives
  in tile row 154 for tall single-draw batches is still open. With Clean Pixel
  Write off, that row keeps its previous pixels.
- **GPU soak** (`soak-settings.txt`, 20 iterations): all 215 steps succeeded.
  Settings opened every time (12–24 frames after each tap), with no crash,
  panic or watchdog reset.

## Keyboard: SpringBoard drops Spotlight's keyboard connection

From the 0156 unified log, anchored on InputUI's `startArbitration` (t=0):

| Time | Event |
| --- | --- |
| −17 ms | Spotlight starts arbitration and becomes the active input destination (then `active:Y wantedState:Enabled`). backboardd sets the keyboardFocus deferring rules to Spotlight's search screen. |
| +65 ms | SpringBoard takes a scene assertion on Spotlight's search screen. |
| +91 ms | SpringBoard drops it and takes a `spotlightMemoryBG` assertion: it now treats Spotlight as background, although the search screen stays visible. |
| +111 ms | `assertionWillInvalidate` |
| +119 ms | SpringBoard cancels its own `KeyboardManagement.hosted` peer connection to Spotlight (`xpc_connection_cancel`). The arbiter: "Failed to access … Spotlight", `focusRequestedHandle:(null) (connectionInvalidated)`, then keyboard willHide/didHide and "Focused scene identity did change to: (null)". |

So no process crashes, and this is not a kernel IPC failure. SpringBoard's
search-presentation logic decides Spotlight is gone, and the keyboard follows.
InputUI is suspended once no assertion holds it.

`tests/plans/keyboard-paths.txt` (0159): opening Spotlight by tapping the
Search pill shows the keyboard at 3 s, and it is gone at 7 s. The swipe-down
route showed none at 3 s. The dismissal is not gesture-specific; its timing
varies from about 100 ms to several seconds. Next step: trace why SpringBoard
backgrounds the search screen (`spotlightMemoryBG`), and test a text field
inside an app. The `tap 720 2520` meant for Settings' search field hit the
StandBy row instead.
