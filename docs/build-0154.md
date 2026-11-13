# Build 0154: GPU translator switches for A/B runs

Status: booted; A/B results are in [0155](build-0155.md). Contains everything in
[build 0153](build-0153.md).

The Mali info call now returns a fourth value, the `b2l_gpu_ui_mode` boot
argument, read at call time. The translator in backboardd reads it when it
starts, so a plan's `bootarg b2l_gpu_ui_mode=N` reaches it.

| Bit | Effect |
| --- | --- |
| `0x1` | Draws never join an open batch (behaviour before 0148) |
| `0x2` | Nothing is presented from the GPU; shadow comparison only |
| `0x4` | Tiles that no primitive reached are not written back (0155) |

```
B2L GPU UI: translator: mode 0x1 no-join
```

## Artifact plans

`tests/plans/artifacts-{gpu,nojoin,nolive,cpu}.txt` open Spotlight 3 times
(keyboard and search-key colour) and Settings 6 times (bands). Each check
starts with Home and an unlock swipe, so a failed step cannot derail the rest.
