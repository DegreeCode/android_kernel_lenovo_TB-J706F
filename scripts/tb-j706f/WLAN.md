# Wireless source and redistribution evidence

This record applies to the Revanta ROW kernel source and in-tree host
drivers. It covers the .25 source at `6388303936e1`. The .1 release
predates the WCN3990 import. Both releases include the separate wil6210
module. No vendor firmware, board calibration or original vendor module
is licensed by this record.

## Source comparison

The [CodeLinaro manifest](https://git.codelinaro.org/clo/la/la/vendor/manifest/-/blob/35425fcb4cc6e78b649ed522171d2279df8ef6d6/LA.UM.9.1.r1-16400-SMxxx0.QSSI14.0.xml#L72-74)
pins the following revisions. Compare the indicated subtrees, including
build files. Use the manifest revision for qca-wifi-host-cmn. Its similarly
named release tag resolves to the qcacld tree.

| Directory under drivers/staging | Upstream revision | Files | Identical bytes | Whitespace only | Other changes |
| --- | --- | ---: | ---: | ---: | ---: |
| qcacld-3.0 | [8355370420f2697b0be7d463a34e0f34ab892305](https://git.codelinaro.org/clo/la/platform/vendor/qcom-opensource/wlan/qcacld-3.0/-/tree/8355370420f2697b0be7d463a34e0f34ab892305) | 828 | 701 | 124 | 3 |
| qca-wifi-host-cmn | [5aaf90880672251593118349026c0b0e5693a560](https://git.codelinaro.org/clo/la/platform/vendor/qcom-opensource/wlan/qca-wifi-host-cmn/-/tree/5aaf90880672251593118349026c0b0e5693a560) | 905 | 792 | 111 | 2 |
| fw-api/fw | [d0dd031c1ba1bb112c9ecc328e81682fed14ceb6](https://git.codelinaro.org/clo/la/platform/vendor/qcom-opensource/wlan/fw-api/-/tree/d0dd031c1ba1bb112c9ecc328e81682fed14ceb6/fw) | 42 | 38 | 4 | 0 |

The integration changed qcacld Kbuild, Kconfig and wlan_hdd_main.c,
a documentation example in qdf_types.h, and thread handling in
qdf_threads.c. See `9e37f57fe` (2026-12-27) and `c2600423b` (2026-12-28).
The regulatory-domain source and header match the pinned upstream bytes.

## Terms and scope

- Of 1,775 imported files, 1,747 carry the [ISC permission](https://opensource.org/license/isc)
  to use, copy, modify and distribute, subject to retaining the copyright
  and permission notices. Some also carry prior or additional notices.
  The [firmware API directory](../../drivers/staging/fw-api/fw) contains
  interface headers. Historical references to proprietary terms in those
  files precede the assignment described in the headers.
- [cds_regdomain.c](../../drivers/staging/qcacld-3.0/core/cds/src/cds_regdomain.c#L1)
  and [cds_regdomain.h](../../drivers/staging/qcacld-3.0/core/cds/inc/cds_regdomain.h#L1)
  both provide the ISC grant first. Line 20 explicitly identifies the
  retained notifications and licenses as attribution only. The subsequent
  historical text discusses unmodified materials and downstream
  disclaimers. Preserve all of it as supplied. The attribution statement
  is material to reading that text and gives no basis to impose extra
  restrictions on the whole kernel.
- dfs_cac.c, dfs_zero_cac.h and utils/sys/queue.h carry BSD-style terms.
  ol_rx_defrag.c also carries BSD-style terms alongside its ISC notice.
  Preserve their copyright statements, conditions and disclaimers with
  binary distributions. The [notices](NOTICE) include these blocks and
  group identical ISC grants with their distinct copyright statements.
- The other 25 files contain build rules, configurations and documentation
  (20 in qcacld and five in the common tree). They lack individual license
  headers. No standalone project license was found at the pinned roots.
  Keep these files with the source and retain their provenance. Their
  independent licensing status is unconfirmed. Do not label every file
  in these imports ISC or infer a blanket license from the
  [module license tag](https://docs.kernel.org/process/license-rules.html#module-license).
- Supply the kernel [COPYING](../../COPYING), [notices](NOTICE), matching
  source, build inputs and scripts as described in [RELEASE.md](RELEASE.md).
  Source availability alone does not establish the rights to redistribute
  unrelated vendor material.
