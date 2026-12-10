# cf-audio-reroute

**Decouple Android Automotive Cuttlefish (`crosvm` `virtio-snd`) audio from WebRTC into uncompressed, per-bus host PipeWire or Virtual ALSA (`snd-aloop`) streams.**

Modern in-cabin automotive HMI is deeply integrated with audio—ADAS warnings, safety chimes, turn-by-turn voice navigation, voice assistants, and multi-bus ducking. Stock Android Cuttlefish collapses all 6 AAOS audio buses into a single lossy Opus WebRTC stream shared with software video encoding, causing severe latency spikes (`100–210 ms`), `virtio-snd` XRuns, and broken DSP/AEC alignment on local benches.

`cf-audio-reroute` is a lightweight standalone C++17 host daemon implementing Cuttlefish's **ViOS v2** (`SOCK_SEQPACKET` + `memfd` shared memory) protocol directly with `crosvm --sound=<socket>`, routing each AAOS bus as an independent **uncompressed 48 kHz PCM** node on the Linux host—with **zero AOSP guest image changes**.

```text
Guest AAOS 17 VM (UNCHANGED)
  VLC (BUS00_MEDIA) + Organic Maps TTS (BUS01_NAV_GUIDANCE) + Alerts (BUS02..05)
    → AudioFlinger → AIDL Audio HAL (TinyALSA) → virtio-snd
    → crosvm (--sound=/tmp/cf-audio-reroute.sock)
         │  ViOS v2 (Unix SOCK_SEQPACKET + memfd shared memory)
         ▼
  cf-audio-reroute (host C++17 daemon)
    ├── cf-bus00-media      (48 kHz PCM) ─┐
    ├── cf-bus01-nav        (48 kHz PCM) ─┼→ Host PipeWire / Virtual ALSA (snd-aloop)
    ├── cf-bus02-notif      (48 kHz PCM) ─┤      → Local USB DAC / Reference Speakers / DSP
    ├── cf-bus03-phone      (48 kHz PCM) ─┤
    ├── cf-bus04-assistant  (48 kHz PCM) ─┤
    ├── cf-bus05-system     (48 kHz PCM) ─┘
    └── cf-mic-in           (Capture)

  (Cuttlefish webRTC & Chromium kiosk stay strictly display + touch — zero audio!)
```

---

## AAOS Bus Mapping (Matches AOSP 17 `aosp_cf_arm64_auto`)

| ViOS `stream_id` | Direction | AAOS Bus (`car_audio_configuration.xml`) | PipeWire Node Name | `snd-aloop` Device (`--alsa-loopback`) |
|---:|---|---|---|---|
| `0` | Capture | `PRIMARY_AUDIO_ZONE` Mic | `cf-mic-in` | — |
| `1` | Playback | `BUS00_MEDIA_CARD_0_DEV_0` | `cf-bus00-media` | `hw:Loopback,0,0` |
| `2` | Playback | `BUS01_NAV_GUIDANCE_CARD_0_DEV_1` | `cf-bus01-nav` | `hw:Loopback,0,1` |
| `3` | Playback | `BUS02_NOTIFICATION_CARD_0_DEV_2` | `cf-bus02-notif` | `hw:Loopback,0,2` |
| `4` | Playback | `BUS03_PHONE_CARD_0_DEV_3` | `cf-bus03-phone` | `hw:Loopback,0,3` |
| `5` | Playback | `BUS04_ASSISTANT_CARD_0_DEV_4` | `cf-bus04-assistant` | `hw:Loopback,0,4` |
| `6` | Playback | `BUS05_SYSTEM_CARD_0_DEV_5` | `cf-bus05-system` | `hw:Loopback,0,5` |

---

## Building on Linux (Raspberry Pi OS Trixie ARM64 / Ubuntu / Debian)

### 1. Install build dependencies
```bash
sudo apt update
sudo apt install -y build-essential cmake pkg-config libpipewire-0.3-dev libasound2-dev
```

### 2. Compile
```bash
cmake -B build
cmake --build build -j
```
CMake automatically enables the **PipeWire** backend (`libpipewire-0.3`) and **ALSA / `snd-aloop`** backend (`alsa`) when detected.

---

## Quick Start with Cuttlefish (Zero Rebuild Required)

