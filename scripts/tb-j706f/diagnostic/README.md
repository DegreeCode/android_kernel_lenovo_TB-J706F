# TB-J706F Wi-Fi RAM diagnostic

This is a one-shot bring-up test for the 6 GiB ROW SDMMAGPIEP board with
MSM ID 366 and board ID 34. It is separate from the Android 17 system
kernel. The default profile has no Android, shell, ADB, display, storage, network or audio
drivers. It intentionally has no kernel charger or thermal management.
Use only in a controlled, attended setup with a recovery plan. Do not
flash the result. A successful run on one firmware does not guarantee automatic reset on other builds.

## Build and check

Use an empty output directory with an ARM64 LLVM toolchain, host GCC,
Python 3 and QEMU 10. The kernel build uses the in-tree UAPI headers.

```sh
out=../out-ramdiag
diag=scripts/tb-j706f/diagnostic
bash "$diag/build.sh" "$out"
python3 -B "$diag/test-vm.py" "$out/arch/arm64/boot/Image-row.gz" \
    "$out/diag.cpio" "$out/vm"
```

The default profile uses CPU 0. To test all eight CPU interfaces, pass
`smp` as a second argument to `build.sh` with a fresh output directory.
Run the same VM command with that output. It detects the profile.
The VM tests an untrusted external ramdisk and command line, a rejected
memory layout and an emergency reset with a stalled PID 1. Only the
temporary VM copy contains the stalled program. It never enters the
packaged image. The SMP profile also rejects a four-CPU fixture.

Keep the diagnostic output separate. Normal builds have
CONFIG_TB_J706F_RAM_DIAG disabled. A dedicated configuration removes the
block layer and loadable modules, forces a fixed command line and uses the
embedded initramfs even when an external ramdisk is present. The four
entries are dev, console, kmsg and a static init. PID 1 never calls mount.
It checks its identity, the kernel release, RAM and the monotonic timer,
then requests a normal restart. The original OS may subsequently mount
its usual filesystems.

## ROW placement

Only the diagnostic packaging step uses `Image-row.gz`. The loader's
legacy arm64 image offset is 512 KiB. The outer header uses that offset
and a single branch skips 1536 KiB of padding to the original Linux Image.
The inner kernel starts at the next 2 MiB boundary without writing to
memory or changing its boot arguments. Both entry paths keep KASLR.
The selftest checks the decoded branch, footprint and inner image.

## Handoff

Firmware must select a matching Lenovo base DTB and apply its ROW overlay.
Never apply a downstream overlay to the new SM7150 Linux board tree.
The diagnostic filters the incoming FDT before Linux scans memory or
enumerates devices. It verifies the model, CPU, memory, interrupt, timer,
PSCI and console layout. It replaces the tree with a minimal built-in
description, retaining reserve map entries and a bounded RNG seed.
The QEMU path has distinct checks, addresses, serial output and PSCI
conduit. The native test exercises the tablet path with a merged DTB and
the firmware-provided identity and memory fields modeled separately.

The tablet uses a private L2 per core and a shared L3. The QEMU fixture
uses a shared unified L2 above the split L1. Before issuing PSCI CPU_ON,
the SMP profile validates each CPU's affinity and enable method. The
tablet uses affinity IDs in steps of 0x100. The virtual IDs step by one.
PID 1 verifies CPU affinity before and after a short timed sleep on every
core, ending on CPU 0. The diagnostic adds a ttynull
console for standard file descriptors while kernel logs still go to
ramoops and, on virt, PL011. With CPU idle, suspend and CPU hotplug
disabled, this profile leaves PSCI suspend coordination as firmware set
it. The normal Android kernel retains the existing PSCI policy.

No matching tree means no normal boot path. The early rejection path
attempts a firmware reset if a supported PSCI conduit is present.
The boot CPU arms a pinned ten-second timer before secondary CPU
startup. It requests an emergency restart if the diagnostic stalls. The kernel panic timeout is three seconds. None of these
can recover a hang before their prerequisites are available.

The only diagnostic output on the tablet is the existing 256 KiB
ramoops console window at 0xfff40000. This can replace its previous log.
On the next normal boot read only the matching markers from
console-ramoops-0. Expect `J706F-DIAG-v2` for the single CPU and
`J706F-DIAG-v3` for SMP. In SMP mode require both
`SMP online=8 mapped=8` and `CPU-TIMERS-8-PASS`. Verify IMAGE-MOD-2M is zero, CACHE reports three levels
and four mapped leaves on the tablet, and CONSOLE-PASS precedes
PID1-ARM64-RAM and TIMER-PASS. PASS-RESTART records the request, not proof of a successful
return. A missing marker is inconclusive. Do not infer a successful boot
from a dark screen or a USB disconnect.

## Diskless ACK interface test

For the optional v4 profile use `bash "$diag/build.sh" "$out" ack` in a new
output directory. Run the same VM test with `"$out/stage.cpio"` in place
of `diag.cpio`. This profile starts with the ACK GKI configuration and
the board fragment. It retains the arm64 hardening and Android Binder
and BPF interfaces. It removes block devices, loadable modules, PCI,
USB support, SPMI, I2C, audio, display, CPU frequency control, idle
drivers and system suspend. It does not certify a generic kernel binary.

The board path validates the downstream firmware against the normal
native template before selecting the restricted test tree. A direct
native tree cannot enable normal device probing in this profile. The only
physical RAM banks exposed to the test kernel are 80 MiB at 0x80000000
and 256 MiB at 0xa2000000. A 512 MiB virt guest models both banks at
different addresses. The separate RAM console is unchanged. Check the
physical layout afresh before any attended test.

The built-in CPIO adds one empty directory for a memory-only Binder
filesystem. PID 1 checks its protocol, an anonymous array BPF map and
memfd, without a shell, storage, networking or persistent files. Expect
the v3 sequence with the prefix `J706F-DIAG-v4` and additional
`BINDER8-PASS`, `BPF-MAP-PASS` and `MEMFD-PASS` markers immediately after
`CPU-TIMERS-8-PASS`. A pinned 20-second software timer covers the longer
initialization, subject to the same early-hang limitations. A late
software reset cannot recover from a fault before timer initialization.

## Diskless display and touch diagnostic

**Experimental. The initial hardware test stopped before the test UI
and required a manual restart. Do not reuse the initial image.** The
follow-up configuration leaves the unneeded AOSS endpoint disabled
together with its mailbox and excludes the CE1 and GPU SNOC DVM clock
gates from GCC registration. Driver initialization tracing is enabled
only for this diagnostic. None of these changes proves that the cause
of the stop has been isolated.

Build the dedicated profile using a separate output directory.

```sh
out=../out-screen
diag=scripts/tb-j706f/diagnostic
bash "$diag/build.sh" "$out" screen
python3 -B "$diag/test-screen.py" "$out/test-ui" --preview
python3 -B "$diag/test-vm.py" "$out/arch/arm64/boot/Image-row.gz" \
    "$out/screen.cpio" "$out/vm"
```

