# P4 external A-59F I2S capture

Dedicated variant: `esp32-p4x-wifi6-dev-kit-b-screen-i2s` in the existing Waveshare board directory, selected by `config.i2s.json`. Keeps the current BLE configuration and ES8311 playback on I2S1. No existing board pin assignments are changed. `CONFIG_P4_EXTERNAL_I2S` enables the new I2S0 slave RX and excludes the old PDM capture implementation entirely.

## Wiring

| A-59F module pin | P4 GPIO | P6 physical header pin |
| --- | --- | --- |
| 6 BCK | 2 | 20 |
| 5 LRCK | 6 | 14 |
| 8 D_OUT | 3 | 18 |
| 10 GND | GND | 24 |

Check physical orientation against the bottom-view module diagram and Waveshare P6 schematic. Disconnect old direct-PDM microphone wires. Keep microphones on the original module. Initial test retains the module's separate USB power and connects ground, without joining the two boards' supply outputs. D_IN, MCLK and AEC reference are unused for the initial capture-only test. Never enable a legacy PDM firmware while the module drives BCK on GPIO2.

Reference: https://files.waveshare.com/wiki/ESP32-P4-WIFI6-DEV-KIT/ESP32-P4-WIFI6-DEV-KIT-datasheet.pdf and user-supplied A-59F public datasheet, pages 3, 8 and 16. The physical assembly's exact model/firmware has not been independently confirmed.

## Capture contract

- Expected external clock: WS 48 kHz, BCLK 3.072 MHz; Philips stereo, 32-bit slots, signed MSB-aligned PCM. These are assumed datasheet defaults, not measured values. A different module firmware requires configuration adjustment.
- DMA 8 x 240 stereo frames; receive 960 stereo frames per processing block. Partial reads survive a 100 ms timeout; no-clock reads remain bounded so stop can proceed.
- Extract the upper signed 16 bits, select slot 0 or 1 without mixing, then use Espressif's rate converter to produce 16 kHz mono for the existing upload/TF pipeline. No P4 AFE, AGC, digital gain or naive sample dropping.
- Per-second logs include both slots' mean square/peak and overflow count. Logs do not measure the external sample clock; incorrect clocks can change duration/pitch.
- DMA overflow or conversion failure stops this capture path until a new recording, without silently falling back to USB. Missing clock/data reports a waiting diagnostic and returns a read failure, not fabricated silence.
- Stops delete RX resources and reset the resampler/pending samples; a new recording cannot inherit prior PCM. The codec mutex serializes read, reset and stop.

## Selection and compatibility

New NVS keys `p4_audio/ext_i2s` (default true in this variant) and `p4_audio/i2s_ch` (default 0) are independent of historical PDM settings. Selection is latched at each recording boundary.

```
p4 audio i2s
p4 audio i2s left
p4 audio i2s right
p4 audio usb
p4 audio status
```

The I2S build rejects legacy PDM/AFE/gain commands. The peripheral page displays the next input; removed PDM buttons stay removed. USB selection remains available through the console. Audio frontend identity is `p4-external-i2s-usb-selectable`; firmware identity `p4-i2s-slave-48k32-v1` describes the adapter, not verified A-59F firmware.

## Build and validation

```
python scripts/build.py waveshare/esp32-p4-wifi6-dev-kit-b --config config.i2s.json --name esp32-p4x-wifi6-dev-kit-b-screen-i2s
python -m unittest discover -s scripts/tests -v
```

Use the existing local ESP-IDF 6.1 environment. Hardware acceptance remains pending: verify clock rates and slot alignment, left/right voice, silence/no-clock and stop behavior, repeated recording, USB selection, TF archive and real ASR. Do not treat compilation or energy counters as proof of usable audio. No microphone quality claim is made by this change.

### 2026-09-22 build and flash result

- All 91 host tests passed without skips. The legacy PDM/USB branch also passed a separate syntax check (the source-include harness produces an anonymous-namespace linkage warning). Other variants were not fully linked this round.
- The canonical I2S variant built successfully on ESP-IDF 6.1. ELF symbols contain external I2S capture and no `PdmCapture` implementation. Header format checks and `git diff --check` passed.
- Application size `0x4ec610`, partition `0x4f0000`, remaining `0x39f0` (14,832 bytes). The current worktree includes previously existing BLE/quote UI work; no partition change was made.
- SHA256: `9a417ff11a19770b637af3de74c6603314104203a3b595561c8ea93e5f251dd9`.
- Before flashing, the device was connected and idle with no capture/finalization/upload pending. Read back partition/NVS/OTA metadata and the complete ota_0 application for local backup; the device partition table matched the build, active OTA sequence 1 / valid state.
- Wrote only the application at `0x20000` on COM32 (ESP32-P4 rev3.1). Esptool verified the written hash. Reboot recovered Wi-Fi, pairing and Voice Lab control; reported frontend is `p4-external-i2s-usb-selectable`, recording false and interrupted false.
- No test recording was started during this flash verification. External I2S clock/data and sound quality still await the user's wiring and recording test.

