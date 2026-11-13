# Build 0158: tiler hierarchy experiment

Status: booted, but like 0157 the GPU self-test failed, so the translator never
ran and the experiment was void. It was repeated on [0159](build-0159.md).

Mode bit `0x8` (`b2l_gpu_ui_mode`) restricts the tiler hierarchy mask from
`0xff` (all bin levels) to `0x0f` (16–128 px bins). The question: does binning
tall primitives at the large levels lose tile row 154?