The physical boot must pass the ROW loader, memory map and panel
selection checks. The kernel then chooses an embedded board tree with
80 MiB and 256 MiB of working RAM, two MIPI DSI links and an EDO RM69380
panel. Only the I2C bus with the GT7386 is active. The display and touch
supplies stay at their device-specific voltages. The diagnostic keeps
firmware clocks and power domains that have no test consumer. It does
not change CPU speed or configure the charger.

There are no block storage drivers or loadable modules. No shell or
filesystem mounts are used by PID 1. The CPIO contains the static init
and only the console, log, DRI and event nodes and directories. PID 1
requires the Goodix controller name, bus and axis range before reading
input. It never persists raw input or framebuffer data. Only this
dedicated profile lifts the userspace kmsg rate limit so that progress
markers can be read from the reserved console after returning to ROW.

On the tablet, tap the four corner targets and the center, then use two
fingers at once. Keep fingers away from the power button. An illuminated
pattern and a completed five-target test require separate confirmation.
A successful modeset or page flip alone cannot establish panel output.
The test runs for up to 50 seconds, with a short completion screen.
On a missing display it attempts a restart after a bounded wait. A
90-second kernel timer is a last resort if the kernel is still able to
service interrupts. Early faults can still require manual recovery.

QEMU virt uses a separate RAM-only simple framebuffer and no Goodix
controller. Its VIRTUAL-OUTPUT and VIRTUAL-KMS-PASS markers cannot
substitute for a physical DSI-READY, PAGE-FLIP-PASS, GOODIX-READY,
TARGETS-5-PASS and MULTI-PASS sequence. Never flash these images.

## Power and clock isolation

Use the `power` build profile with its own output directory. This mode is
for a single attended diagnostic on a matching 6 GiB ROW tablet. It has
no storage or input nodes, display stack, external module loader, USB,
radio, PMIC GPIO children or userspace shell. The static PID 1 never
mounts a filesystem. During the test a blank display and no ADB are
expected. Never flash a RAM diagnostic.

The full board is used only to validate the firmware handoff. The
separate runtime tree limits Linux to the same low 80 MiB and additional
256 MiB as the ACK RAM test. It describes the command database, PDC,
RPMh RSC, clocks and domains, two banks of regulator metadata, the SPMI
arbiter and the PM6150L revision devices. No client explicitly enables
a regulator, sets an output voltage, requests a performance level or
programs a charger. GCC registers only GPLL0, its even output and the
three CPUSS AHB path clocks. The normal GCC writes to multimedia gates,
DFS setup and peripheral power switch initialization are omitted.

The `J706F-DIAG-v6` records distinguish binding a provider from merely
registering its driver. Follow retries through the last event for each
of CMDDB, PDC, RSC, RPMHCLK, RPMHPD, GCC, REG-A, REG-C and SPMI.
Check both PMIC READY lines and pair each SPMI BEGIN with DONE. The
virtual machine uses its own firmware tree and must report zero
physical providers. A normal CPU timer or restart result alone cannot
certify the hardware paths. An unfinished interval narrows the area
of investigation but cannot identify the exact faulting instruction.

A pinned 25-second CPU timer requests a reset on a stalled test. It
cannot recover failures in firmware, pre-timer setup or interrupt
delivery. Confirm a change of boot ID and restoration of the original
kernel and partition hashes separately after power-on.

## RAM diagnostic v7 for pin controller registration

Build with the `pins` profile in its own output directory. The kernel
uses the `power` configuration and physical tree as a base. Only the
SM7150 TLMM and the PM6150L GPIO controller at USID 4 are added as
physical devices. The TLMM build selects the SCM library. The restricted
tree has no SCM device. The virtual machine uses the existing power test
tree with neither controller present.

All 120 TLMM lines, including UFS reset, and all 12 PMIC GPIOs are
reserved. There are no pin states, hogs, or GPIO consumers. This keeps
the GPIO core from automatically querying TLMM directions. The PMIC
driver still reads each pad's configuration during discovery. The
diagnostic logs only pad indices and progress. It does not test output
levels, pin multiplexing, interrupt delivery or wake events.

On the tablet, look for these `J706F-DIAG-v7` messages in the RAM console.

* TLMM reports MAPPED, PINCTRL and RESERVED lines=120.
* PMIC-GPIO reports READ pin=1 through pin=12, PINCTRL and RESERVED lines=12.
* Each controller must reach BOUND and the provider count must be 11/11.
* Check the eight CPU timers, PASS-RESTART and the actual return to the
  original kernel separately. PASS-RESTART alone only covers PID 1.

The same 25-second fallback timer, block-free configuration and temporary
boot restrictions as the power profile apply. Do not flash this image.

## RAM diagnostic v8 for RPMh interconnect initialization

The `icc` profile extends the pin test with the ten SM7150 RPMh
interconnect providers and one shared BCM voter. The camera virtual
fabric is a child of the system NoC. Camera devices, display, SMMU,
UFS, other clients and the separate OSM L3 controller remain absent.

Adding nodes and synchronizing providers would normally submit boot
and idle bandwidth requests. This isolated kernel leaves the existing
firmware votes in place. It neither queues BCM votes nor sends RPMh
batches or invalidates the request cache from the interconnect driver.
It rejects hardware QoS descriptors. The image checker requires the
real command database and ICC registration calls and rejects hardware
transfer and QoS access from the relevant driver objects.

On hardware check all of the following in the reserved RAM console.

* Look for the v8 tag, VOTES-OFF and 24 distinct ICC BCM names.
* Check for all 22 platform bindings, including the original eleven.
* Expect 127 nodes added, 127 synchronized, 190 resolved links and
  zero graph errors. Only the final sync traverses links with resolved
  destination providers.
* Verify pin reservations, all CPU timers, the actual restart and
  return to the original system as in v7.

This test establishes provider registration and topology only. Bandwidth
requests, transfers under load and suspend transitions remain untested.
Use a temporary boot only. Never flash this image.

## RAM diagnostic v9 for firmware SMMU handoff

The `smmu` profile adds one read-only application MMU-500 monitor to
the consumer-free v8 tree. The ROW firmware declares `qcom,skip-init`.
The normal driver can rewrite stream routes during probing and reset,
and its shutdown path disables translation. This test leaves those
paths out, including the regular IOMMU provider and all DMA clients.

Check the original SMMU range, skip-init flag, display reference and
splash reservation before switching trees. Map just the first 4 KiB
of GR0 with a read-only device mapping. No GPU SMMU, translation table,
context bank, fault register or buffer content is inspected.

The monitor checks ID registers, global control, 79 stream match slots
and routing registers for valid slots. It rejects incompatible layouts.
Only counts are logged. The MDP count measures translated stream matches
overlapping the firmware's display ID set. It cannot establish which
stream is in use or which memory is visible.

Require both matching snapshots, the SMMU binding, all v8 checkpoints
and a real return to the installed kernel. The second snapshot is read
on the normal restart notifier before device shutdown. PASS-RESTART
alone is insufficient. UNCHANGED covers only the sampled registers at
the two observation points. This test does not transfer SMMU ownership,
validate DMA or establish that the ordinary driver's reset is safe.
Use temporary boot only. Do not flash the diagnostic.