Local adapter workspace evidence: `local-build-backups/p4-external-i2s-20260922/` and `tmp/p4-external-i2s-{build,tests,flash,boot,final-status}.log`. Private metadata backups, raw logs and binaries are not committed.

### First user recording reproduction

- Evidence: adapter workspace `tmp/p4-i2s-record-repro-2.log`. Server accepted the audio connection and announced capture ready at uptime 151405 ms. External I2S slave initialized at 153828 ms, but the read reported `0/7680 bytes` and `read_ok=0`. Capture was disabled at 154823 ms.
- `VoiceLabClient` waits at most one second for the first PCM callback, then aborts when none arrives. This explains the immediate end in this reproduction; it is not a successful short recording. No reset was observed in this attempt.
- Missing DMA input does not distinguish absent module clocks, wrong pin routing, module power/configuration or other I2S signal problems. Verify BCK/LRCK at the P4 inputs before changing gain or ASR settings. Module firmware/mode is still unverified.
- TF storage was unavailable; firmware explicitly continued realtime capture without local backup. This is separate from the missing first PCM block.
- An earlier monitor captured watchdog resets with saved PCs in panic handlers, without the initiating exception trace. Their cause remains unresolved and must not be attributed to this attempt.

### 16 kHz hardware-clock correction

The user measured GPIO6 (LRCK) at 16 kHz and confirmed GPIO2 as the BCK signal associated with the earlier 512 kHz measurement. This supersedes the initial datasheet-based 48 kHz / 32-bit assumption above. Firmware `p4-i2s-slave-16k16-v2` uses 16 kHz stereo, 16-bit slots (32 BCLK cycles/frame), retains Philips alignment pending audio validation, and directly selects L/R without resampling. GPIO mapping is unchanged. Scope clocks alone do not prove data alignment or explain every previous failure.

91 host tests and the affected firmware build passed. Application SHA256: `ada71b6ba338eac80d09565d49efe1149f009bc013726c7f3ce85827b5df680f`. Build and test evidence: adapter workspace `tmp/p4-i2s-16k-build-final.log` and `tmp/p4-i2s-16k-tests.log`. Recorded speech and actual DMA reception still require hardware verification after flashing.

### DMA reservation fix after right-slot start failure

Right-slot test failed before capture: a 960-byte DMA allocation failed with only 2075 bytes DMA free and largest block 688 bytes. This does not indicate a defective right channel. External I2S now reserves/configures RX during codec startup, keeps it disabled until recording, and retains DMA across stop/start. Stop resets software buffers; IDF resets RX queue on enable and DMA read cursor on disable. Failed partial preparation still deletes the channel. No AFE changes in this patch.

Affected build and 92 host tests passed. Firmware SHA256 `394479bccbe0ccc4dfe93fdd7c3763586f3d77f258147b58f8dbba54922097ac`; frozen files under adapter workspace `local-build-backups/p4-i2s-dma-20260922/`. Runtime verification follows separately.

Runtime: first right-slot capture succeeded (`slot=1`, read_fail=0, ovf=0), saved 488640 samples and stopped without interruption. L/R energy and peaks matched in multiple consecutive windows; duplication is suspected, not proven sample-by-sample. Second start was blocked by archive registration failures and background archive HTTP header timeouts before capture. Thus repeated-recording acceptance has NOT passed. Additional 8192/4096/2048-byte general allocation failures show broader internal-memory pressure remains. AFE remains disabled. Evidence: `tmp/p4-i2s-dma-cycle1-active.log`, `tmp/p4-i2s-dma-stop1.log`, `tmp/p4-i2s-dma-cycle2.log`, `tmp/p4-i2s-dma-final.log`.

### Onboard codec temporarily disabled in source

The external-I2S variant now skips ES8311 probe/initialization and uses DummyAudioCodec for its playback backend. External I2S0 capture and USB selection are retained; other variants preserve ES8311. This removes I2S1 hardware buffers, not the shared audio playback/Opus tasks. Onboard prompts and playback are silent. Change requires flashing to take effect; RAM savings are not yet measured.

### Optional I2S mono AFE and settings layout

Storage/audio now has separate source and AFE dropdowns, persisted and latched at the next recording. USB bypasses this AFE. I2S AFE uses selected mono slot, WebRTC NS, no AEC/AGC/VAD/WakeNet or dual-mic SE. Default is off. AFE is created on recording start, chunked feed/fetch is bounded, and destroyed on stop; reserved I2S DMA remains. UI uses dark green/gold dropdowns opening upwards. These are development controls but no test label is displayed per user preference. Runtime NS quality, latency, tail handling and memory headroom remain unvalidated; do not claim dual-mic enhancement. Host regression suite passed before the final label-only correction.


