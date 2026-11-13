# Build 0156: band diagnostics, longer trace names

Status: booted for the lock-screen and artifact plans. Contains everything in
[build 0155](build-0155.md).

- **Band log.** The translator logs, at most 40 times per boot, every batch
  whose bounds cross rows 2464–2479: the bounds, the draw and quad counts, and
  up to 16 draw rectangles with textured or solid and the blend equation:

  ```
  B2L GPU UI: C bounds=x0,y0-x1,y1 of WxH draws=N quads=M: x0,y0-x1,y1t2 ...
  ```

- **Trace names.** Plans accept trace names of up to 16 characters, the full
  `p_comm` (for example `ClockPosterExten`). Shot names stay at most 15.