## RAM diagnostic v10 for ARM SMMU boot mapping import

Build the `handoff` profile separately. This uses the 6.18 ARM SMMU
platform driver with strict DMA defaults. Only the isolated ROW
compatible is accepted. Run common configuration discovery on the
same read-only GR0 page as v9. No context banks or translation tables
are CPU-mapped. The test driver stops before writable mapping, platform
quirks, reset, fault registration or publishing an IOMMU provider.
Power management and shutdown paths that would rewrite device state
are excluded. Other kernel profiles retain their own probe behavior.

Following the original driver in `android12`, retain a firmware
reference to each active translated stream and reserve its context.
Check every entry before publishing any. Keep each route's ID, mask,
privilege configuration, context index and reference count. A shared
bank is counted once. Reject unsupported or overlapping input. The
original allocator is tested only on a copy of the reserved bitmap.

On QEMU virt, require HANDOFF VM-PASS for a simulated MMU-500, including
overlap, invalid index, shared bank, duplicate import and lost reference
cases. No physical binding may occur. On hardware require HANDOFF READY,
matching HANDOFF reports at import and restart, all 23 device bindings,
unchanged GR0 snapshots and a return to the installed kernel. Confirm
that the occupied and free bank counts sum to the hardware ID count.
Do not use the virtual result to certify a hardware handoff.

This profile does not attach DMA clients, release firmware references,
switch live page tables or exercise real display output. It is for
temporary boot only and must not be flashed.

## RAM diagnostic v11 for the display controller IOMMU link

The `mdp` profile imports the firmware mappings as in v10 and exposes
one MDSS client to the Linux IOMMU core. The device tree supplies the
original display stream ID and mask. The diagnostic MDSS driver never
maps controller registers or enables display clocks. The platform
domain represents an existing translated stream. No identity mapping,
new page tables, DMA submission or display output are part of the test.

Select exactly one inherited stream entirely contained in the MDSS
range. A subset stays a subset. Keep every other route pinned, including
any sharing its context bank. Acquire the client reference before
dropping the firmware pin. The held state has two references. The
attached state has one and must have a real group and platform domain.
On restart unbind the client, unregister the provider and return the
reference to firmware before comparing the v10 tables and GR0 again.

Require the client to be BOUND at the 24-device checkpoint and UNBOUND
after PASS-RESTART. Require the ordered MDP markers MATCH, HOLD, CLIENT,
LINKED, FIRMWARE and RESTORED, followed by SMMU UNCHANGED. The two
QEMU endpoints lack hardware resources and exercise the same OF,
group, attach, client and release paths against RAM. Never accept their
results in place of a physical boot. Use temporary boot only.

## RAM diagnostic v12 for retained display resources

The `splash` profile keeps the MDSS firmware stream from v11. Validate
the two DSI windows, display clock controller, GDSC and six CTL offsets
against the ROW handoff. Preserve the 23 MiB boot image reservation and
1 MiB DFPS reservation outside test RAM. Never map their contents.

Check live GCC branches and require stable, manually powered MDSS
before sampling local clock gates. Use the Linux common clock framework
to hold software references to running branches only. These references
check existing state and do not program hardware. There are no PLL,
regulator, panel, reset, brightness or DMA operations in this driver.

Require both DSI scratch indicators and active DSI routing with staged
layers before reporting ACTIVE and ADOPTED. SKIPPED means a prerequisite
was absent. In that case inspect STATE to identify the stopping point.
Read the status again and drop the clock references before releasing
the MDSS client. Compare the SMMU state and check the actual return to
the installed kernel separately.

The ARM64 VM checks synthetic clock, power and display state and the
reference lifecycle. This test does not prove that pixels were visible
or perform a DRM modeset. Keep touch disabled. Never flash this image.

On the ROW GCC display AHB branch only, bit 1 selects hardware clock
gating. With an asserted enable, an idle clock-off indication is valid
in this mode. The first v12 image did not check this mode. Check the
AHB hwcg marker on subsequent images. The running bitmap preserves the
instantaneous state. AHB ACTIVITY indicates a change in the idle bit
while both enable and hardware gating stayed set. Any other gate,
mode or power change still fails the comparison.

## Earlier display diagnostics

### Previous v13 trials

The physical v13 tests attempted a mixer update on the retained
display. The panel showed only fragments of the pattern. The final
v13 trial returned -EBUSY after SNAPSHOT-OK, before CTL PREPARE. That
code combined a changed mixer, a failed DSI status check and a busy
link. Its log cannot distinguish these cases. The current image
checker rejects historical v13 through v18 images.

### v14 hardware observation

On the ROW tablet the first sample found both links busy. The tenth
sample, logged about 51 ms later, found both idle. All sampled mixer
comparisons matched. The previous pre-write check would have rejected
the first sample and accepted the last with the same stable mixers.
This explains a reproducible way to get -EBUSY. The exact release
time and the v13 display artifacts remain unresolved.

### Prior v15 hardware result

The ROW tablet reached dual idle in 14,977 microseconds after eight
samples. After the update the DSI0 command FIFO reported underflow.
Mixer readback matched the test pattern, but the eight-second hold
never began. The panel showed a dotted line near the top of the logo.
The first restore sample still reported the fault, so no second
kickoff was issued. The test returned -EIO and automatically restarted
the installed system. Restoring MDSS references and checking the SMMU
did not restore the test mixer settings before reset.

This is a failed diagnostic retained for comparison. Do not repeat
this image on hardware. Investigate the inherited transfer and FIFO
status without further display writes before another visible test.

### v16 ROW observations

The device reported automatic refresh enabled on both interfaces.
The interval fields were 2 and 0. Both links showed six BUSY rises
and six falls in 200,227 microseconds without a software kickoff.
All 371 samples on each link had the monitored FIFO fault bits clear.
The observed start intervals were about 33 ms. This is a command
transfer cadence, not a measurement of the panel refresh rate.

The clock selectors and divider fields were unchanged between the
two snapshots. The LLCC monitor was disabled and stayed disabled.
Available DDR bandwidth is unknown. Before another active test,
review the handoff between firmware automatic refresh and manual
kickoff. The observation alone cannot attribute the v15 fault.

## RAM diagnostic v17 for a command-mode autorefresh handover

The v17 `kms` profile tested the firmware handoff in isolation.
Use attended temporary boot only. Do not flash this diagnostic.
PID 1 requests fixed DRM state on card0 without mapping or filling
the buffer. The driver leaves pixels and fetch addresses alone.
It sends no panel commands and never triggers a CTL update.

The physical gate requires CTL0, both primary mixers, the INTF1
to PP0 and INTF2 to PP1 routes, external TE on both interfaces,
and the exact previously observed automatic refresh signature.
On this ROW configuration DSI0 is the first horizontal tile. Its
INTF1 is the master. Only the external TE bit at INTF1 + 0x288 and
the automatic refresh word at INTF1 + 0x2b4 may change. ARM64 device
mappings cover whole pages, so the store sites and target offsets
are checked separately. INTF2 and both command hosts stay read-only.