## L+R dual-channel implementation (2026-09-22)

- Source dropdown: USB, I2S L, I2S R, I2S L+R. Preferences latch before media negotiation; changes apply to the next recording.
- L+R preserves 16 kHz PCM16 interleaved left/right, bypassing the mono AFE. USB and L+R disable the AFE control; its L/R preference is retained.
- meeting_live sends VLA2 two-channel packets with dual-slot flag. Sample timestamps remain per-channel; the cloud's existing configured ASR slot selects the recognition channel (default left).
- counter_file remains mono on the wire because its server ingestion requires mono; L+R capture still retains the raw stereo TF files.
- TF archive worker writes `<sequence>.pcm.lr` containing 16 kHz stereo PCM16 LE before creating the normal left-channel `.pcm` upload chunk. Manifest records rawChannels/rawSampleRate/rawFormat. `.pcm.lr` files are retained, not automatically uploaded or removed. Automatic offline recovery remains left-channel only. Missing TF means no local stereo backup.
- L+R doubles capture/network PCM buffers (allocated in PSRAM where enabled); I2S DMA count/size unchanged. TF storage includes stereo sidecar plus mono upload chunks.
- Verification: P4 external-I2S build passed, app size 0x4d32b0, 93 host tests passed, including stereo timing and signed left-channel extraction checks. No hardware recording validation or flash performed for this change.
- Firmware: local-build-backups/p4-stereo-20260922/application.bin; SHA256 acb738f5af6d2b897d94e67d29613ca0363898158158fd85e1b98797e7a7f14b.
- Device test: record L, R, L+R (AFE disabled), then L or R with AFE NS. Confirm both cloud slots in meeting_live, matching duration, TF sidecar, repeated starts/stops, network recovery and DMA headroom.

Flash follow-up: stereo artifact acb738f5af6d2b897d94e67d29613ca0363898158158fd85e1b98797e7a7f14b flashed to COM32 at 0x20000, esptool hash verified. Boot completed, Wi-Fi reconnected after initial reason=4 disconnect, Voice Lab WebSocket connected. Current source I2S L; recording quality/stereo/AFE still awaiting manual capture. Logs: tmp/p4-stereo-flash.log, tmp/p4-stereo-boot.log, tmp/p4-stereo-status.log, tmp/p4-stereo-ready.log.
Follow-up status supersedes source above: user started L+R capture during verification. Device reports connected=true, audio_connected=true, recording=true, recording_channels=2, localRecording=true; first batch 25 frames / 32040 bytes, read_ok=103 read_fail=0, DMA ovf=0. Only startup observed; final audio quality and completion remain unverified.

AFE startup correction: replaced zero-tick fetch with bounded one-tick fetch after a successful feed. Added feed return checks, output pointer/alignment and chunk bounds, first-feed/first-output diagnostics. First PCM timeout remains unchanged. Build passed (0x4d3600 bytes). Hardware confirmation pending; this does not address the separate TF/DMA failures. Evidence: tmp/p4-live-failure-watch.log; build: tmp/p4-afe-fetch-fix-build.log.

AFE chunk correction: runtime confirms feed=160 samples, return=320 bytes, fetch=512 samples. Previous 320-sample reads fetched before enough feed data accumulated. Now track fed sample credit and fetch only with >=512 available, subtract successful output; fail explicitly on unexpected output instead of silently losing partial chunks. Build passes 0x4d36e0; hardware validation pending. A59F specification pages 1-3 describes onboard ENC/AEC/BF/anti-howling and D_OUT as processed audio; exact enabled features depend on installed module firmware/reference wiring. P4 AFE remains optional comparison, not required for A59F baseline.

AFE chunk-fix hardware result: capture continued to 976000 acknowledged samples (61s), no I2S DMA overflow. Stop at uptime126s followed repeated sdmmc_read_sectors_dma / sdmmc_read_blocks errors 0x107 and explicit 'Local recording failed; stopping capture with explicit storage error'. At failure DMA free14979 largest10752; no basis to attribute this event to DMA allocation exhaustion. See tmp/p4-afe-chunk-fix-validation.log. Storage timeout remains unresolved.

Optional SD fix: archive startup failure no longer rejects an already-admitted realtime session. Push/write failure atomically detaches archive and signals async finish, leaving the same PCM frame available for upload. local_backup_unavailable remains visible. If a prior realtime gap already relied on the now-failed archive, capture still reports interruption. Stop cutoff uses realtime position when disk finish fails. 93 host checks passed; P4 build passes (0x4d39c0). Hardware fault-path validation pending.
