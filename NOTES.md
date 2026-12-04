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
  SSH host key: build.sh takes keys from $IOS_REPO/../ssh (= ~/ssh, missing); they are in ~/hakios/ssh,
  else dropbear exits "No hostkeys" (no SSH even with Wi-Fi). Use SSH_KEYS or ~/ios27/obj/ssh-keys.
  `fastboot -s xnuloader oem log; fastboot -s xnuloader get_staged FILE` (keeps the first ~3200 lines
  and the latest part: a missing middle line proves nothing; "mpss: alive N s" jumps at the gap).
  Screenshot: `oem screenshot`, get_staged gives 828x1792 BGRA, stride 3328 (the scanout surface).
- Windows: `ios27/windows-kit.sh` makes a kit (boot.cmd); regenerate after a new RAM disk.
- Phone shell: `ssh root@<phone>` (no ls/grep/rm/mv/ps: copy small tools with `scp -O -p` to /tmp).
  Handy tools in the session scratch were: ptop (CPU per process), pth (threads), sc/sq (sysctls),
  fsbench, cnt (dir count), mvf (rename). On the phone: /hakios/bin/hakios-oslog -t S -p PROC -g TEXT.

## Works (2026-12-02)
Metal on the Adreno 618 (Liquid Glass, live wallpapers, icons), touch, buttons, brightness + auto, rotation
and sensors, vibration, torch, Wi-Fi (join, auto-join), Bluetooth (classic, LE, audio), speaker (Cirrus protection firmware, stock gain, 12-03), mic, both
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
- A kernel mapping with write access marks its pages modified at once (arm pmap_enter, kernel_pmap). Never
  buf_map() a write's pages: use buf_map_range_with_prot(VM_PROT_READ) (f9f5e890: every written page was
  rewritten at each 1 s commit, 450 MB/min). mincore's MODIFIED (tool mtest) shows such leaks quickly.
- The system image on the flash predates HakiosImageID: init names it by file stats (hakios26 59c8fd0d) so
  LaunchServices' database is kept; a new system image gets a real ID.

## Open problems (in order)
1. App Store WORKS for browsing (f89983b6; user: "a little slow ... but it does work"). Installing store apps:
   impossible (FairPlay per device; Apple ID sign-in also not working). Apps come by sideloading.
2. Storage: FIXED the big one 2026-12-02 (f9f5e890, user: "much smoother", Calendar icon back): idle writes
   450 -> 35 MB/min. kern.apfs_rw now lists bytes (commits vs data) and the top writing files. Left: commits'
   own metadata (~145 KB per 1 s commit) is now the largest share; native UFS (ufshc) still hangs.
   Earlier: 938af035 no push at close; 4817985e loader BLOCK_OP_WRITE_FAST + BLOCK_OP_FLUSH.
3. Widget extensions killed by RunningBoard's watchdog (ns 20, code 0x3e9), ~12-15 a boot: cputop=10 shows most
   killed ones use little CPU (hang/wait, not spin; phone at ~25% of 8 cores). Killed in batches (4-5 at one
   moment), so likely chronod's own task watchdog (ChronoCore "Watchdog expired with running tasks",
   taskServiceWatchdogTimeoutInSeconds), not one per process; MTLCompilerService ~18% CPU then (guess: renders
   wait on shader compiles). Confirmed over SSH 2026-12-03: chronod's session watchdog fires on the extension's
   `getTimelines(1)` (CHSErrorDomain 1001 "Watchdog provision violated"), then asks RunningBoard to kill it
   (explanation ChronodWidgetExtensionWatchdog). The limit is 30 s from request. Boot traced (Stocks): try 1 spends
   the 30 s just starting (3.5 s to launch, 8 s to its XPC listener: every step slow while the boot is busy) and is
   killed; try 2 finishes in 14 s, 7 of them stalled after a TCC request (tccd slow?). So: boot congestion, not a
   hang. Separately Stocks gets no data: AMSErrorDomain 12 "Mescal Failed Failed to fetch hardware info" (our
   libhakios-mescal).
   Idle lock screen: backboardd draws ~10 frames/s with nothing moving; sapd ~5% CPU constantly.
