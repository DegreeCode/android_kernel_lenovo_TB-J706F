## Change and motivation

<!-- Identify the subsystem, symptom, root cause and intended behavior.
Link any related issue or upstream commit and explain changes made for this backport. -->

## Build and compatibility

<!-- Give the release, defconfig, toolchain, DT profile and driver modes.
Describe any UAPI, module ABI, device tree or companion ROM changes. -->

## Verification

<!-- Check only what you ran. Include before/after results, failures, skips and remaining risks. -->

- [ ] Ran the relevant host tests and checked the patch with checkpatch
- [ ] Built the affected profiles and verified the packaged Image.gz size and DT tables
- [ ] Verified matching module versions, signatures and dependency order for modular builds
- [ ] Ran QEMU and recorded the guest suite, exit code, loaded count and any failed modules
- [ ] Tested on physical TB-J706F hardware and recorded firmware and observed behavior

## Safety and distribution

- [ ] Reviewed effects on data integrity, power, thermals and security settings
- [ ] Excluded proprietary blobs, build outputs, signing keys, personal data and calibration files
- [ ] Updated relevant documentation and preserved upstream notices
