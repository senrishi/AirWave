# AirWave — Low-Latency Windows → Android Audio Streamer

Engineered specifically for **Windows PC → Android phone** audio streaming over **2.4 GHz Wi-Fi**.

## Architecture

```text
Windows PC (AirWaveServer.exe)           2.4 GHz Wi-Fi           Android Phone (AirWave APK)
┌──────────────────────────────┐                                ┌─────────────────────────────┐
│ WASAPI Loopback (48 kHz f32) │                                │ Oboe (AAudio LowLatency /   │
│ Opus 5 ms RESTRICTED_LOWDELAY│ ── UDP + qWAVE WMM QoS ──────▶ │   Exclusive mode, 2× burst) │
│ + 2-frame piggyback shield   │    port 48100 (audio/ctrl)     │ Lock-free SPSC ring buffer  │
│ Auto-Discovery responder     │ ◀── UDP broadcast/multicast ── │ PI cubic drift resampler    │
│ Native Win32 GUI + Tray icon │    port 48101 (discovery)      │ Adaptive jitter buffer      │
└──────────────────────────────┘                                │ ForegroundService + WifiLock│
                                                                └─────────────────────────────┘
```

### Key 2.4 GHz Wi-Fi Optimizations
1. **Opus 5 ms frames (`OPUS_APPLICATION_RESTRICTED_LOWDELAY`, 128 kbps default):** ~12× smaller than raw PCM, halving Wi-Fi packet rate compared to 2.5 ms frames while keeping framing delay low.
2. **Piggyback Redundancy ("2.4 GHz Shield"):** Every UDP packet carries the current frame plus the previous 1–2 frames (`[seq][seq-1][seq-2]`). Single and double consecutive packet drops recover **instantly with 0 ms retransmission delay**.
3. **In-band FEC + PLC:** Safety net for 3+ packet interference bursts.
4. **Adaptive Jitter Buffer + Clock Drift Resampler:** Expands quickly on 2.4 GHz spikes and gently returns toward target latency (default **35 ms**). A slow PI-controlled cubic Hermite resampler keeps PC and phone DAC clocks locked indefinitely with zero glitches.
5. **Win32 qWAVE QoS + Android `WIFI_MODE_FULL_LOW_LATENCY`:** Prioritizes audio packets in the router's WMM queue and stops Android's Wi-Fi chip from entering DTIM sleep.
6. **Multi-method Device Discovery:** Uses limited broadcast (`255.255.255.255:48101`), subnet-directed broadcast, and multicast (`239.255.77.88:48101`), plus direct **manual IP:Port** connection if a router isolates broadcast traffic.

---

## Project Layout

```text
airwave-audio/
├── shared/          # C++20 core (protocol, SPSC ring buffer, jitter buffer, drift resampler, tests)
├── server-win/      # Complete native Windows GUI + tray server (+ --cli mode)
├── client-android/  # Minimal Jetpack Compose + NDK (Oboe + Opus) Android app
└── cmake/           # MinGW-w64 cross-compilation toolchain
```

## Quick Start

### 1. Windows Server (`build-win/AirWaveServer.exe`)
- Copy `AirWaveServer.exe` to your Windows 10/11 PC (standalone — zero DLLs to install).
- Run `AirWaveServer.exe` (minimizes to the system tray when minimized or closed).
- Click **Allow Firewall** once to open UDP ports `48100` (audio) and `48101` (discovery) in Windows Defender Firewall.
- For headless/scripted usage:
  ```powershell
  .\AirWaveServer.exe --cli --port 48100 --bitrate 128 --redundancy 2
  ```
- Settings persist automatically to `%APPDATA%\AirWave\airwave.ini`.

