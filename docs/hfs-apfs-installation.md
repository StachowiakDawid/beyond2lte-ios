# Native installation on HFS versus an APFS port

## Result of 2026-12-23: the apps go to /Applications, not through the installer

The staging check for APFS is only one of three gates, and removing it alone
would install nothing. From the shipped 23G90 binaries and the card's own logs:

1. **Processor.** All 50 staged apps list `arm64e` in
   `UIRequiredDeviceCapabilities`. SystemAppMigrator asks installd
   (`-[MICapabilitiesManager checkCapabilities:withOptions:error:]`, which asks
   MobileGestalt); a mismatch makes `markAppAsNotAllowed:` store state 6. This
   is where the 50 entries with state 6 come from, not from HFS. That the
   mismatch is `arm64e` is read from the code and the Info.plists; the old log
   does not name the capability.
2. **File system.** `MIStagingManager` refuses anything but APFS (below).
3. **Signature.** installd verifies removable system apps ad hoc and against the
   kernel's trust cache. This kernel has none, and the page hashes no longer
   match: the programs were converted for this CPU (arm64e-precompile.md).

At the end of a run the migrator deletes whatever is left in
`/private/var/staged_system_apps`. That is how the full apps disappeared from
the phone after the failed run of 0099. The source image on the Mac has them.

iOS registers whatever it finds in `/Applications` (`_scanAppsDirectory:`)
without capability, signature or trust-cache checks, and
`-[MIBundle isDeletable]` expects removable system apps there. Settings and
Phone work this way. So 48 of the 50 apps were copied to `/Applications` (boot
33: the owner confirms Safari and Maps); no
Apple service is changed or injected. Left out: Image Playground (needs
`DeviceSupportsGenerativeModelSystems`) and Apple Vision Pro
(`LSInstallByDefault` is false). The apps cannot be deleted from the home screen.

`out/metal-boot/card-volume.py` (not in git) does it from TWRP: it fetches only
the volume's structures into a sparse image, macOS adds the files there, and
only changed blocks go back. It refuses to write if a block that was in use
would be overwritten or released. The two LaunchServices databases (`*.csstore`)
were renamed to `*.b2l-before-apps` so that iOS builds them again.
Undo: `card-volume.py restore DIR out/backups/<serial>/before-system-apps`,
but only **before iOS has run again** on the card. It has since boot 33, so the
saved structures no longer fit; the apps would have to be removed as files.

### Plug-ins inside the apps (2026-12-24)

The apps were registered, but not their plug-ins: `lsd` runs the capability
check on every extension (`-[MIBundle _filterExtensionBundles:forValidationFlags:]`)
and dropped them all, 643 times "Device capabilities do not match requirements:
arm64e = 0". Hence white widgets.

MobileGestalt derives `arm64e` from `host_info(HOST_PREFERRED_USER_ARCH)`, for
which XNU returned the CPU's own subtype. Patch 0082 returns `ARM64E` there
(`b2l_user_arm64e=0` turns it off; `HOST_BASIC_INFO` is unchanged). Two caches
hold the old answer:

- The MobileGestalt cache. The kernel moves it aside once
  (`b2l_profile_cache.h`, v3). Editing `CPUArchitecture` in its `CacheExtra`
  has no effect: `arm64e` is stored computed, in the packed `CacheData`.
- The LaunchServices databases, renamed from TWRP to `*.b2l-before-plugins*`.

The start that rebuilds the databases takes 150 s to the first picture
(198 s once the plug-ins count) instead of 85 s, and app icons stay blank for a
minute or two. Boot 54: 11 refusals left, none for `arm64e`; the Shortcuts,
Batteries and Screen Time widgets show their content.

The sections below are the older analysis.

## Current evidence

The shipped23G90 MobileInstallationHelperService rejects /private/var/ on HFS
with MIInstallerErrorDomain166 in MIStagingManager. Its inspected method tests
for apfs explicitly before deriving a volume-UUID staging location. No legacy
switch surrounds that test. The0099 migration found50 candidates, returned
false and installed0 applications. It also selected desired-state6/uninstalled
for many entries; filesystem compatibility is not proven to be the only issue.
0100 did not retry that installation; its retained receipt is from0099.

## HFS route

A real HFS-compatible staging implementation is technically plausible but is
not implemented or validated yet. Merely accepting a filesystem name would not
supply missing operations. Required investigation and validation:

1. Preserve native eligibility, consent, signature and desired-state decisions.
2. Derive a real HFS volume identity and confined staging roots with the same
   ownership, permissions, no-symlink and cross-volume checks.
3. Use actual file copying when clone operations are unsupported, preserving
   contents, modes, ownership, supported xattrs and hard-link relationships.
4. Handle publication, rename/exchange, interruption and cleanup with supported
   atomic HFS operations and durable flushes. Investigate every subsequent
   APFS-specific ioctl and unsupported protection-class request encountered.
5. Test fixture installs and interruption recovery before a separately bounded
   device trial. Retain the current one-attempt receipt until the actual cause
   is addressed and a new trial is explicitly selected.

The current driver already supports journaled root writes and a scoped native
regular-file exchange path. It represents unencrypted FileProtectionNone;
it cannot claim encrypted protection classes. These are useful building blocks,
not proof the entire iOS26 installer works on HFS.

## APFS route and current project cost

Apple documents APFS cloning, snapshots, space sharing and atomic safe-save
features: https://developer.apple.com/documentation/foundation/about-apple-file-system
Apple describes APFS as proprietary:
https://support.apple.com/en-ca/guide/security/seca6147599e/web

The current built kernel has no working APFS filesystem driver. Formatting a
volume would not add one. Native APFS driver integration and writable mount,
flush, interruption and boot validation must precede any migration of device
data. The current HFS volume is not an in-place conversion experiment.

| Area | Impact of an APFS root/data migration in this port |
| --- | --- |
| Native installer | Could satisfy the observed filesystem-type gate; remaining API, desired-state and capability failures still need testing. |
| Boot/root mount | Current USERDATA HFS discovery and HFS driver path must be extended or replaced; boot can regress until tested. |
| Native-code cache | SYSTEM can remain HFS. Root identity, CNID/VFS_VGET lookup, replay/apply guards and undo binding need an APFS design. Existing records cannot simply be rebound to new IDs. Already translated file bytes could be retained by a verified content-preserving migration. |
| Recovery logs/tools | The current read-only raw-volume catalog reader understands HFS, not APFS. Logs remain files but retrieval would require a new reader or compatible mount. |
| Data and rollback | Requires a verified complete backup, a separate staged APFS layout and a restore plan; it is not a BOOT-only update. |
| CPU, UFS, display, touch | Existing hardware support is not inherently lost by choosing APFS; driver validation must still cover the new storage workload. |
| Speed and RAM | No measured comparison exists on this port. APFS neither guarantees faster UI nor inherently fixes NULL colorspaces or missing rendering features. |

Recommendation for the current checkpoint: retain HFS and first map/test the
staging and copy contracts. A full APFS port is a larger independent storage
bring-up. The recommendation is an engineering judgment from current source,
runtime and tool dependencies, not a completed HFS installation solution.
