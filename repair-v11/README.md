# HiLily Zhengchen V1.1 — targeted update

Only for the ESP32-S3 Zhengchen 1.54 TFT WiFi V1.0 tree. Install from the existing project root using install_hilily_v11.py. Installer verifies hashes, saves a timestamped backup, and refuses conflicting local source edits. No board wiring, sdkconfig, flash layout or NVS change.

- A fresh voice interaction hard-stops the previous music/radio stream, atomically preventing new media PCM. The producer closes its own network stream asynchronously (a pending HTTP call can take its configured timeout). New media commands received during the conversation are deferred until idle.
- Adaptive TTS prebuffer: 600 ms initial, increase by 120 ms after a drained queue, cap 960 ms, bounded wait begins on the first arriving packet; release on end-of-input. Opus decode queue limit 80, output priority 6, Opus priority 5, ESP32-S3 PSRAM Opus task stack when supported (internal fallback). This is not a UDP packet reorder buffer; missing network packets still rely on existing PLC.
- Log TTS stats with queue peak, receive gap, rebuffer count and drops.
- Preserve preloaded speech models instead of freeing/reloading on Apply; avoid overwriting live model mappings. Build fails when a selected WakeNet model is missing. Verify model and physical microphone/wake performance on device.
- Keep Worker, MP3/AAC/FLAC/WAV, radio, lyrics, FFT, morning briefing, Vietnamese locale, Hi Lili config, battery and charging.
- The reference TienHuyIoT develop_vn stops media when leaving idle and uses PSRAM task stacks. This patch adapts those ideas to the current project's different audio architecture.

Validation: 5 targeted host tests passed. Full suite: 101/103 passed, the same two preexisting unrelated board menu/flash option tests failed. No ESP-IDF 6.1 toolchain or device here; real firmware compile and wake/TTS/music hardware validation pending. Increased TTS buffer adds up to about 600–960 ms buffering when needed. Do not erase flash; flash with idf.py flash.

Compiler hotfix: explicitly instantiate std::clamp<uint32_t> and cast TTS counters for printf-format portability on Xtensa.
