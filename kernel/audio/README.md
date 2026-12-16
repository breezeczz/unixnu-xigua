# xigua kernel audio & haptics

`xigua` reuses the standalone [NativeIOA2Audio](https://github.com/breezeczz/NativeIOA2Audio) community driver (linked at `../../drivers/NativeIOA2Audio`) for pure-kernel `IOAudio2Device` endpoint publishing against stock prelinked `com.apple.iokit.IOAudio2Family` on iOS 27.0.1 (`24A446`).

Board-specific code and policy remain in this directory:

- `XiguaIOA2Audio.h` / `XiguaIOA2Audio.cpp`: thin `xigua` board adapter preserving the `g_xigua_ioa2_state` / `xigua_ioa2_*` / `native_audio_service` ABI for `XiguaAudioPcm.cpp` and `XiguaAudioPlayback27.cpp`, enabling the 19.2 MHz 3-wrap ZTS slew (`{716, 1126, 1280}`), parsing `x27-hap`, and wiring `XiguaHaptics*` into `NativeIOA2ActuatorOps` with `XIGUA_IOA2_ACTUATOR_BUCKET_FRAMES = 369`.
- `XiguaAudioPcm.cpp`: `xigua`-specific SM8550 AudioReach/GPR PCM backend, DMA/SMMU lease, TFA9874 amp and WCD938x mic wiring.
- `XiguaHaptics27.c`, `XiguaHapticsAudio.h`, `XiguaHapticsService27.cpp`: PM8550B HAP525 SPMI LRA driver and `AHSFirmwareReadyNotifier` service.
- `XiguaVoiceCallState.h`, `XiguaVoiceDemand.inc`, `XiguaVoiceGraphProbe.inc`: board voice call state and handoff helpers.
