# helix-mp3 (vendored)

Fixed-point Helix MP3 decoder, C sources only, taken from `DevLab_LibHelix` 0.9.4
(`src/libhelix-mp3`, itself from Phil Schatzmann's arduino-libhelix). Used by
`aicc_phone/voice_session.cpp` to decode the Realtime API's `mp3` output audio
(24 kHz mono, 64 kbps): six times less data than 24 kHz PCM, which the device's
TCP receive path could only pull at about real time.

`src/utils/helix_memory.c` allocates the decoder state in PSRAM.
License: RealNetworks Public Source License (see `RPSL.txt`, `LICENSE.txt`).
