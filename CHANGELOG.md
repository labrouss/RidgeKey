# Changelog

All releases tested on the HP EliteBook 840 G8 (Synaptics 06cb:00f0, macOS Tahoe).

## 1.1.2 - Sleep and wake
- The sensor keeps working after sleep, including S0ix (Modern Standby / Deep Idle). Before:
  the finger-action listener held a USB handle across sleep that was dead afterwards, and only
  `sudo launchctl kickstart -k system/io.github.labrouss.ridgekey` brought the sensor back.
  - The daemon releases the sensor before sleep and reopens it after wake
    (`IORegisterForSystemPower`), never in the middle of a running operation.
  - While asleep (S0ix keeps the daemon running, but the sensor drops off USB), the lock-screen
    unlock and other sensor requests wait and run right after the reopen.
  - An operation that hits a USB error closes, waits, reopens the sensor and retries once.
  - A listener that does not stop within 5 s is abandoned and the sensor reopened, so it can no
    longer block sudo, unlock or admin dialogs.
- RidgeKey Agent reconnects when the service is unloaded and loaded again (`launchctl bootout` /
  `bootstrap`, upgrades). Before, finger actions and the lock-screen unlock stayed silent until
  the agent itself restarted.

## 1.1.1 - Fix
- App: the sidebar did not respond to clicks in 1.1.0 (the update badge hid each row's selection
  tag).

## 1.1.0 - Updates
- **Updates**: About → Updates (and **Check for Updates…** in the app menu) checks GitHub for a
  newer release, downloads the package, verifies its SHA-256 and opens it in Installer. Optional
  automatic check, at most every 6 hours. Terminal: `ridgekey-update [download|install]`.
- Readers: Synaptics **06cb:00bd** reported working by a user.

## 1.0.0 - First production release
- Everything from 0.1 – 0.10, tested together on the 840 G8: lock screen, admin dialogs, sudo,
  finger actions and the RidgeKey app.
- Documentation site with screenshots; README as a product page.
- Releases are no longer marked pre-release; notes come from `.github/release-notes/`.

## 0.10.0 - Finger actions
- Single, double or triple tap, or hold an enrolled finger for N seconds, to **lock the screen**
  or **run a Shortcut** (picked from your Shortcuts in the app).
- The reader waits in hardware while idle - nothing polls. sudo, the lock screen and admin
  dialogs always take priority.
- Changing actions needs an enrolled finger or your password; one action per finger + gesture.
- In-app **Help** opens the documentation site (GitHub Pages), now app-first with screenshots.

## 0.9.0 - Hardening
- Enrolling or deleting a fingerprint needs an enrolled finger or your password; the app starts
  listening for a finger right away.
- Only the installed RidgeKey app and `ridgekeyctl` (code signatures recorded at install) may
  manage prints and the stored password.
- Password checks lock out for 30 s after 3 failures.

## 0.8.0 - More readers, one package
- All libfprint match-on-chip drivers: Synaptics, Goodix, Elan, FPC, Egis, FocalTech, Realtek -
  each audited and patched so it can never erase the reader's whole storage.
- Single `.pkg` installer built by CI, with a check that warns when no supported reader is found.
- CI publishes the package and the compiled bundle as separate artifacts.

## 0.7.0 - Admin dialogs
- System Settings locks, installers and other admin prompts accept an administrator's
  fingerprint (authorization plugin + `ridgekey-admin`); **Use Password** falls back.
- One touch per action: follow-up requests from the same dialog reuse it.
- `sudo` shows "Touch the fingerprint sensor (Ctrl-C to type your password)".
- Key app icon, full logo in About; RidgeKey Agent ships as an app, so Accessibility shows its icon.

## 0.6.0 - The RidgeKey app
- SwiftUI app: status, enroll/delete with progress, lock-screen password, sudo switch.

## 0.4.0 – 0.5.0 - Lock screen
- RidgeKey Agent types your stored password into Apple's own lock screen after a match -
  display on or asleep - and never into an unlocked desktop.
- Stable local code signature (`ridgekey-sign`), so the Accessibility permission survives upgrades.

## 0.3.0 - Stored password
- Login password checked, then kept in the System keychain (root only); lock-state tracking.

## 0.2.0 - sudo
- `pam_ridgekey.so` + `ridgekey-sudo`: fingerprint for `sudo`, password as fallback.

## 0.1.0 - The daemon
- `ridgekeyd` launchd daemon owns the reader; `ridgekeyctl` enrolls, verifies, identifies and
  deletes over XPC.

## Before 0.1.0
- Reference USB capture of the 00f0 on Linux and protocol notes.
- libfprint built as a macOS library (Xcode command-line tools only, no Homebrew).
