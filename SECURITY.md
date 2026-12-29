# Security policy for Revanta on TB-J706F

## Reporting a concern

Keep sensitive details out of issues, pull requests and build logs. Contact
the maintainer through an established private channel. If you need one,
ask the maintainer for a private contact in an existing issue or pull request
without describing the issue. If GitHub offers **Report a vulnerability**
under **Security**, you can use that form.

Privately provide the affected release or commit, configuration, subsystem
and observed impact. Identify whether the result came from a host check,
a QEMU guest or a physical tablet. Stop testing if data or hardware could
be at risk.

## Scope

This policy covers Revanta backports, board drivers, module signing,
packaging and changes to kernel isolation or data integrity. Development
takes place on `next`. The Android 10 and 11 branches are reference archives.
For an upstream Linux issue, see the [kernel reporting guidance](Documentation/admin-guide/security-bugs.rst).

Never send signing keys, device identifiers, credentials, factory
calibration, DRM material, raw memory dumps or proprietary firmware.
