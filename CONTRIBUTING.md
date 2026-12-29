# Contributing to Revanta for TB-J706F

Use the [issue chooser](https://github.com/DegreeCode/android_kernel_lenovo_TB-J706F/issues/new/choose)
for regressions, build failures and proposals. Report security or device
safety concerns through [SECURITY.md](SECURITY.md).

## Preparing a change

- Target `next`. Give the affected subsystem and the last working revision
  if known. For backports, link the upstream commit and describe local
  adaptations. Preserve attribution and license notices.
- Describe changes to interfaces, configuration defaults and module
  dependencies. Identify any required device tree or ROM revisions.
- Exclude generated images, modules, private keys, proprietary binaries,
  device identifiers and per-device calibration.

## Verification

Check the diff with `git diff --check` and use `scripts/checkpatch.pl` for
kernel patches. Run the applicable [host suites](scripts/tb-j706f/README.md)
and record the profile, toolchain and test results. For a modular build,
follow the [ROW packaging and guest checks](scripts/tb-j706f/PHASE4.md).

Report signature verification, guest initialization and hardware behavior
separately. Include failed module names and exit codes. A successful QEMU
boot cannot establish physical display, audio or wireless operation.
Hardware access is optional when submitting a report.