Follow the ROW master sequence in sde_encoder_phys_cmd_prepare_commit()
and the write pointer test in dpu_hw_intf_disable_autorefresh().
Disconnect external TE, clear the master refresh word and wait at
least 2 ms before testing both DSI BUSY bits and both write pointers.
The drain is bounded to 84 ms. Reconnect TE while automatic refresh
remains disabled, verify a sustained pause, restore the saved refresh
word and confirm the original controls and renewed activity.

TRACK phase 0 measures the inherited state, phase 1 the pause with TE
reconnected and phase 2 the restored state. Check at least 100 ms
per phase and reject sampling gaps over 5 ms. Both active phases
require at least two observed BUSY rises per link. A pause requires
both hosts idle and both write pointers outside the active range at
every sample. Sampling can miss pulses. Reject FIFO faults, power
loss and route or mixer changes. Do not infer visible scanout from
a successful handoff.

On failure the driver attempts to undo only changes it issued, with
revalidation before each store. Unknown ownership, a faulted route or
an active transfer can prevent a safe restore. ROLLBACK reports the
register cleanup result. It cannot turn a failed test into success.
Verify the retained log and return to the installed kernel separately.

### v17 ROW hardware result

The master refresh interval field was 2 and the peer field was 0.
Both links showed three BUSY rises in the initial 100.058 ms. The
first poll 2.482 ms into the drain found both hosts idle and both
write pointers outside the active range. With external TE restored
and automatic refresh still disabled, all 131 paired samples were
idle over 100.714 ms. The saved configuration matched on readback
and both links showed three rises each in the next 100.485 ms.

No monitored FIFO errors appeared. This establishes a reversible
pause on this firmware in one run. It does not test a manual frame,
a mixer update or a fix for the v15 underflow.

## RAM diagnostic v18 for a single frame during the pause

The v18 profile combined the v17 command-mode handover with
the v15 fixed pattern. Use attended temporary boot only. Never flash
this image. A loss of the display route or a FIFO fault can prevent
restoration before reset. An early stall may require manual recovery.

PID 1 prepares one 2560 by 1600 XRGB8888 buffer. The driver verifies
all pixels against the four horizontal bands. It keeps the firmware
scanout addresses and uses the upper four solid-color mixer stages.
No new display DMA mapping, panel command, brightness change, touch,
storage or audio device is required.

Measure recurring activity before stopping automatic refresh. Keep
the saved control words and mixer snapshot across enable and disable.
Require both links and both interface write pointers to remain idle
for at least 100 ms with external TE reconnected. Check both hosts
twice more and verify the stream, power, route and mixer values before
each update. Limit writes to the master TE and automatic refresh
settings, CTL0 PREPARE, FLUSH and START, and the selected LM0 and LM1
stages and operation words.

For each manual transfer, verify that both links showed activity or
new completion evidence and returned to idle with the controller
and write pointers clear. Report PREPARE and TX after polling to
avoid console delays during the transfer. A previous DONE bit cannot
prove progress. Check READBACK separately. No FIFO errors are allowed.

A successful first update starts an eight-second hold. Confirm the
actual red, green, blue and grey bands from top to bottom on both
halves of the physical display. The hold and transfer logs alone
cannot certify the visible panel output.

Keep automatic refresh off during the single guarded restoration of
both mixers. Require the original words and transfer checks to pass
before restoring the saved automatic refresh setting. Check the
returned control values and renewed activity on both hosts. Report
mixer recovery, control recovery and visible output separately.
Never retry a manual transfer after a FIFO fault or partial staging.
A failed test remains a failure even if cleanup succeeds.

### v18 ROW hardware result

The observer reported four horizontal bands in the intended order,
filling the panel. The exact center seam and the appearance of the
returned logo were not separately rated. The interval from SHOW to
RESTORE-BEGIN was 8.000132 seconds.

Both links showed three BUSY rises each before the pause and zero
in 131 paired samples over 100.070 ms after reconnecting external
TE. The two guarded transfer polls finished in 27.633 ms and
24.107 ms respectively. Both links showed BUSY and then idle on
each request. Neither request showed FIFO errors. Readback matched
the test and saved mixer images. After control restoration each
link showed three BUSY rises in 100.173 ms.

This single attended test covers the retained command-mode path and
a fixed solid-fill pattern. It does not establish that arbitrary GEM
buffers, continuous scanout or Android graphics can use the panel.

## RAM diagnostic v19 for inherited framebuffer scanout

The current `kms` profile is an attended temporary boot diagnostic.
Do not flash this image. It adds a read-only view of selected source
pipes and the inherited display context, and can temporarily change
one validated boot framebuffer in reserved volatile memory. An early
stall may require manual recovery. Touch, block storage, audio, USB
and network drivers remain excluded.

Check the restricted tree against ROW splash, dump and DFPS reservations.
Decode the two CTL mixer layers and the inherited linear RGB fetches.
Require a single contiguous 2560 by 1600 image with 10240-byte rows,
a supported channel order, and no extra planes, scaling or compression.
Pin the observed layout for the transaction. Reject source drift.
Do not derive a physical address from an untrusted buffer request.

The firmware retains the MMU-500. Verify the exact inherited display
stream, the stage 2 bypass setting and disabled stage 1 translation
before using the source offset. Only the GR1 and selected context
status pages are added to the existing read-only GR0 checks. Do not
change SMMU registers or inspect translation tables. An unsupported
source or translation must stop the test before changing the pixels.

Retain the v18 handover, with the layer mixers now read-only. After
both links stop, save the boot image in private RAM and check it
twice. PID 1 renders into a persistent XRGB8888 dumb buffer. The
driver converts the pixels into the native channel order, compares
each changed page against its last confirmed contents, copies to
the write-combined boot framebuffer and reads back the result.
Only the first and final passes verify every page. The display
engine fetches the pixels from the original address. No new client
mapping, source address, panel command or mixer stage is programmed.

SETCRTC requests frame 0. The master-only ADVANCE ioctl takes the
next sequential index, never a pointer or an address. Wait for
both DSI links to complete each request before returning to PID 1.
The test targets 32 updates at four frames per second. The image
shows a landscape, a moving marker, central alignment lines, corner
labels and counters on both sides. Confirm the two counters advance
together, the marker moves and the center is continuous. Hardware
markers cannot establish the actual appearance of the panel.

FRAME indices 0 through 31 are the test sequence and 32 is the
restored original. Require PIXELS-RESTORED, CONFIG-RESTORED and
observed recurring activity on both links. BUFFER-RESTORED alone is
memory-only cleanup and cannot establish a completed transfer.
No further kickoff or automatic refresh rearm is allowed after a
FIFO fault. Incomplete writes or a changed route can prevent full
restoration. Verify the return to the installed system separately.

### v19 ROW source layout

