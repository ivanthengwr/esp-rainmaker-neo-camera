# Speaker sub-board for the ESP32-P4X-EYE

The stock board has a microphone and no speaker. This sub-board adds an ES8311 codec and an
amplifier on the 20-pin header, which the firmware uses for talkback, UI sounds and voice
replies.

| Signal | GPIO |
| --- | --- |
| I2S MCLK | 53 |
| I2S BCLK | 6 |
| I2S LRCK | 7 |
| I2S DATA (to codec) | 8 |
| Amplifier enable | 10 |
| I2C | shared with the camera sensor bus (ES8311 at 0x18) |

Files:

- `SCH_ESP32-P4-Eye_Speaker_V1.0_20260204.pdf`: schematic.
- `p4x-eye-top-case.STL`, `p4x-eye-buttom-case.STL`: a printable case with room for the
  sub-board and a speaker.

The firmware enables it with `CONFIG_BSP_AUDIO_SPEAKER_SUBBOARD=y` (set in the example's
`sdkconfig.defaults`). With no sub-board fitted the speaker fails to open at boot, the camera
logs `Speaker unavailable` and carries on without sound output.
