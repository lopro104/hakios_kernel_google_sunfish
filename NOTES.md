# iOS 27.2 on the Pixel 4a (sunfish) - working notes

Current state only. Everything before 2026-12-02 (iOS 16.5, sweet, the Metal bring-up, other agents'
handoffs) is in `docs/notes-history.md`, unchanged. Keep this file short: state, traps, open work.

## Trees
- Kernel, drivers, init, userland: `~/hakios26`, branch `merge-common-1201` (remote `sunfish` -> `sunfish-27`;
  upstream `origin/common`). Assembled XNU: `~/xnu-12377-hakios`.
- Device repo (board, build/boot scripts): `~/hakios/devices/sunfish`, `ios27/` (BUILDING.md, BOOT-ARGS.md).
  `ios27/local.env` (git-ignored) holds DATA=apfs, STOREFRONT/STORE_CONF, SSH=1.
- IPSW unpacked + images: `~/ios27`. This repo: notes and scratch only.

## Build and boot
- `ios27/build.sh kernel`; `ios27/build.sh root dsuboot` (RAM disk; local.env adds SSH and the store).
  Userland libs: `cd ~/hakios26 && . darwin/userland/env.sh && bash darwin/userland/inj26.sh`.
- Boot (nothing flashed): phone in bootloader fastboot -> `ios27/boot.sh "extra boot-args"`.
  Reset: `timeout 15 fastboot -s xnuloader reboot` (bootloader in ~4 s). Kernel log any time:
  `fastboot -s xnuloader oem log; fastboot -s xnuloader get_staged FILE`. Screenshot: `oem screenshot`,
  get_staged gives 1080x2340 BGRA.
- Windows: `ios27/windows-kit.sh` makes a kit (boot.cmd); regenerate after a new RAM disk.
- Phone shell: `ssh root@<phone>` (no ls/grep/rm/mv/ps: copy small tools with `scp -O -p` to /tmp).
  Handy tools in the session scratch were: ptop (CPU per process), pth (threads), sc/sq (sysctls),
  fsbench, cnt (dir count), mvf (rename). On the phone: /hakios/bin/hakios-oslog -t S -p PROC -g TEXT.

## Works (2026-12-02)
Metal on the Adreno 618 (Liquid Glass, live wallpapers, icons), touch, buttons, brightness + auto, rotation
and sensors, vibration, torch, Wi-Fi (join, auto-join), Bluetooth (classic, LE, audio), speaker, mic, both
cameras (photos), location, battery readout, thermal, cpufreq, panel sleep, Restart into Android, sideload
(/var/jb/Applications), App Store gets past signing (sapd).
Storage: system image + firmware container on `darwin` (sda17, LUN 0); /private/var is APFS read-write on
darwin from block 2097152 (12 GiB, `var_apfs=1`), kept across boots.

## Traps
- Never write modemst1/2, fsg, persist. Android = slot b, iOS = slot a. Never `set_active b` in tests.
- SSIDs, IPs, serials, MACs, identity= never in tracked files. Never push without the user saying so.
- `hakios_prof=kernel_task` PANICS (xcall to idle cores). Use another process name.
- `ufs_native=1` HANGS the kernel on sunfish (upstream's own UFS driver; fine on sweet). Not in use: all
  storage I/O goes through the loader, one request at a time (data-volume writes: no read back since 4817985e).
- ptop's "kernel_task 50-100 %" is idle-thread time, not work.
- init's "Metal stages kept: 0" counts only /var/tmp; the real cache is /private/var/db/hakios-metal-cache/UID.
- sapd + its 37 MB Apple assets live in /private/var/hakios (not in any image; Apple's files: never in git).
- The system image on the flash predates HakiosImageID: init names it by file stats (hakios26 59c8fd0d) so
  LaunchServices' database is kept; a new system image gets a real ID.

## Open problems (in order)
1. App Store WORKS for browsing (f89983b6; user: "a little slow ... but it does work"). Installing store apps:
   impossible (FairPlay per device; Apple ID sign-in also not working). Apps come by sideloading.
2. Storage: /private/var now create 1.8 ms, fsync 21.5 ms, 64 MB at 25 MB/s (was 116 ms / 604 ms / 3 MB/s):
   938af035 no push at close; 4817985e loader BLOCK_OP_WRITE_FAST + BLOCK_OP_FLUSH (needs the new
   boot26.img; ufs_var_fast=0 = old way). Benchmark right after boot is noisy (iOS startup writes ~900 MB in
   the first minutes: flash wear to look at). Native UFS (ufshc) on sunfish still hangs: later.
3. Frame rate 30-45 fps; GPU time per frame grows with uptime (8-56 ms after 1.5 h vs 5-7 fresh),
   backboardd 200 -> 355 MB. Find what accumulates. Metal encoder ~61-77 us/draw.
4. Phantom wakes ("power PRESSED" nobody made): hakios26 4c9f57c5 logs the PON status byte; read it next time.
5. Idle drain; Wi-Fi late at boot; wallpaper "downloads" instant (no MobileAsset fetch); glass clock streaks
   in the lock-screen editor.

## Plan
- Phase 1 daily use: items above.
- Phase 2 boot without a computer: loader + kernel + RAM disk on the phone, flash boot_a once at the end.
- Phase 3 cellular (SIM, data, calls/SMS via CommCenter), GPS fix, fingerprint (passcode stand-in at most).
- Phase 4 Apple services: App Store browse -> Apple ID sign-in; FairPlay apps likely impossible; iCloud last.
- Phase 5 installer/docs, push.

## Not pushed (2026-12-02)
hakios26: 3d795cc9 4c9f57c5 735fe446 b20f5b53 0d4f8d19 3e7282b2 9ff34637 59c8fd0d 938af035 f89983b6 4817985e.
Windows kit in /windows/hakios-sunfish is older than the loader change: run ios27/windows-kit.sh again.
devices/sunfish: d3f6a1d fb540d2 c20a58c 5b305b7 289d315.