The first device run returned SOURCE-FAIL reason=1 before any pixel
access. A separate read-only probe observed VIG0 on LM0 and VIG1 on
LM1, both at STAGE_3 (layer field 5) with the border bit set. Each
pipe takes a 1280 by 1600 crop of the same image at x=0 or x=1280.
Both use four 8-bit channels with alpha and pixel extension enabled,
with requested sizes equal to their source sizes. The identity check
succeeded and the probe exited deliberately before buffer mapping.

The corrected profile accepts this exact additional layer pair. It
also rejects solid fill at that stage on either mixer at snapshot
and throughout the transaction. The virtual fixture models this
pair and the observed crops with a synthetic framebuffer address.

### v19 ROW hardware result

The corrected profile completed one 32-frame sequence. Each transfer
and the final boot image transfer showed activity on both links,
followed by idle with no sampled FIFO errors or underflows. The
landscape appeared, both counters matched, the yellow marker moved
clockwise and the alignment lines met at the center. The logo
reappeared before the device returned to the installed system.

The interval from SHOW to RESTORE-BEGIN was 8.002 s. Completions
were 230.815 to 346.567 ms apart, averaging 253.468 ms. The first
interval was the longest. The original pixel transfer took 20.558 ms
from kickoff to observed idle. Automatic refresh resumed on both
links and the final display and SMMU comparisons matched.

This trial exercises paced copies into the existing scanout buffer.
It does not test direct scanout of new GEM allocations, page flips at
panel refresh rate, physical synchronization within a frame, display
power cycling or the Android compositor.

## RAM diagnostic v20 for touch prerequisites

Select `touch-id` as the second argument to `build.sh` with a fresh output
directory. The profile uses `touch-id.cpio`, a separate v20 log tag and
the v7 power tree with reserved pins. The ROW handoff accepts the
Goodix device at 0x5d on SE7 only after checking the provider links,
supply, pin routing and disabled alternatives. A valid firmware
description alone cannot identify the physical part.

The installed 4.14 driver on the test tablet returned product ID 7386
twice with matching version and sensor fields. The 6.18 profile checks
the following prerequisites independently.

* Read the existing TLMM6–9 and PM6150L GPIO7 configurations twice.
  Keep the 120 TLMM and 12 PMIC lines reserved.
* Observe the five QUP1 branches, AP votes, hardware clock gating and
  the SE1 clock selection through the existing GCC provider. Reject
  inconsistent snapshots.
* Leave the shared L7C supply, CX domain, enable pin, reset, IRQ
  and serial engine untouched. There is no I2C, input or DRM client
  and no block storage or user data mount.

The PADS flag bits in ascending order are the two QUP mux matches,
the two sampled input levels, reset output mode, reset driven and
sampled high, IRQ input mode, IRQ high, gate output mode and gate
commanded high. CLOCK masks use core 2x, core, master AHB, slave AHB
and SE1 in ascending order. The rate bit indicates a recognized XO
configuration. It does not measure the I2C bus.

Expect BEGIN, PADS, CLOCK, UNAVAILABLE and END after all 11 providers
bind. A zero in the rail or CX evidence fields means unverified.
GPIO state cannot establish supply voltage, and the command database
does not establish a live performance level. The physical path never
issues a touch transfer. Observe two matching synthetic packets only
on QEMU, including negative tests for lost prerequisites and changing
version bytes. VM-PASS never counts as physical identification.

### v20 ROW hardware result

One temporary boot of the 6.18.68 touch-id profile bound all eleven
providers. Both sample sets were stable. PADS reported 76. GPIO6 and
GPIO7 sampled high but neither had the QUP mux selected. GPIO8 did
not have GPIO output mode selected. GPIO9 was an input and sampled
low. The PMIC gate did not match the expected active output setup.

The vote and running masks both read 15. The wrapper core and AHB
branches were running, while the SE1 branch had no AP vote and was
stopped. The observed DFS and divider fields alone cannot establish
a working bus clock. Do not infer the L7C voltage from these samples.

The device returned to the installed system without a touch transfer.
Any future active test needs a verified power and pin sequence, clock
ownership and cleanup before attempting the first controller read.

## RAM diagnostic v21 for L7C, CX and touch bus restoration

Build `touch-power` in a fresh directory. This profile extends v20
with power provider evidence and a reversible transaction model. Keep
the original unmodified ROW boot image and overlay available for
recovery. Do not flash the diagnostic.

The tablet uses the same reserved pin tree and no GENI, I2C or input
driver. Read the L7C request snapshot saved at provider registration
and check the CX level table against both power-domain peers. Observe
the pad and clock state twice without issuing a power, clock, pin or
touch request. Check for changes before returning to the installed
system. The L7C cache is a single registration-time record. Reading
it twice cannot detect a physical voltage change.

* L7C cache 0 means unknown, 1 disabled and 2 enabled. Selector and
  target denote a known voltage selection and a 3 V request.
* CX levels is a count. The LOW_SVS bit describes support. Enabled
  and synced use bit 0 for CX and bit 1 for the active-only peer.
* The BUS masks use bit 0 for GPIO6 and bit 1 for GPIO7. They indicate
  GPIO mux, output enable, disabled bias and the 2 mA drive encoding.
* Neither provider can certify live L7C or CX in this image.
  BLOCKED must report zero transfers. UNCHANGED requires matching
  observations and no touch configuration writes. Neither marker
  proves a direct chip read or a physical rollback.

The QEMU-only fixture exercises an SE1 vote with the wrapper already
running, a mux-only change on GPIO6 then GPIO7, two 12-byte GT7386
version reads, and reverse-order release. It checks the original
words after success and bad replies. Missing evidence denies entry.
The simulated operations have no physical register or bus backend.
Do not use request caches or a prior boot to authorize the active path.

### v21 ROW hardware result

The 6.18.68 RAM image bound all 11 providers. L7C had no cached
enable decision or voltage selection at registration. CX exposed
seven levels including LOW_SVS. Neither CX peer had a Linux enable
request or a completed state sync. These values leave the actual
voltage and operating level unknown.

The QUP wrapper and both AHB branches were running. SE1 was stopped.
GPIO6 and GPIO7 were inputs in GPIO mode at the 2 mA drive setting.
Both lines sampled high and both bias fields were nonzero. The
observation cannot distinguish the individual pull settings. Even
with proven power this would fail the mux-only model's no-bias gate.

The gate and reset checks also lacked a positive result. The two
observations matched. There were no touch configuration writes or
I2C transfers. The tablet returned to the installed system. The
direct controller read and physical restoration remain untested.

## RAM diagnostic v22 for shared power references and GPIO bias

Build `touch-bias` in a fresh output directory. This is an attended,
one-shot RAM diagnostic. It uses the v21 device set. Storage, input,
GENI and display clients remain absent. Do not flash this image.

The stock Goodix driver obtains an AVDD consumer and balances its own
regulator request. The ROW pin states use pull-ups in sleep and disable
bias in the active state. A Linux client attached after boot cannot
reconstruct a firmware vote by reading a cached voltage or level.

The diagnostic opens L7C before CX. The L7C provider and regulator
device stay pinned. An optional consumer is opened only if it will not
resolve an unknown upstream supply. A temporary software device joins
the CX domain without a performance vote. Close CX before L7C and
compare the Linux counts, pad configuration and GCC observations.

