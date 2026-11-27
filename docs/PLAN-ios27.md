# iOS 27.2 on the Pixel 4a: the plan

Written 2026-11-26. Kernel/userland work goes into `~/hakios26`; state and traps into `NOTES.md`. Every phase ends
with something the user can see or hear, and a NOTES entry.

## Where we are

| Area | State |
|---|---|
| Boot, touch, buttons, battery %, brightness, GPU (Metal for backboardd) | works |
| Wi-Fi: scan, join from Settings, network saved, SSH | works (join fixed 2026-11-26: ASSOC_DONE too big for one mbuf) |
| Vibration | works, on time (24 MHz timebase fix) |
| Clock | right from boot (epoch= taken after the loader wait) |
| Bluetooth: pairing, LE scan, speaker listed as output | works; **audio over Bluetooth never heard on iOS 27** |
| Flashlight | writes done; light not yet seen by the user |
| Phone speaker, microphone | worked on iOS 16.5 (old tree); **not on iOS 27** |
| Wi-Fi auto-join after reboot | channel filter fixed; a second CoreWiFi filter still drops every result |
| Icons | rebuilt every boot (icon store UUID new each boot) |
| Boot time | backboardd ~55 s to first frame; makes 4 daemons abort once per boot |
| Sensors, camera, cellular, fingerprint, Files app | not started / broken |

## Phase 0 — A trail for freezes (do first, small)  ✓ DONE 2026-11-27 (userspace: /hakios/bin/trail -> /private/var/hakios/trail, kmsg.prev after a freeze)

The phone froze overnight 2026-11-26/27 with the PC in Windows: USB dead ('device not accepting address'), and
nothing in logdump (written only when a run returns to the loader). Until a kernel-side save exists, keep
scratchpad trail/trail.sh running on the PC (live log every 60 s, last 120 kept, summary.txt: uptime, temp,
battery, newest os_log time). Then: the kernel writes its log ring to the logdump partition every N minutes
(boot-arg), so a freeze with the PC off still leaves the last minutes.

## Phase 1 — Sound out of the phone (speaker)  ✓ DONE 2026-11-27 (hakios26 475a0393, adsp=9 default; loudness tuning left)

Goal: ringtones, alerts, keyboard clicks, video sound from the bottom speaker, at a safe level.

Pieces that exist:
- hakios26 `drivers/board/adsp.c` (audio DSP up: PAS image 1, SMP2P, GLINK, QRTR, APR) and `drivers/board/sound.c`
  (`sound=1..4`: AFE port, ADM path, ASM stream, `/dev/hakios-audio` fed to the DSP, speaker guard `board/guard.c`).
  Written for another phone: TDM on SM7325 pins, two Awinic AW88261 amplifiers (`board/speaker.c`).
- old tree `~/hakios/devices/sunfish/drivers/audio/`: `hakios.cs35l41_sunfish.c` (both amps answer at I2C 0x40/0x41
  on GPIO 46/47, shared with the DRV2624 motor; resets on PM6150L GPIO 8 / 11) and `hakios.adsp_sm7150.c` (the speaker
  port SEC_MI2S_RX 0x1002 with clock 0x102; microphones on TERT TDM 0x9021). Heard by the user on 16.5 with `adsp=9`.

Steps (each one a boot over fastboot, log read back, nothing flashed):
1. **DSP up on iOS 27**: `adsp=1` with sunfish's `adsp { }` board entry (memory, firmware from /fw, IPCC numbers of
   SM7150, not SM7325). Done when the log shows APR services up. *No user needed.*