4. Frame rate 30-45 fps. Measured 2026-12-02: ~12 ms GPU per frame (565 and 700 MHz the same: memory-bound;
   CA's main pass stays in sysmem, render.cpp "texture over colour attachment"). Zero-copy display DONE
   (hakios26 c892757f): flip buffers + scanout surfaces from the loader's unused lowdma pool (below 4 GB),
   every frame scanned out, 11 us in the driver (was 7-12 ms), 0 underruns; picture confirmed right by the user.
   GPU now the limit: metal_fps=draws shows the Liquid Glass mask pass (828x1792, 3 attachments, 16 B/px) in
   56 GMEM tiles, 74 draws each replayed per tile: 14.0 ms of 21.9 a buffer. metal_gmem_binning=1: 8.5 ms,
   15.7 a buffer (2026-12-02); user checked menus/alerts/CC: fine, so on by default (device 3b80887). Then a
   GPU/DDR governor (memory is pinned at max by adreno step 19). adreno_speed=6..8 = 610/650/700 MHz.
   appstored recursion fixed (hakios26 apple-id commit, 2026-12-03; rebuild with build.sh userland, not root alone).
5. Phantom wakes ("power PRESSED" nobody made): hakios26 4c9f57c5 logs the PON status byte; read it next time.
6. Screen never sleeps: CommCenter is DENY (crash-loops, mkjobs.py), so SpringBoard's SBTelephonyManager reconnects to
   com.apple.commcenter.xpc ~1/s and each failure calls updateIdleTimerForReason:"TelephonyManager:UpdateSB" (29 in 30 s,
   2026-12-03; OneiOS daemons.toml found the same). Fix the contract: something must answer commcenter.xpc.
   Idle drain (lock screen redrawn 10/s with nothing moving: not the sensors, sns=0 A/B; trigger unknown); Wi-Fi late at boot. No join since 2026-12-03 00:09: radio fine (mpss_log=1: kernel scans see
   ~30 BSS incl. the home 2.4 GHz and DFS ch 112), but wifid sends no SCAN_REQ (type 10) and no ASSOCIATE at all.
   Guess: Wi-Fi turned off in Control Center (= no auto-join until next morning); check CC/Settings; wallpaper "downloads" instant (no MobileAsset fetch); glass clock streaks
   in the lock-screen editor.
7. Crashes found 2026-12-03 (`hakios: crash` lines in the kernel log; symbolise with `ipsw dyld a2s`, address - slide):
   Home-screen search: Spotlight SIGABRT in -[L3ModelManager loadModel] (+[NSURL fileURLWithPath:] nil) when results
   are ranked; log: "SpotlightResources could not find file paths parameter QueryUnderstanding/Geo". The models ARE in
   Cause: select-system.py drops every .mlmodelc (bundles there, models not). hakios26 4bb0d615 keeps them;
   system image rebuilt (SYSTEM=1: the 11-23 image also lacked Music/Maps/Books/... from 308ad996) and written
   2026-12-03 08:15 (darwin-write, sha256 matched; /private/var kept).
   Files: FIXED (hakios26 0db9caf3, 12-03): the read-only APFS root's ATTR_VOL_ATTRIBUTES lacked CRTIME/ACCTIME
   (VFS default); CoreServicesInternal trims every request to the root's set, then rejects every answer (needs
   ACCTIME) -> all NSURL resource flags 0 -> no boot node -> Files crash. Trap: any lib that decides from flags.
   Wallet: placeholder icon on the home screen, real icon in the launch zoom; parked.
   iconservicesagent: 121 "Metal Compiling Shader" in 40 s idle via MTLCompilerService ("unable to find ... slice in
   binary archive"): Apple's compiler path, not our plug-in's cache.

8. Wi-Fi auto-join (12-03): some boots wifid starts with the known network gone (09:12 and 09:27 boots, network
   saved 3-7 min before a loader reset; kept at 09:50 after 13 min). Also wifid's first power_on auto-join races
   its known-network load (EmptyKnownNetworks), recovered by "most recently joined". Boot with boot.sh
   "oslog=wifid,securityd" (rc.jobs.ssh oslog --boot -> /private/var/tmp/oslog-boot.txt) until it repeats.
   Suspect: the keychain item of the password not on flash before the reset.
   12-04: 05:23-05:41 boots (venus=7/vttest=1) never joined: wifid's scanType=1 background scans all empty
   (38/38), scanType=2 (Settings page open) had networks. 05:49 plain boot joined in 30 s. Not lowdma
   (efcf62b9: Wi-Fi takes none of it). Next: wifid's unified log on a failing boot, to the console (fastboot).

9. Motion (12-03, hakios26 854e8208): CMMotionManager accel and gyro work (52/47 updates in 5 s). Fixed:
   hakios-sensors now restarts its run (rc.jobs ran it once; run 1 ends early each boot, cause open: DSP
   reports "motion: 0 sensors" first) and backboardd tells /dev/hakios-motion what clients ask (else the DSP
   never streams the gyro). Device motion still 0, so the iOS 27 wallpaper does not tilt: CoreMotion picks
   CLSensorFusionServiceSPU, which opens the {0xff0c, 5} service through IOHIDServiceClientFastPath* (a
   kernel user client; virtual services likely can't answer). Next: find why SPU and not the AP fusion
   (CLSensorFusionService6AxisAP); AP fusion will want ~100 Hz (our services clamp to 50 ms).
10. Sensors late (12-03, hakios26 58b94eb4): light, motion come 99-140 s after boot, so auto-brightness
   sits at the 300 lux default until then. The fixed waits are gone (DSP starts on the modem's start;
   no --sns-delay), but the sensors PD itself is slow: of its first 55 s, 41 s is waiting on the DSP
   (few calls in the first 25 s: likely it times out on something we don't provide). Also the amp
   firmware load (~10 s, same thread) stops GLINK polling. Fixed same day: als-gain 300 (sensor behind
   the glass); sensor registry regenerated after the soc0 g_platform_* files were added.

11. Venus, hardware video decode (12-03, hakios26 sm7150_venus.c, boot-arg venus=N, off by default).
   Baseline: Safari decodes in software in com.apple.WebKit.GPU (~90 % of a core); videocodecd and
   mediaplaybackd also run (iOS 27 moved decoding out of mediaserverd: both sandboxed). iOS 27 still
   dlopens /System/Library/VideoDecoders/ExampleIPB.videodecoder and calls ExampleIPBDecoderRegister
   (absent from the image): the plug-in slot. Firmware venus.mdt/.b00-.b04 from the phone's vendor
   (extract-firmware.sh). Steps: 1 probe OK, 2 power OK (PLL0 L 0x14, HW 0x5011020a), 3 PAS 9 start +
   memory protection + shutdown OK (3f1a1fba, 2cfa0c18), 4 HFI queues + SYS_INIT OK, firmware
   VIDEO.IR.1.2-00053 (queues in lowdma at IOVA 0x40000000 via hakios_sm7150_smmu_space, a bank of its
   own for SIDs 0x1080/0x60), 5 session OK, 6 H.264 decode BIT-EXACT (10/10 frames' luma CRC = ffmpeg;
   test clip venus-test.h264 in firmware/image, git-ignored). 7 in progress: our plug-in loads as VideoDecoders/ExampleIPB.videodecoder (init bindfs), in videocodecd
   (iOS 27 decodes there), ranked first; declining -> software fallback OK (hakios-vttest, vttest=1).
   7 WORKS (7f8881d8, d675c707): venus=7 publishes HakiosVideo (BoardVideo.cpp, one session, clientClose ends it);
   plug-in feeds Annex B, kernel copies frames into the pool's IOSurfaces, decode order (OUTPUT_ORDER 0x1203005).
   hakios-vttest: 320x240 = ffmpeg, 1080p High+B 60/60 = software decoder. Kernel time ~7 ms/frame at 1080p.
   No VT delay (12-04): the slow runs were the first minutes after boot (vttest --boot now waits 120 s) and the
   test's own CRC (~50 ms a 1080p frame). Settled: 320x240 130 fps, 1080p ~65 fps decoded (605ace33).
   YouTube still lags with venus=7 (640x360 session, decode fast): the screen side. metal_fps=1 in backboardd: ~45
   command buffers/s, half late, 15 passes each with a flush+idle wait, 75 us of plug-in CPU per draw (~40% of a
   core); YCbCr shadow copy ~6 ms/frame (CPU, not the cause). Next: per-draw cost / passes. Then zero-copy, idle power.
   Per draw: host bench 2-5 us, the phone's A76 with the fake GPU 9-16 us, with its real GPU (write-combined) the
   same (render_test the_cost_of_a_draw, HAKIOS_METAL_BENCH_GPU=1): not WC. backboardd's 69 us is something else.
   Next: waitstack=metal (realtime sampler, 74170dea) WHILE a video plays; idle it points at CommandBuffer::finish,
   its destructor and malloc. Trap: gpu_cached=1 hangs the GPU on submission 2 and the hang report then
   PANICS (data abort far 0x24a8, backboardd's io_connect_method, 12-04 06:42): don't boot it until fixed.
   Trap: five-finger exit fired with no one touching (now opt-in touch_exit=1).
   Reference: Yofuness/ios-sunfish venus_core.c (MIT).

## Plan
- Phase 1 daily use: items above. Battery reading next or near the end (user, 2026-12-04): 3% on one
  boot, 29% on the next a few minutes later. Then faster sensors (item 10: what the sensors PD waits for in its
  first 25 s; GLINK served during the amp firmware load).
- Phase 2 boot without a computer: loader + kernel + RAM disk on the phone, flash boot_a once at the end.
- Phase 3 cellular (SIM, data, calls/SMS via CommCenter), GPS fix, fingerprint (passcode stand-in at most).
- Phase 4 Apple services: App Store browse -> Apple ID sign-in; FairPlay apps likely impossible; iCloud last.
- Phase 5 installer/docs, push.

## Not pushed (2026-12-02)
hakios26: 3d795cc9 4c9f57c5 735fe446 b20f5b53 0d4f8d19 3e7282b2 9ff34637 59c8fd0d 938af035 f89983b6 4817985e
7d349fdc fb87b8c5 b6697245 f9f5e890 (new loader: oem peek; rebuild boot26.img).
Windows kit in /windows/hakios-sunfish is older than the loader change: run ios27/windows-kit.sh again.
devices/sunfish: d3f6a1d fb540d2 c20a58c 5b305b7 289d315 2e1dd41.