* L7C consumer describes the extra handle. Users counts enable requests.
  Holding a second reference requires an existing permanent 3 V owner.
* CX attached records domain membership. Clients excludes the temporary
  device. A runtime reference requires a synced, active Linux owner at
  a supported level and stable CX and MX state. Never resume an idle
  client or replace an unknown firmware request.
* BIAS p6 and p7 encode none, pull-down, keeper and pull-up as 0 through
  3. Reserved, free and quiet are two-bit masks for GPIO6 and GPIO7.
  IRQ ownership and inactive register state are separate checks.
* LEASE records additional power holds, independently of the open and
  close results. A physical bias change also needs an independent
  external pull-up guarantee. ROW provides no such guarantee. Do not
  infer it from an input sampled high while its internal pull is on.
* Under proven conditions the pad helper clears only one pull field,
  compares the observed state, restores the exact saved word and then
  proceeds to the other input. It must never overwrite a foreign setting.
  RESTORE with zero issued stores means a comparison without a transition.

Only QEMU creates the software regulator and power domain. Two virtual
clients exercise Linux enable and performance request aggregation and
release. The host tests exercise the guarded TLMM code with simulated
registers, including transient lows, lost stores and ownership changes.
These checks do not establish the electrical behavior of the tablet.

### v22 ROW hardware result

One attended boot of the original v22 opened an L7C regulator
consumer and attached a non-voting CX client. Both were released.
The existing Linux enable and client counts were zero before and
after the diagnostic. No additional active reference was eligible.

Both bias fields were 1 (pull-down), unlike the pull-ups in the
stock sleep state. Both lines sampled high. No conflicting interrupt
was observed. The electrical source of the high levels is unknown.
The two snapshots matched without an actual pin change. The tablet
returned to the installed system with its boot partition hashes intact.

After this measurement the provider and its validator were updated
to recognize the matched boot pull-down pair as well as the matched
sleep pull-up pair. The safety checks still apply to both. Exact
restoration of each pair was checked with synthetic registers. The
updated build was verified in QEMU only. No physical power cycling,
bias transition or live GT7386 read is claimed.

## RAM diagnostic v23 for the first L7C and CX consumer

Build `touch-owner` in its own output directory. Run this diagnostic
only as an attended RAM boot. Do not flash it. The device set matches
`touch-power`, with a fixed 3,000,000 µV L7C constraint for the stock
Goodix AVDD request. It has no always-on or boot-on property. GPIOs
remain reserved. There is no touch bus, display or storage client.

The test uses the regulator framework and runtime PM even if Linux
starts with zero active users. The two provider drivers compile out
their RPMh transmit paths in this profile. They validate the commands
and simulate completion locally. Never interpret a successful request
here as permission to turn on a clock, drive pins or start a transfer.

* On ROW the test uses the registered PM6150L and SM7150 providers.
  It requires the L7C parent handle to resolve to the dummy regulator
  and the CX domain to have its normal MX parent. The virtual machine
  uses local provider instances and synthetic tables.
* The first L7C enable generates 3000 mV followed by enable. The last
  release generates disable. The driver checks the selector, counts,
  consumer and simulated enable state at each step.
* The CX consumer requests LOW_SVS (64) while suspended. Resume takes
  MX before CX. Suspend releases CX before MX. Each transition captures
  active, wake and sleep requests in order. The driver checks all twelve
  commands and the domain, peer and client accounting.
* The RAM profile leaves the domains unsynchronized. The normal RPMh
  aggregation function therefore selects the maximum index on release
  too. The test verifies this result before discarding synthetic votes
  from the driver caches. Indices depend on the board command tables.
  A Linux reference count of zero cannot reconstruct a firmware vote.

Check BEGIN for the fixture flag and capture mode. ACQUIRE and RELEASE
report cumulative command counts. CLOSED records the independent cleanup
checks. A successful END requires exact closure and zero users. On failure,
ERROR stages 1 to 4 cover board admission, rail open, domain open and
baseline. Stages 5 to 7 cover enable, resume and acquisition checks.
Stages 8 to 11 cover suspend, disable, the release check and final closure.
Only fixture 0 can describe a board run. Neither run measures voltage.

### v23 ROW hardware result

One temporary boot reached all eleven providers. Both Linux consumers
acquired their first reference and returned to zero. The regulator
captured three commands. The CX and MX domains captured twelve, using
maximum indices 6 and 4 respectively, including on release. Both
providers passed the closing checks. No captured command reached RPMh.

The diagnostic requested restart with no kernel warnings. The installed
system booted again, with matching boot partition hashes and the same
installed L7C, CX and CX active-only requests. This leaves physical rail
control, the inherited firmware votes and touch communication unverified.

## RAM diagnostic v24 for CX and MX synchronization and L7C handoff

Build `touch-sync` in its own output directory. Use an attended RAM
boot only. Do not flash the image. The board device set and L7C
constraint match v23. Storage, touch and display clients remain absent.
Both provider drivers still intercept the power commands locally.

The runtime client requests LOW_SVS. After the initial unsynchronized
maximum, recheck both ARC tables, both parent links, all four domains
and any other Linux ownership. Reject unexpected owners before changing
the software flags. Recompute CX, CX active-only, MX and MX active-only
in that order so MX retains its higher request while CX is reduced.
The diagnostic uses the real aggregation function, without calling
the global provider synchronization routine.

* ACQUIRE checks the two regulator commands and six initial ARC requests.
  The maximum CX and MX selector indices are 6 and 4 on the tested board.
  The virtual fixture uses 6 for both.
* SYNC reports all four local sync bits, the first supported selectors
  at or above 64, the selected MX level and 18 cumulative ARC requests.
  The CX level must equal 64. Selector indices are table-specific.
* JOIN and HANDOFF overlap two independent L7C consumers. The second
  handle takes an enable reference before the first releases its own.
  Verify the individual counts, one parent reference and the 3 V target.
  Neither step may produce a regulator command.
* RELEASE checks six zero requests for CX and MX before releasing the
  last regulator user. CLOSED verifies that both providers were released
  and the original sync flags restored. Failures unwind the domain
  before the supply and report the first failed step.

The isolated boot has no Linux vote representing the critical CPU bus
clocks on the active-only domain. The regulator parent resolves to the
dummy supply. A zero command here tests software accounting only. It
cannot establish the electrical state, transfer a firmware vote or prove
that a real rail can be switched off. Never authorize hardware access on
the basis of these simulated acknowledgements.

### v24 ROW hardware result

One temporary boot reached all eleven providers. The unsynchronized
selectors were CX 6 and MX 4. Both moved to selector 2 on local sync.
The tables mapped this to level 64 for CX and 192 for MX. The virtual
fixture had selected index 3 at level 64 for both domains.

The Linux regulator counts went from zero to one, two, one and zero.
Joining and handing off kept the command count at two. The final
release brought it to three. All six final ARC requests were zero,
bringing the cumulative ARC count to 24. Both closure checks passed
and the local synchronization mask returned to zero.

