# Build 0152: purgeable files on HFS, boot arguments from plans

Status: booted; the purgeable fix is active. The plan boot-argument path
faulted; fixed in [0153](build-0153.md). Contains everything in
[build 0151](build-0151.md).

## Purgeable files

PosterBoard marks its store files purgeable with `APFSIOC_MARK_PURGEABLE`
(`_IOWR('J', 68, uint64_t)`). HFS answers ENOTTY, and PosterBoard then gives up
on the whole store (`createNewStoreCoordinatorWithPath … errno=-1`), so there is
no poster.

Patch 0065: in `fsctl_internal`, that one command returning ENOTTY on an HFS
volume becomes success, with the flags returned unchanged. Purgeability only
lets the system reclaim the space later, so nothing is lost by ignoring it.

```
B2L HFS: APFSIOC_MARK_PURGEABLE accepted as a no-op
```

The lock screen is still black: the poster extensions also fail to consume
their sandbox extensions, and the large clock digits are missing on both the
GPU and CPU paths.

## Boot arguments from plans

`bootarg KEY=NUMBER` appends to the boot arguments when the plan loads. In
0152 it wrote the loader's command line in place. That page is read-only by
then, and the kernel died before its first log flush. The watchdog brought the
phone back to TWRP in 156 s.
