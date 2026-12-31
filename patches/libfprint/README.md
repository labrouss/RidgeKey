# Patches to libfprint

Applied by `ci/build-libfprint-macos.sh` (in order) on top of upstream libfprint
(<https://gitlab.freedesktop.org/libfprint/libfprint>). The build pins [MR !626](https://gitlab.freedesktop.org/libfprint/libfprint/-/merge_requests/626) at `fa2892d9`.

| Patch | Why |
|---|---|
| `0001-synaptics-never-send-DEL_FULL_DB.patch` | The Synaptics sensor shares one print database with Windows Hello and the HP BIOS. `BMKT_CMD_DEL_FULL_DB` (0x84) erases all of it. The patch unregisters `clear_storage`, so `fp_device_clear_storage()` fails with "not supported", and it aborts with `g_error()` if the command is ever queued. |
| `0002-build-no-version-script-on-macos.patch` | Apple's linker (ld64) has no `-Wl,--version-script`, so the patch skips the symbol map on Darwin. |
| `0003-device-skip-sysfs-wakeup-off-linux.patch` | `fpi_device_configure_wakeup()` writes Linux `/sys/bus/usb/.../power/*`. On macOS gusb reports no parent hub, so the port path was empty and `g_string_set_size (ports, len - 1)` aborted with *"adding 18446744073709551615 to string would overflow"* (seen on the 840 G8, 2026-10-30). Now a no-op off Linux, with an empty-path guard on Linux. |
| `0004-moc-drivers-never-erase-the-whole-store.patch` | The same rule for the other match-on-chip drivers. goodixmoc (`DELETE_ALL`), fpcmoc (`FPC_CMD_DELETE_DB`), egismoc (delete every enrolled id) and realtek (delete record `0xff`) each have an erase-everything command: `clear_storage` is unregistered and each command aborts with `g_error()` if queued. goodixmoc also wiped its whole store on open when the template list was unreadable; it now fails the open instead. Patch context matches the pinned MR revision. |
| `0005-validity-macos.patch` | Load Validity data from `lib/validity`, check the supplied identity in memory for one open, reuse an existing pairing, prevent firmware uploads and whole-store erasure, and retry the USB claim once on macOS for `06cb:009a` after `NO_DEVICE`. |
| `0006-darwin-linker-flags.patch` | Skip the GNU linker flag `--disable-new-dtags` for the three helper tools on macOS. |
| `0007-moc-disable-whole-store-deletion.patch` | Extend the whole-store deletion protection to FocalTech MOC in MR 626. Disable the same callback in the separate ETU905 source in the Egis directory. ETU905 is outside the selected driver list. |

### Validity readers

The build includes `06cb:009a`, `138a:00ab`, `06cb:00cb`, `06cb:00b7` and `06cb:00d2`. The reader needs an existing pairing and loaded firmware. On a Mac with no local identity, an administrator can use **Fingerprints → Synaptics Validity Pairing → Verify and Save**. Enter the original SMBIOS Type 1 product name and system serial only if these were used for pairing. Do not substitute a SKU or motherboard serial. For a custom identity, restore the original configuration from a protected backup.

The daemon checks the active user, client signature, password and selected device. It tests the candidate by opening the reader without enrolling or resetting it. A successful check publishes the two files `product_name` and `product_serial` in a single rename under `/Library/Application Support/RidgeKey/validity`. The directory is root-only (0700) and the files are private (0600). There is one identity per installation. A partial or existing directory is never replaced. The password used for this confirmation is not stored.

On macOS, cancelling a finger or scan wait on `06cb:009a` leaves the sensor capturing even after the USB interrupt transfer stops. Patch 0005 sends capture stop and turns off the LED before reporting cancellation. This prevents calibration error `0x0450` on the next open. The change is limited to verify and identify.

To test renewal on a paired `06cb:009a`, let `ridgekeyctl verify -t 60` time out twice without touching the reader. Run it a third time and touch with an enrolled finger. Check that the first two calls report timeouts, the third matches, and the daemon log shows no calibration failure or USB recovery between calls.

Patch 0005 marks the macOS `06cb:009a` device with the private GObject data key `ridgekey-06cb-009a`. When it is the sole reader, ridgekeyd cancels foreground verify and identify waits before sleep and releases the idle USB context. After the system wake notification it probes immediately if idle, with one delayed retry if no device appears. Without the marker or with multiple readers the existing sleep policy and one-second wake delay apply.

The package omits the vendor reset payloads. Deleting the final print leaves the database partition intact, so repeated enrollment and deletion can eventually exhaust its free space.

**License:** these patches modify libfprint and are licensed **LGPL-2.1-or-later**, like libfprint.
They are not covered by RidgeKey's MIT license. See the third-party section of
`LICENSE`.

The CI build fails if patches 0001 / 0004 / 0007 are not in effect: any shipped driver still registering
`clear_storage`, a guard missing, goodixmoc's wipe-on-open still present, a new
`BMKT_CMD_DEL_FULL_DB` sender, or elanmoc starting to use its (currently unused) remove-all command.