The providers captured all 27 commands before transport. These values
describe Linux requests only. The diagnostic reported no kernel
warnings, and the installed system returned with matching boot hashes.

## RAM diagnostic v25 for the CPU bus active-only consumer

Build `touch-ao` in its own output directory. Use an attended RAM boot
only. Do not flash the image. The same providers and storage exclusions
as v24 apply. This profile keeps one independent runtime PM reference
alive after the temporary normal consumer has gone away.

The stock GCC describes both critical CPU bus branches as children of
the 19.2 MHz CPUSS AHB source. That source requests LOW_SVS on CX_AO.
Use the SM7150 genpd link to MX_AO and let the two ARC tables translate
the logical level independently. Check the clock framework's parent,
cached rate and two enabled critical branches before the first request
and again after normal cleanup. QEMU uses synthetic clock inputs.

1. Inspect the shared PM6150L L7C and L11C input and the BOB command
   database resource. Verify that the isolated Linux regulator still
   has a dummy parent. Repeat the check after the regulator users exit.
2. Resume the dedicated CPU bus consumer before enabling the normal
   pair. Verify six initial active-only requests and six more for the
   normal client. Both paths share the pre-sync maximum clamp.
3. Recompute the four domains. Keep both clients active during the L7C
   overlap. Dropping the normal pair must leave active and wake at the
   CPU bus floor and sleep at zero on both resources. Verify all six
   requests against the recorded commands and the provider state.
4. Close the normal client and regulator handles. Wait 250 ms to allow
   pending idle work to run. Check the retained reference, both domain
   links, the four sync flags and the clock framework again. On failure
   unwind the diagnostic consumer after the normal path. On success the
   active-only reference lasts until the RAM kernel restarts.

The two providers capture 30 domain and three regulator commands. The
submission count covers those requests only. A successful result does
not establish electrical voltage or suspend behavior. In particular,
Linux's shared input name and the presence of BOB in the command DB
alone do not establish board wiring. No BOB supply is enabled here.

### v25 ROW hardware result

All eleven providers bound. The two critical clock branches held the
same 19.2 MHz source in the Linux clock framework. A single active-only
client requested level 64. The two tables mapped CX to level 64 and MX
to 192, both at selector 2. After normal release, active and wake kept
selector 2 on each rail. Both sleep requests were zero. The reference
and sync flags were still present at the check about 257 ms later.

The ROW and ZUI AOP power tables identify bobc1 as the parent resource
for both ldoc7 and ldoc11. The installed slot A AOP image matched the
padded ROW input. The Linux diagnostic kept the dummy parent. It did not
enable BOB, measure a physical supply or enter system suspend.

The board returned to the installed kernel after one temporary boot.
The signed recovery hashes and all eight sampled Linux regulator
request records matched the preflight state.

## RAM diagnostic v26 for BOB and the shared L7C and L11C input

Build `touch-bob` in a dedicated output directory. Use an attended RAM
boot only. Do not flash it. Keep the v25 active-only CPU bus consumer
and the storage and input exclusions. The BOB provider must register
before both LDOs. The PM6150L input `vdd-l7-l11-supply` points to BOB
in this profile. BOB's own input remains a dummy supply.

The original PMIC5 configuration requests 3296 mV on the normal and
active-only BOB regulators. Normal applies PASS in both sets. The
active-only default selects AUTO even though the load-dependent mode
list omits AUTO. Aggregate the voltage and raw mode independently.
Check the three initial batches in sleep, wake and active order.
The voltage is 3296 mV in each. The mode words are 2, 6 and 6. There is
no initial enable field. PASS does not imply a measured output voltage.

The 6.18 generic selector tables cannot express 3296 mV on BOB or the
2950 mV L11C initial vote. Use fixed diagnostic requests for those two
values. Keep the existing 3000 mV L7C selector. Do not substitute a
later runtime request for the initial L11C setting.

After the six default words, count the Linux framework's enable and
disable sequence independently. This models the newly linked supplies.
It also checks the deferred BOB voltage word at first enable. Each LDO
requests voltage and low-power mode before its first enable.

* Enable L7C then L11C. Release L7C first. L11C alone must hold BOB.
* Enable L11C then L7C. Release L11C first. L7C alone must hold BOB.
* In each run the BOB counts must be 0, 1, 2, 1, 0. No disable may
  reach the parent until both children release their references.
  Require exact closure and stable CPU bus requests after 250 ms.

The regulator and power domain transports are excluded at build time.
The defaults and the framework's 17 regulator words describe software
requests. The temporary graph cannot establish actual voltage, mode
switching, electrical isolation or the state of other firmware users.

### v26 ROW hardware result

One temporary RAM boot captured 3296 mV with mode 2 for sleep and
mode 6 for wake and active. Both LDO orders completed. In each run
the first release removed one child vote and left one BOB reference.
Only the second release generated the final parent disable. No BOB
user remained after cleanup. The active-only floor was present on
the follow-up check about 251 ms later.

The device core reported one resolved dependency cycle between the
PMIC provider and its own BOB child. The group supply property points
back into the same provider. The regulator core established both
supply links and verified their identities during the trial.

All eleven providers bound and the installed system booted again
with the same recovery hashes and sampled regulator requests. No
captured command reached the power controller.

## RAM diagnostic v27 for the existing RPMh transaction

Build `touch-rpmh` in its own output directory. Use an attended RAM
boot only. The diagnostic release omits the Android KMI prefix. The
short Revanta release, v27 trace tag and two compatible strings must
match. Never flash this diagnostic or use a regular kernel in its place.

The original ROW and 6.18 clock drivers prepare the active-only TCXO for
the critical CPU bus clock. The existing WAKE request is cached. It is
the corresponding synchronous ACTIVE request that triggers the hardware.
The observer does not send a second message or flush sleep and wake
sets. The regulator and power-domain tests from v26 remain isolated.

1. Check the DRV2 resource, revision, command capacity and group layout.
   Before enabling the interrupt, check both active slots and snapshot
   the enabled sleep and wake entries and their control masks. Leave
   other slots untouched. Do not use stale command words as live votes.
2. Admit the existing clock driver's single wake and active requests for
   `xo.lvl` at value 3 only. Check the original cache before adding the
   wake entry. Reject batches, invalidation, additional requests and
   sleep or wake programming. A missing or ambiguous owner stops the
   test without clearing a foreign slot.
3. Check command identity and payload before the trigger. Correlate the
   in-flight request with the interrupt and both issued and completed
   status bits before ordinary reclamation. A late response must not
   access an expired stack request or cause a retry.
4. Compare the client cache, controller and saved sleep and wake entries
   before and after the v26 workload. The final masks describe which of
   three slots in each group contain enabled commands. An empty pair
   of masks can demonstrate that no slots were populated during the
   observation interval. It cannot prove retention of a populated set.

On QEMU the controller is absent. The virtual branch exercises the BOB
and domain checks without attributing any submission to the board.
On ROW an RPMH result of zero requires the single XO transfer and two
matching checks. The TOUCH result must pass independently. The added
request count must be zero. No reading in this test
identifies earlier applied firmware votes, measures voltage or exercises
physical system suspend.

