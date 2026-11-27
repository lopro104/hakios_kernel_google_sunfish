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

## Phase 0 — A trail for freezes (do first, small)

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

## Phase 2 — Bluetooth audio check

Goal: music to Bluetooth headphones/speaker. *User: connect a device, play something.* If silent: log
bluetoothd + audiomxd routing (`exec_env=…` hung the boot once on 2026-11-26 21:19 — use `stacks=` instead or log only
one daemon), A2DP over our UART link (3 Mbaud is enough for SBC).

## Phase 2b — 3.5 mm headphone jack (user's ask, after Bluetooth audio)

The Pixel 4a's jack: the codec, its detection and the headphone path through the DSP (another AFE port); find them in
Android's device tree and the 16.5 research (Yofuness/ios-sunfish), then a HAL output device for Darwin.

## Phase 3 — Microphone

Goal: Voice Memos records, calls could work later. The 16.5 path (RT5514P on I2C 0x57, TERT TDM 0x9021) onto
hakios26's `rec_sound`. *User: record, play back.*

## Phase 4 — Boot time

Goal: lock screen sooner, and the 4 aborts (chronod, callservicesd, contextstored, replicatord: QuartzCore waits 5 s
for backboardd's render server) gone. Measure where backboardd's 55 s go (`stacks=backboardd stacks_every=5`), most
likely Metal shader compiles: cache compiled pipelines across boots (darwin/tools/metal-cache-pull.sh exists).
*No user needed until the result.*

## Phase 5 — Wi-Fi auto-join, icons

- Auto-join: find which CWFFilteredScanResults criterion drops the results (maxAge / minTimestamp / minRSSI / FILS /
  BG / incl. list). Info-level logs do not reach us; next try a probe in wifid that logs the filter's inputs.
- Icons: find what names the icon store's UUID folder (suspect: LaunchServices database recreated each boot).
  Needs one SSH session.

## Later

Sensors (auto-rotate: 16.5 had them), camera, cellular (modem already boots for Wi-Fi), fingerprint, Files app
(fileindexerd wants APFS features on the HFS /private/var).

## Rules that hold throughout

Never write modemst1/2, fsg, persist; keep bootloaders, recovery, backups; Android stays on slot b; commit with
pathspecs, never push without being asked; no SSIDs, addresses or serials in tracked files; heat readings are
confounded by the fan.