### 1. Install the reversible `crosvm` audio redirect hook
```bash
chmod +x hooks/install-cf-hook.sh hooks/uninstall-cf-hook.sh
./hooks/install-cf-hook.sh /home/neura/cf-fenrir
```
*(When `/tmp/cf-audio-reroute.sock` exists, `crosvm` connects to `cf-audio-reroute`. When `cf-audio-reroute` is stopped, Cuttlefish transparently falls back to stock WebRTC audio. Run `./hooks/uninstall-cf-hook.sh /home/neura/cf-fenrir` anytime to restore the untouched binary.)*

### 2. Start `cf-audio-reroute` before launching Cuttlefish
```bash
# Default: native PipeWire per-bus nodes routed to default sink (e.g. Bowers & Wilkins MM-1 USB DAC)
./build/cf-audio-reroute --socket /tmp/cf-audio-reroute.sock --backend pipewire --verbose
```

Other backend examples:
```bash
# Pin PipeWire playback to a specific USB DAC AND capture to a specific USB microphone (`wpctl status`)
./build/cf-audio-reroute --backend pipewire \
  --target-sink alsa_output.usb-Bowers___Wilkins_MM-1-00.analog-stereo \
  --target-source alsa_input.usb-YOUR_USB_MIC-00.mono-fallback

# Route directly to ALSA (playback + optional separate USB mic capture device)
./build/cf-audio-reroute --backend alsa --alsa-device default --alsa-capture-device plughw:1,0

# Route each AAOS playback bus to a separate Virtual ALSA loopback subdevice (requires `sudo modprobe snd-aloop`)
./build/cf-audio-reroute --backend alsa --alsa-loopback
```

### 3. Start Cuttlefish and verify full-duplex playback + USB mic capture
```bash
~/start-fenrir.sh
```
*(Tip: When using Cuttlefish's Chromium WebRTC kiosk alongside `cf-audio-reroute`, launch Chromium with `--mute-audio --disable-audio-output` so its idle WebRTC audio sink does not contend with PipeWire's quantum on your USB DAC.)*

On the host, verify independent active AAOS buses while playing music in VLC, turn-by-turn offline neural TTS (Sherpa-ONNX Piper) in Organic Maps, and recording from the host USB microphone inside the AAOS guest:
```bash
pw-top
wpctl status
```
You should see **`cf-bus00-media`**, **`cf-bus01-nav`**, and **`cf-mic-in`** streaming uncompressed PCM directly to/from your host USB DAC and USB microphone—even with the Chromium WebRTC tab muted or closed!

Quick USB mic smoke test from inside Cuttlefish ADB (records 5 seconds from the Pi's USB mic via `virtio-snd` and plays it back on the B&W MM-1):
```bash
adb -s 127.0.0.1:6520 shell "tinycap /data/local/tmp/mic_test.wav -D 0 -d 0 -c 2 -r 48000 -b 16 -T 5"
adb -s 127.0.0.1:6520 shell "tinyplay /data/local/tmp/mic_test.wav -D 0 -d 0"
```

---

## Upstreamable Patches

- **Upstream `crosvm` 4-byte playback fix:** [patches/crosvm-vios-double-consume.patch](patches/crosvm-vios-double-consume.patch) fixes a double-consume bug in `crosvm`'s `vios_backend` (`worker.rs` + `streams.rs`) that silently drops the first 4 bytes (one stereo S16LE frame) of every playback period (`-976.6 ppm` rate deficit). Until your `crosvm` binary is rebuilt with this patch, `cf-audio-reroute` automatically detects the `period - 4` signature and restores the period length—turning into a zero-overhead no-op once patched.
- **Cuttlefish Phase-2 host flag:** [patches/cuttlefish-external-audio.patch](patches/cuttlefish-external-audio.patch) adds native `cvd start --external_audio_server_path=/tmp/cf-audio-reroute.sock` support without needing a wrapper hook.

---

## Technical Write-Up

For architecture details, `crosvm` root-cause trace, and Raspberry Pi 5 scheduling benchmarks, see the engineering post:
- [Decoupling Cuttlefish Audio from WebRTC: Per-Bus PipeWire Routing, a crosvm 4-Byte Bug, and Pi 5 Scheduling Limits](https://neurawin.net/blog/decoupling-cuttlefish-audio-from-webrtc/)

---

## License

Licensed under the [Apache License, Version 2.0](LICENSE).