### v27 ROW hardware result

The first build rejected the controller before submission. Its revision
guard admitted only major versions 2 and 3. The corrected profile also
accepts 1.1 on the validated legacy layout and rechecks the full hardware
ID and configuration words. It rejects other 1.x revisions.

The tablet reported APPS DRV2 revision 1.1, eight regular TCS slots and
16 commands per slot. The original clock request populated one wake
cache entry and triggered one active transfer. The matching completion
interrupt carried both issued and completed status bits. No additional
command was submitted. Both active slots were idle at the two checks
around the regulator workload.

No sleep or wake command was enabled in the firmware snapshots. This
board run therefore verifies empty slots remaining empty. Preservation
of populated entries and rejection of changes were exercised using
simulated registers. The tablet returned to the installed kernel with
the original boot partition hashes and sampled regulator requests.

The v27 diagnostic tag was withdrawn. The build identifier
`6.18.68-revanta-26.12.1` is retired. Commit `b4af1417eb67` retains the
tested source and its release configuration.
The regular build passed ARM64 virtual boot and module checks. Android
17 userspace with the original ROW vendor is still unverified.

## RAM diagnostic v28 for the active requests on BOB, L7C and L11C

Build `touch-votes` in its own output directory. Use only an attended
temporary RAM boot. The embedded device tree identifies the v28 observer,
the v27 XO transport and the v26 BOB workload, in that order. The same
physical devices are present as in v27. The storage, display and I2C
drivers remain absent.

The original ROW driver implements an RPMh read as a new transaction.
There is no verified way to query the previously applied APPS requests
passively on this board. Do not issue a read command on DRV2 revision 1.1.
The diagnostic instead checks three independent sources of evidence.

* RSC records the resource mask for command addresses in two idle ACTIVE
  slots. Each address is sampled twice. Only the first word of slot zero
  can be replaced by the existing XO transfer. The sleep and wake masks
  include enabled entries only. Bit values 1, 2 and 4 identify BOB, L7C
  and L11C. Residual addresses give no evidence of ownership or voltage.
* CACHE distinguishes a missing request from an explicit zero request.
  Each resource has separate bits for voltage, enable and mode. Sleep
  and wake entries cannot establish the current ACTIVE request.
* RAILS checks the Linux supply topology, cached defaults, known state
  and user counts before and after 23 intercepted regulator commands.
  These checks do not measure output voltage.

The GATE denial mask assigns 1 to unavailable per-voter readback, 2 to
a missing or unstable nine-field baseline from the same boot, 4 to an
unconfirmed upstream supply, 8 to incomplete ownership and 16 to missing
recovery evidence. Each condition blocks live regulator writes. The
simulated policy has no submission interface. The transport independently
admits only the existing XO request, even with complete synthetic data.

On the tablet a successful observation requires two consistent samples,
all five reasons for denial and zero rail submissions. Check both the
RPMH and TOUCH results separately. QEMU reports zero hardware samples.

### v28 ROW hardware result

The tablet booted the diagnostic once. Both observations agreed. None
of the 32 idle addresses matched BOB, L7C or L11C before or after the
single XO transfer. No enabled sleep or wake command matched them.
The providers identified all three resources and their local defaults.
None of the nine earlier active fields could be established. The denial
mask was 31. No VRM request was submitted and no read command was issued.
The diagnostic recorded no warnings and requested a restart after 1.47 s.

The installed driver requested 3.312 V for L11C, matching the stock
wireless client's channel 1 requirement. The board's initial request
is 2.950 V. Replaying that initial setting could lower the request.
The BOB, L7C and L11C records matched the pre-test sample twice after
restart. The separate CX level was higher on the first sample and
returned to its original value on the second. The installed kernel
reported one previously observed SoundWire suspend warning. All ten
checked boot partition hashes matched the recovery originals.

The regular development build passed virtual boot and 126 module
checks. Android 17 with the original vendor remains unverified.

## RAM diagnostic v29 for the first shared regulator requests

Build `touch-inherit` in a separate output directory. Only use an attended
temporary RAM boot. This profile adds an observer to v28. It does not
introduce any new hardware, regulator command or RPMh read.

In the stock kernel, BOB sends the aggregated defaults after both its
normal and active-only regulators are registered. Its sleep request uses
3296 mV and PASS. Wake and active requests use 3296 mV and AUTO. There
is no enable word in these defaults. The LDO providers cache their
initial requests until a client acts.

The Goodix I2C driver schedules registration of its core after two
seconds. Core probe requests L7C at 3000 mV before programming the pins.
The wireless client requests 3312 mV on L11C before enabling it, replacing
the cached 2950 mV. A firmware event can release and later reacquire this
supply. Do not assume a fixed order between the two consumers.

Both stock firmware resource tables put L7C and L11C among 15 direct
dependents of BOB. There is no further upstream resource in either
table. The physical source feeding BOB remains unidentified. Supplying
a guessed battery regulator would invalidate this test.

1. Record registration of BOB, L7C and L11C and the actual selectors
   cached at that point. Latch any regulator command attempted before
   all three have registered. All requests remain intercepted.
2. Require the v28 observations to agree. Compare the provider state,
   slot addresses, enabled commands and request cache immediately before
   acquiring device references and again after returning them.
3. Take device references in parent-first order. Recheck identities,
   provider state and the count of intercepted commands after each
   acquisition and each release. Unwind in reverse order on failure.
   These references pin the Linux devices without enabling a rail.
4. The in-memory model accepts an entire nine-word group only when the
   same-boot observations, supply, authority and recovery checks pass.
   Revalidate the saved words before accepting the handoff. Incomplete
   evidence defers the entire group. No model output can program a rail.

Only synthetic evidence can exercise adoption in this diagnostic.
For the tablet, require registration, cached selector, held, released,
unchanged and deferred masks of 7. Each mask uses bits 0 through 2 for
BOB, L7C and L11C. Require two matching observations, zero early
commands and zero adoption, change or submission. This verifies the
Linux reference lifecycle and deferral only. A VM must report zero
hardware samples. Check all earlier groups independently.

### v29 ROW hardware result

The tablet booted the RAM diagnostic once. All three selectors were
cached at registration. No command was attempted through the regulator
sender before all three devices had registered. The device-reference
checks acquired and released all three references. Both sets of
observations agreed. No regulator command reached the controller.
Only the existing XO clock transaction completed on the hardware.

None of the prior active requests could be identified. Control of all
three resources stayed with firmware. No voltage was measured. The
diagnostic recorded no warnings and requested restart after 1.470 s.
The installed kernel completed boot. Ten partition hashes and all eight
sampled Linux power requests matched their pre-test values. The original
kernel still logged one SoundWire runtime suspend warning.

In two installed-kernel boots, Goodix queued core registration at about
0.527 s and entered core probe at about 2.560 s. The wireless firmware
reported ready after 17.5 s in both runs. There were no per-request
timestamps to establish the relative order of the two LDO requests.
