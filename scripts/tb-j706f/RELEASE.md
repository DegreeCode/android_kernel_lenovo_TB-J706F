# Revanta ROW release files

Keep the kernel, device trees and modules from one build together.
The downloadable Image.gz contains the kernel only. The ROW module
bundle contains its matching configuration. Neither file is an Android
boot image. Never distribute a test ramdisk assembled from stock images.

| Release | Corresponding source | Build inputs |
|---|---|---|
| 4.14.357.revanta.2026.12.1 | [bb2b4b7b1](https://github.com/DegreeCode/android_kernel_lenovo_TB-J706F/tree/4.14.357.revanta.2026.12.1) | [Baseline build](https://github.com/DegreeCode/android_kernel_lenovo_TB-J706F/blob/4.14.357.revanta.2026.12.1/scripts/tb-j706f/README.md) with REVANTA_BUILD=1 and the bundled config. The eleven raw modules are unsigned. |
| 4.14.357.revanta.2026.12.25 | [638830393](https://github.com/DegreeCode/android_kernel_lenovo_TB-J706F/tree/4.14.357.revanta.2026.12.25) | [Modular build](https://github.com/DegreeCode/android_kernel_lenovo_TB-J706F/blob/4.14.357.revanta.2026.12.25/scripts/tb-j706f/PHASE4.md) with REVANTA_BUILD=25, DT_PROFILE=row and `RELEASE_SEP=.`. Use the bundled .config. All 44 modules are signed. |
| 4.14.357.revanta.2026.12.26 | [4.14.357.revanta.2026.12.26](https://github.com/DegreeCode/android_kernel_lenovo_TB-J706F/tree/4.14.357.revanta.2026.12.26) | [Modular build](https://github.com/DegreeCode/android_kernel_lenovo_TB-J706F/blob/4.14.357.revanta.2026.12.26/scripts/tb-j706f/PHASE4.md) with REVANTA_BUILD=26, DT_PROFILE=row and `RELEASE_SEP=.`. Use the bundled .config. All 44 modules are signed; bundle includes `COPYING` and `NOTICE`. |
| 4.14.357.revanta.2026.12.27 | [4.14.357.revanta.2026.12.27](https://github.com/DegreeCode/android_kernel_lenovo_TB-J706F/tree/4.14.357.revanta.2026.12.27) | [Modular build](https://github.com/DegreeCode/android_kernel_lenovo_TB-J706F/blob/4.14.357.revanta.2026.12.27/scripts/tb-j706f/PHASE4.md) with `REVANTA_BUILD=27`, `DT_PROFILE=row` and `RELEASE_SEP=.`. Use the bundled `.config` and all 44 matching signed modules. |
| 4.14.357.revanta.2026.12.28 | [4.14.357.revanta.2026.12.28](https://github.com/DegreeCode/android_kernel_lenovo_TB-J706F/tree/4.14.357.revanta.2026.12.28) | [Modular build](https://github.com/DegreeCode/android_kernel_lenovo_TB-J706F/blob/4.14.357.revanta.2026.12.28/scripts/tb-j706f/PHASE4.md) with `REVANTA_BUILD=28`, `DT_PROFILE=row` and `RELEASE_SEP=.`. Use the bundled `.config` and all 44 matching signed modules. |
| 4.14.357.revanta.2026.12.29 | [4.14.357.revanta.2026.12.29](https://github.com/DegreeCode/android_kernel_lenovo_TB-J706F/tree/4.14.357.revanta.2026.12.29) | [Modular build](https://github.com/DegreeCode/android_kernel_lenovo_TB-J706F/blob/4.14.357.revanta.2026.12.29/scripts/tb-j706f/PHASE4.md) with `REVANTA_BUILD=29`, `DT_PROFILE=row` and `RELEASE_SEP=.`. Use the bundled `.config` and all 44 matching signed modules. |
| 4.14.357.revanta.2026.12.30 | [4.14.357.revanta.2026.12.30](https://github.com/DegreeCode/android_kernel_lenovo_TB-J706F/tree/4.14.357.revanta.2026.12.30) | [Modular build](https://github.com/DegreeCode/android_kernel_lenovo_TB-J706F/blob/4.14.357.revanta.2026.12.30/scripts/tb-j706f/PHASE4.md) with `REVANTA_BUILD=30`, `DT_PROFILE=row` and `RELEASE_SEP=.`. Use the bundled `.config` and all 44 matching signed modules. |
| 4.14.357.revanta.2026.12.31 | [4.14.357.revanta.2026.12.31](https://github.com/DegreeCode/android_kernel_lenovo_TB-J706F/tree/4.14.357.revanta.2026.12.31) | [Modular build](https://github.com/DegreeCode/android_kernel_lenovo_TB-J706F/blob/4.14.357.revanta.2026.12.31/scripts/tb-j706f/PHASE4.md) with `REVANTA_BUILD=31`, `DT_PROFILE=row` and `RELEASE_SEP=.`. Use the bundled `.config` and all 44 matching signed modules. |

For these builds set REVANTA_YEAR=2026 and REVANTA_MONTH=12.
The .25 binary build used the tree at 8e21afa3e with build number 25.
The .25 tag adds guest and host tests and documentation to that tree.
Rebuilding generates a new signing identity. Use the newly signed modules
with the matching rebuilt kernel.

The 261s log previously associated with .1 has uncertain boot provenance.
Its Q6, SM6150 audio and WLAN messages and shutdown time do not match the
candidate run. A DropBox header alone cannot identify that boot. Leave
the warning count unverified until the image digest, release, per-boot
identifier and timestamps agree.

## Build 31 verification

The standalone ROW release is `4.14.357.revanta.2026.12.31`. The package
uses `Image.gz` (16,455,210 bytes, 289,238 bytes below the 16,744,448-byte
ROW limit). It decompresses to the same 39,550,992-byte ARM64 Image.
The 8,724 embedded header entries have numeric UID/GID 0, empty owner
names and timestamps of zero.

Static and build checks passed for 98 FCM 7 options, 40 linked
functions, 15 base DTBs, 32 DTBO entries, 44 signed modules (3,381
versioned imports, 55 direct dependencies, 44 load plans and 32 audio
modules) and all 112 kernel host unit tests.

The GT7386 gets a one-time delayed check for a cleared static watchdog
marker after resume. A live controller with the expected ID and idle
command can rearm the marker without masking input. Normal watchdog
recovery remains active. The WLAN changes synchronize multicast filters
and notify system PM early of a pending SNOC wake. AC108 stays idle
unless a microphone route requests it.

The SMB5 driver releases a stale BC1.2 DCP vote after a guarded PD
handoff and restores the fallback on the same cable if PD stops.
Extended source capability queries retain the 24-byte userspace format.

A separate LineageOS 24 (Android 17) build using
`4.14.357-revanta.2026.12.31` with `CONFIG_RD_XZ=y` passed boot, AVB,
VINTF and OTA verification and booted on a TB-J706F after a system
update. Both builds require their own 44 signed modules. Physical testing
of the exact standalone download remains pending.

## Build 30 verification

Use the packaged `Image.gz` (16,455,592 bytes, 288,856 bytes below the
16,744,448-byte ROW limit). The package uses `libdeflate-gzip -12` and
decompresses to the same 39,550,992-byte ARM64 Image. All 8,724 entries
in the embedded header archive use numeric UID/GID 0, empty owner names
and timestamps of zero.

Static and build verification passed for 98 FCM 7 options, 40 linked
functions, 15 base DTBs, 32 DTBO entries, 44 signed modules (3,379
versioned imports, 55 direct dependencies, 44 load plans and 32 audio
modules) and all 97 kernel host unit tests. A matching LineageOS 24
(Android 17) build using `4.14.357-revanta.2026.12.30` with
`CONFIG_RD_XZ=y` also passed boot, AVB, VINTF and OTA verification.
Physical device testing of the exact standalone download remains
pending.

## Build 29 verification

Use the packaged `Image.gz` (16,456,384 bytes, 288,064 bytes below the
16,744,448-byte ROW limit). The package uses `libdeflate-gzip -12` and
decompresses to the same 39,550,992-byte ARM64 Image. All 8,724 entries
in the embedded header archive use numeric UID/GID 0, empty owner names
and timestamps of zero.

Static and build verification passed for 98 FCM 7 options, 40 linked
functions, 15 base DTBs, 32 DTBO entries, 44 signed modules (3,379
versioned imports, 55 direct dependencies, 44 load plans and 32 audio
modules) and all 97 kernel host unit tests. A matching LineageOS 24
(Android 17) build using `4.14.357-revanta.2026.12.29` with
`CONFIG_RD_XZ=y` also passed boot, AVB, VINTF and OTA verification.
Physical device testing of the exact standalone download remains
pending.

## Build 28 verification

Use the packaged `Image.gz` (16,453,416 bytes, 291,032 bytes below the
16,744,448-byte ROW limit). The package uses `libdeflate-gzip -12` and
decompresses to the same 39,550,992-byte ARM64 Image. All 8,724 entries
in the embedded header archive use numeric UID/GID 0, empty owner names
and timestamps of zero.

Static and build verification passed for 98 FCM 7 options, 40 linked
functions, 15 base DTBs, 32 DTBO entries, 44 signed modules (3,379
versioned imports, 55 direct dependencies, 44 load plans and 32 audio
modules) and all 97 kernel host unit tests. A matching LineageOS 24
(Android 17) build using `4.14.357-revanta.2026.12.28` with
`CONFIG_RD_XZ=y` also passed boot, AVB, VINTF and OTA verification.
Physical device testing of the exact standalone download remains
pending.

## Build 27 verification

Use the packaged `Image.gz` (16,452,029 bytes). Kbuild's initial gzip
stream exceeded the ROW limit. The package uses `libdeflate-gzip -12`
and decompresses to the same ARM64 Image. The embedded header archive
uses numeric UID/GID 0, empty owner names and timestamps of zero.

Both .26 and .27 booted on QEMU virt and loaded 42 of 44 modules.
The module check exits 3. The guest had no platform devices bound to
`msm_11ad` or `icnss`, and `wil6210` and `wlan` failed initialization.
All 44 signatures verified. Display stability and Wi-Fi on Android 17
still require a physical device test.

## Corrections for existing downloads

The original .1 and .25 SHA256SUMS files cover the image and module
archive only. Verify the separately attached COPYING and NOTICE against
the corresponding four-file checksum list when available. Do not
substitute a newer NOTICE for the one attached to those releases.

The .26 ownership statement does not cover the embedded headers correctly.
All 8,723 entries in its embedded kheaders archive carry UID/GID
1000:1000. The .1 image also has 5,272 such entries. New modular builds
check ownership, names and timestamps on the archive embedded in Image.

The .26 Android 17 T5 boot showed screen corruption and repeated DSI
FIFO underflows. The diagnostic console also recorded repeated
vendor.media.omx aborts and a WLAN startup timeout followed by unload.
Android 17 runtime and display stability remain unverified. The .25
stock Android 11 RAM test does not qualify this combination.

## Materials for redistribution

New bundles staged by `phase4.py` include `COPYING` and `NOTICE` at the
package root and cover both in `SHA256SUMS`. Supply these files separately
for existing archives and standalone kernels.

- Supply [COPYING](../../COPYING), [third-party notices](NOTICE) and
  equivalent access to the exact source, local changes, configuration and
  build and installation scripts with the binaries. Preserve the notices
  and modification history in the source. Link these materials from the
  same release as the standalone kernel and the module archive.
- Preserve the [audio notices](../../techpack/audio/NOTICE). The
  [Apache license](lineage24/LICENSE) covers the integration files marked
  Apache-2.0. Keep the applicable upstream notices with Android patches.
- The .25 WLAN sources include [cds_regdomain.c](../../drivers/staging/qcacld-3.0/core/cds/src/cds_regdomain.c)
  and [cds_regdomain.h](../../drivers/staging/qcacld-3.0/core/cds/inc/cds_regdomain.h).
  Both carry an ISC grant followed by an attribution-only statement
  and earlier terms on unmodified materials and downstream disclaimers.
  Preserve all three blocks. The files match the qcacld-3.0 revision
  `8355370420f2697b0be7d463a34e0f34ab892305`. See the [source comparison and license scope](WLAN.md) for the grants,
  attribution terms and 25 supporting files without individual headers.
- The Silicon Motion notice correction follows
  [upstream 81e0da7](https://github.com/torvalds/linux/commit/81e0da703fdba1ee126868bf8350592c79cdba13).
- Check the released archive and nested kernel headers for private paths,
  owner metadata, private keys, device calibration and proprietary payloads.
  Publish SHA-256 checksums alongside the final files. Preserve any prior
  signed artifacts when adding notices as separate release materials.
