# Build 0155: sandbox extensions for poster extensions, clean tile writes

Status: built, not yet booted. Contains everything in [build 0154](build-0154.md).

## Sandbox extensions

0153 runtime: ExtensionKit's extension issue requests failed with ENOTSUP
when it set up PosterBoard's extensions:

```
B2L EXT ISSUE: class=- type=1 flags=0x30000 error=45
B2L EXT ISSUE: class=com.apple.assets.read type=0 flags=0x30000 error=45
B2L EXT ISSUE: class=com.apple.tcc.kTCCServiceMediaLibrary type=0 flags=0x0 error=45
```

Each extension then logged "Failed to consume sandbox extension", and the
lock-screen clock, which the ClockPoster extension draws, is missing.

The development provider now issues all three:

- **Non-file types 1–8** (type 1 is a Mach service name) are recorded as class
  `0x100 + type`, with a non-empty printable name. They are read-only.
- **`com.apple.assets.read`** is a read-only file class.
- **`com.apple.tcc.kTCCServiceMediaLibrary`** is a TCC root class, like Photos.

As before, the records are bookkeeping for an unconfined provider and grant
nothing by themselves. Host test: `tests/test-sandbox-extensions.py`.

## Clean tile writes (`b2l_gpu_ui_mode=4`)

A batch's first quad copies the destination's existing pixels into the tile
buffer over the batch bounds. Render target word 1 bit 31, Clean Pixel Write
Enable, writes back even tiles that no primitive reached, with the clear
colour. If the keep quad is lost for a tile row, that row turns black: the
16-row, tile-aligned band from 0153. Mode bit `0x4` clears bit 31 so such tiles
keep their memory. It is opt-in until the A/B runs confirm it.