2. **Board entries**: `speaker { }` for sunfish — MI2S (not TDM) port 0x1002, its clock, its pins; the amplifiers'
   bus (the haptic driver's I2C), addresses 0x40/0x41, reset GPIOs. Make `sound.c` take an MI2S port as well as TDM.
3. **Amplifier driver**: `board/cs35l41.c` beside `speaker.c` (port the 16.5 file: reset, DEVID check, power-up,
   boost, volume), chosen by the board entry. Start 30 dB down (`sound_below`), guard on.
4. **Tone test** `sound=3`: a 1 kHz tone at −30 dB for 3 s. *User: "I hear a beep."*
5. **Darwin's audio** `sound=4`: ringtone preview in Settings, a video in Safari. *User: hears it, says if too
   quiet/loud.* Then raise the level step by step to the 16.5 level, never past Android's.
6. Default on in `run26.sh` (`adsp=1 sound=4`), NOTES entry, commit.

Risks: speaker damage from too much power (guard + start quiet; never bypass); the shared I2C bus with the motor
(one lock, already in the 16.5 code); the DSP firmware must be the phone's own (already under /fw).

## Phase 2 — Bluetooth audio check  ✓ DONE 2026-11-27 (user: works)

Goal: music to Bluetooth headphones/speaker. *User: connect a device, play something.* If silent: log
bluetoothd + audiomxd routing (`exec_env=…` hung the boot once on 2026-11-26 21:19 — use `stacks=` instead or log only
one daemon), A2DP over our UART link (3 Mbaud is enough for SBC).

## Phase 2b — 3.5 mm headphone jack  ← next

Path (Pixel 4a, from its live device tree ~/sunfish-downstream-dump/full/dt and mixer_paths_bolero_snd.xml "headphones"):
DSP stream -> AFE codec-DMA port RX_CDC_DMA_RX_0 -> bolero RX macro (rx-macro@62ee0000: RX0/RX1 from AIF1_PB,
INT0/INT1, class-H LOHIFI, digital volume 74, COMP1/2) -> RX SoundWire master (rx_swr_master, pins rx_swr_clk/data in
lpi_pinctrl@62b40000) -> WCD937x (wcd937x-rx-slave: HPHL/HPHR RDAC + COMP; reset lpi_wcd937x_reset) -> jack.
Plug detection: the WCD937x's MBHC (interrupts through its own IRQ line).

Sources: ~/android_kernel_google_msm-4.14/techpack/audio (asoc/codecs/wcd937x/wcd937x.c, asoc/codecs/bolero/
rx-macro.c, 4.0/soc/swr-mstr-ctrl.c, asoc/codecs/wcd-mbhc-v2.c), mainline ~/ACK-sunfish-7.2/sound/soc/codecs/wcd937x.c.
Model to follow: hakios26 board/mic.c (WCD938x over SoundWire through the TX macro, another phone) -- same machinery,
playback side, SM7150 numbers.

Steps (each a boot, read back; nothing loud until 5):
1. look: LPASS votes + RX macro clocks via the DSP (sm7150_adsp.c's APR), RX macro / RX SWR master registers read.
2. the WCD937x reset released, the RX SWR master started, the codec enumerated (its device ID read over SoundWire).
3. the codec set up as wcd937x_bind/init_reg do; HPH path powered with digital volume at minimum.
4. plug detection (MBHC): "headphones in/out" in the log. *User: plug and unplug.*
5. a quiet tone to the headphones, then Darwin's audio routed when a plug is detected (a HAL output device
   "Headphones", switching from the speaker). *User: listens.*

## Phase 3 — Microphone

Goal: Voice Memos records, calls could work later. The 16.5 path (RT5514P on I2C 0x57, TERT TDM 0x9021) onto
hakios26's `rec_sound`. *User: record, play back.*

## Phase 4 — Boot time  (2026-11-27: Metal stages kept across boots, first frame ~60 s sooner; the 4 aborts not re-checked)

Goal: lock screen sooner, and the 4 aborts (chronod, callservicesd, contextstored, replicatord: QuartzCore waits 5 s
for backboardd's render server) gone. Measure where backboardd's 55 s go (`stacks=backboardd stacks_every=5`), most
likely Metal shader compiles: cache compiled pipelines across boots (darwin/tools/metal-cache-pull.sh exists).
*No user needed until the result.*

## Phase 5 — Wi-Fi auto-join, icons

- Auto-join: DONE 2026-11-27 (results had timestamp 0; wifid shim libhakios-scanage).
- Icons: DONE 2026-11-27 (the loader's identity was random per boot; run26.sh passes identity=).

## Phase 6 — Sensors and auto-rotate: PORT OUR OWN 16.5 WORK (user asked 2026-11-27)

It all worked on the iOS 16.5 port (NOTES 2026-11-19/20): FastRPC attach + SNS service, LSM6DSR accel/gyro, LIS2MDL
mag, TCS3701 light/prox; auto-rotation (user: "nice it worked"), auto-brightness, CoreMotion HID services for apps,
locationd. Kernel side already in hakios26's sm7150_adsp.c (came with the audio port): fastrpc=1 ->
/dev/hakios-fastrpc, sns=2 -> /dev/hakios-qrtr + /dev/hakios-motion. To port from ~/hakios: userland/src/fastrpc
(hakios-fastrpc) and userland/src/sensors (hakios-sensors --hakios-orient), libhakios's orientation hook
(-[BKOrientationManager updateDeviceOrientation:changeSource:] on notify com.hakios.orientation) and motion HID
services (0xff00/3 accel, /9 gyro, /0xA compass) in backboardd, the light-sensor IOService (0xff00/4) + brightness
curve, launchd jobs com.hakios.fastrpc / com.hakios.sensors, and the sensor config + soc0 files in the image's
fw-adsp/. Known open from then: compass needle (needs calibration), Measure (ARKit).

## Later

Camera, cellular (modem already boots for Wi-Fi), fingerprint, Files app
(fileindexerd wants APFS features on the HFS /private/var).

## Rules that hold throughout

Never write modemst1/2, fsg, persist; keep bootloaders, recovery, backups; Android stays on slot b; commit with
pathspecs, never push without being asked; no SSIDs, addresses or serials in tracked files; heat readings are
confounded by the fan.
