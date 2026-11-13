# Build 0151: plan-selected syscall tracing

Status: booted; traces landed. Contains everything in [build 0150](build-0150.md).

A plan line `trace NAME` makes `b2l_diag_syscall` log every failing syscall of
processes whose `p_comm` is NAME, from the moment the plan loads, which is
before launchd. Up to four names, 3,000 records each:

```
B2L TRACE: PosterBoard pid=253 tid=2340 sys=245 err=25 a0=0x6 a1=0xc0084a44 a2=0x16fcdd7d8 a3=0x0 path=
```

For the path-based calls (open, stat, access, fsctl, getattrlist, the `*at`
forms and others) the path is copied in.

## Device result

| Process | Finding |
| --- | --- |
| PosterBoard | `ffsctl` (245) cmd `0xc0084a44` = `APFSIOC_MARK_PURGEABLE`, ENOTTY, 108 times. Fixed in [0152](build-0152.md). |
| kbd | `LinguisticData` asset bundles missing (ENOENT) |
| Spotlight | SF Symbols `mic.fill` probes, keyboard image cache misses, and `__mac_syscall` (381) call 4 failing with ENOENT 274 times |
| All | `csops_audittoken` (170) ERANGE: a size probe |