### 2. Android Client (`client-android/app/build/outputs/apk/debug/app-debug.apk`)
- Install the APK on your Android phone (Android 8.0+ / API 26+).
- Open **AirWave** on the same Wi-Fi network:
  - **Auto-Discovery:** Tap your PC under **Nearby PCs** to connect immediately.
  - **Manual:** Enter the PC's IP and port shown in the Windows app (e.g., `192.168.1.42` / `48100`) and tap **Connect**.
- Tap **Allow** on the battery-optimization banner so 2.4 GHz audio keeps playing cleanly with the screen off.
- Tune **Target Buffer** live (`20–100 ms`; **30–45 ms** is the 2.4 GHz sweet spot).

### Tips for Best 2.4 GHz Performance
- If possible, connect your **PC via Ethernet** to the router so only the phone uses 2.4 GHz airtime.
- Turn off Bluetooth on the phone while listening if you notice periodic spikes (Bluetooth shares the 2.4 GHz radio).

### USB Tethering Mode (Lowest Latency)
1. Plug your Android phone into the PC with a USB cable.
2. On Android, open **AirWave** and tap **Enable** on the **USB Tethering** card (or open **Settings → Hotspot & tethering → USB tethering**).
3. Wait ~2 seconds for Windows to bring up the USB Ethernet/RNDIS adapter—`AirWaveServer.exe` automatically lists it first with `(USB)`.
4. Tap **Scan** on Android and connect to the **USB** entry.

When connected over USB tethering, AirWave automatically switches to its ultra-low-latency profile:
- **Zero-redundancy single-frame packets** (~80–100 bytes per 5 ms frame instead of piggybacking 2 extra copies)
- **`5 ms` decoded ring cushion** (vs `15 ms` on Wi-Fi) and **`1 ms` UDP poll interval**
- **`2× burst` Oboe hardware buffer** (vs `3× burst` on Wi-Fi)
- **Separate saved buffer target:** `10–60 ms` (default **`15 ms`** on USB vs **`40 ms`** on Wi-Fi)
- Skips `qWAVE` QoS and Android `WifiLock` overhead on the USB link

## Building from Source

### Windows Server (cross-compile on Linux via MinGW-w64)
```bash
cmake -S server-win -B build-win \
  -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-x86_64.cmake \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build-win -j$(nproc)
```

### Windows Server (natively with Visual Studio / MSVC)
```powershell
cmake -S server-win -B build-win
cmake --build build-win --config Release
```

### Android Client
Open `client-android/` in Android Studio, or run:
```bash
cd client-android
gradle assembleDebug
```

### Shared Core Tests & E2E Simulation
```bash
g++ -std=c++20 -O2 -Ishared shared/tests/core_tests.cpp -o /tmp/core_tests && /tmp/core_tests
g++ -std=c++20 -O2 -Ishared shared/tests/discovery_edge_tests.cpp -o /tmp/discovery_edge_tests && /tmp/discovery_edge_tests
g++ -std=c++20 -O2 -Ishared shared/tests/e2e_opus_sim.cpp -lopus -o /tmp/e2e_opus_sim && /tmp/e2e_opus_sim
```

## CI & Automated Releases

`.github/workflows/ci-release.yml` automatically:
1. Runs all C++ unit, discovery edge-case, and E2E 2.4 GHz simulation tests.
2. Cross-compiles standalone `AirWaveServer.exe` and builds `AirWave-android.apk`.
3. Publishes a GitHub Release with `AirWaveServer.exe`, `AirWave-android.apk`, and `SHA256SUMS.txt` whenever you push a `v*` tag (or run **Actions → CI & Release → Run workflow** with a release tag):
   ```bash
   git tag v1.0.1
   git push origin v1.0.1
   ```

To produce signed release APKs in CI instead of debug-signed APKs, add these GitHub repository secrets:
- `ANDROID_KEYSTORE_BASE64` (`base64 -w0 release.keystore`)
- `ANDROID_KEYSTORE_PASSWORD`
- `ANDROID_KEY_ALIAS`
- `ANDROID_KEY_PASSWORD`

