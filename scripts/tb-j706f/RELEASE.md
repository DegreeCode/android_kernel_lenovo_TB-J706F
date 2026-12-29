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
