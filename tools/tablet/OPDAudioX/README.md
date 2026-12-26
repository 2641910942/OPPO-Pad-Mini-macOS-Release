# OPDAudioX — Native macOS ARM64 Userspace Port of Stock OplusAudioX

OPDAudioX links [MNN 2.9.2](https://github.com/alibaba/MNN/tree/2.9.2) statically for macOS ARM64 and loads the speaker DSP and presets from your own tablet. MNN is an Apache-2.0 dependency. Keep the upstream license and applicable third-party notices with any redistributed binaries.

The Android MNN build uses register `x18`, which [Apple reserves on ARM64](https://developer.apple.com/documentation/xcode/writing-arm64-code-for-apple-platforms). The daemon and CLI ignore any extracted `libMNN.so`. The native bridge supports the MNN imports used by the tested OPD2515 AudioX version `0x25122401`.

## Architecture

```text
macOS Apps (Music / Safari / QuickTime / IINA / afplay)
  │
  ▼  48 kHz stereo Float32 + macOS Volume/Mute
OPDAudioX.driver  (/Library/Audio/Plug-Ins/HAL/OPDAudioX.driver)
  │  Lock-free shared-memory ring (/tmp/opd-audiox-shm.v1) — zero ELF/locks in coreaudiod
  ▼
opd-audioxd  (/usr/local/bin/opd-audioxd, LaunchDaemon org.unixnu.opd-audioxd)
  │  AArch64 ELF64 loader + Bionic→Darwin ABI shim + TPIDR_EL0→TPIDRRO_EL0 canary bridge
  │  Runs user-supplied liboplus_audiox.so + native MNN (480-frame / 10 ms Q31 blocks)
  │  Auto-selects SPK_<SCENE>_lvl<1..5>.bin + SPAT_AUDIOX_ROOMMODEL_{MUSIC,MOVIE}_SPK.bin
  │  Mirrors macOS Volume +/- & Mute to hardware Speaker; stops AudioUnit on idle (0% CPU)
  ▼
OPPO Pad Mini Speakers (Opd2515AudioDevice → ADSP SpeakerBoost 7.0 Closed-Loop Smart PA → Dual TFA9866)
```

## Runtime Files (User-Supplied from Own OPD2515 Android)

Place your own extracted files under `/Users/macos/Library/Firmware/audiox/`:
- `lib64/liboplus_audiox.so`
- `etc/audio/audiox_param/SPK_{COMMON,MOVIE,MUSIC,GAME1,GAME2,VOICE}_lvl{1..5}.bin`
- `etc/spatializer/SPAT_AUDIOX_ROOMMODEL_{MUSIC,MOVIE}_SPK.bin`

## Build & Install

Use an Apple Silicon Mac with Xcode command line tools and CMake. The first build downloads the pinned MNN source archive and checks its SHA-256 before extraction. For offline builds, pass `MNN_ARCHIVE=/absolute/path/to/MNN-2.9.2.tar.gz` to make. The archive must match the GitHub tag tarball specified in the Makefile.

```bash
make -C tools/tablet/OPDAudioX all
```

For an offline DSP smoke test, set `FW_DIR` to the directory containing `lib64/` and `etc/`. This processes synthetic input in memory without starting CoreAudio. It checks all six scenes, including the game2 volume 14 → 15 transition, 8,000 consecutive movie blocks, and recovery after a failed preset load. Switching presets rebuilds the DSP object because the previous preset can close the AIDE model. Within one preset, volume updates reuse the object.

```bash
make -C tools/tablet/OPDAudioX test-runtime FW_DIR=/absolute/path/to/audiox
```

Run installation only on the target tablet. It restarts CoreAudio. When building on a Mac, copy the installation script and its adjacent build products and launch plist to the tablet first.

```bash
bash tools/tablet/OPDAudioX/install.sh
```

To uninstall cleanly:
```bash
bash tools/tablet/OPDAudioX/install.sh --uninstall
```

## Live Control CLI (`opd-audiox-ctl`)

```bash
opd-audiox-ctl status                              # live scene, vol_lvl, blocks_ok, underruns, avg_us
opd-audiox-ctl scene music                         # music | movie | common | game1 | game2 | voice
opd-audiox-ctl bypass on                           # instant A/B bypass ON (pass-through)
opd-audiox-ctl bypass off                          # instant A/B bypass OFF (OplusAudioX active)
opd-audiox-ctl select-audiox                       # set macOS default output -> OplusAudioX
opd-audiox-ctl select-raw                          # set macOS default output -> raw Speaker
```
