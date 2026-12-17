# ESPHome voice assistant on the ESP32-S31-Korvo-1

Turn the Espressif **ESP32-S31-Korvo-1 V1.1** into a Home Assistant voice assistant and media player with ESPHome:

- on-device wake word (micro_wake_word: "Okay Nabu", "Hey Jarvis")
- Assist pipeline through Home Assistant, answers on the board's own speakers
- media player for Home Assistant / Music Assistant at 48 kHz, stereo music, announcements with ducking
- an ESPHome driver for the **ES8389** codec (not in ESPHome itself yet)

Tested with ESPHome 2026.12.1 and ESP-IDF 6.1.1.

## Hardware

| Part | Connection |
|---|---|
| ES8389 codec | I2C GPIO0 (SDA) / GPIO1 (SCL), address 0x10 |
| I2S | BCLK GPIO3, LRCK GPIO4, DOUT GPIO5 (to codec), DIN GPIO6 (from codec), no MCLK |
| Speaker amplifiers | 2x NS4150B, enable GPIO7, left and right speaker output (4 Ω, 3 W) |
| Microphones | 2 analog mics on the codec (left/right ADC channel) |
| Status LED | WS2812 on GPIO37 |

The optional LCD sub board (ESP32-S3-LCD-EV-Board-SUB3) works with `mipi_rgb` + LVGL; it is not part of this example.

## Getting started

1. Copy `components/` and `korvo1-voice.yaml` into your ESPHome config folder
   (or use the `github://` source shown in the YAML).
2. Copy `secrets.yaml.example` to `secrets.yaml` and fill it in.
3. Flash once over USB (the USB-UART port), after that over the air.
4. Adopt the device in Home Assistant and pick an Assist pipeline for it.

## Pitfalls (the reason this repo exists)

### 1. Uncalibrated chips: one crash on first boot → disable OTA rollback
Early boards carry **ESP32-S31 rev 0.0 engineering samples, sold as "uncalibrated"**. These sometimes crash once on the very first boot after power-on with a `CPU_LOCKUP_RESET` inside `esp_ocode_calib_init`, then reboot by themselves and run fine.
The crash is harmless, but with OTA rollback enabled the bootloader treats it as a failed new firmware and **rolls back to the previous firmware after every OTA update**. Hence:

```yaml
esp32:
  framework:
    advanced:
      enable_ota_rollback: false
```

`safe_mode` stays active, so a firmware that really keeps crashing still ends up in safe mode.
Expect one extra reboot after unplugging the board; that is this crash, not your config.

### 2. Stable 48 kHz needs `use_apll: true`
Without it the I2S clock comes from a fractional divider. The sound then changed with every reset: sometimes clear, sometimes crackling or hissing, and the microphone delivered full-scale noise (so the wake word stopped working). Codec registers were identical in good and bad boots; re-initialising the codec did not help. With the audio PLL (`use_apll: true` on both microphone and speaker) every boot is clean.

### 3. Use 16-bit I2S slots
32-bit slots gave only noise. With 16-bit slots BCLK is 32 × sample rate, which is what the driver's clock table expects (1.536 MHz at 48 kHz, 512 kHz at 16 kHz).

### 4. The ES8389 needs BCLK while it is configured
The codec has no MCLK pin here and derives its clock from BCLK. Without BCLK it drops into standby, so a configuration written during `setup()` (before any I2S clock runs) is only partly effective. The example therefore starts the speaker (which drives the clocks in full duplex, `timeout: never`) and calls `id(codec).reinit()` once the API client connects.

### 5. First I2C transfer after power-up may not be ACKed
The driver reads the chip ID up to three times before writing.

### 6. Shutdown
A restart while recording can leave I2S DMA running (ESP-IDF on the S31), so the assistant, wake word and microphone are stopped in `on_shutdown`.

## ES8389 component

```yaml
audio_dac:
  - platform: es8389
    id: codec
    sample_rate: 48000       # 16000 or 48000
    bits_per_sample: 16bit
    dac_reference: false     # true: right ADC channel = DAC loopback for echo cancellation
    mic_gain: 24.5DB         # 0DB .. 36.5DB
    pa_pin: GPIO7            # optional amplifier enable
```

Volume is mapped in dB (−45 dB … 0 dB) so the whole slider is usable. `id(codec).dump_registers()` logs all registers for debugging. The ES8389 has no hardware EQ; for more bass use the DSP settings of Music Assistant (per player).

## Credits and license

- ES8389 register sequences and clock coefficients: Espressif [esp_codec_dev](https://github.com/espressif/esp-adf/tree/master/components/esp_codec_dev) (Apache-2.0), see `NOTICE`.
- Many thanks to **Sergio Gasquez** ([@SergioGasquez](https://github.com/SergioGasquez)) for the Rust [korvo-voice-assistant](https://github.com/SergioGasquez/korvo-voice-assistant) project and its es8389 driver. It was the first working voice setup on this board I could find, and it showed the way on the hard parts: the codec needs a running BCLK while it is configured, the first I2C transfer after power-up can fail, and the 48 kHz clock settings.
- Licensed under the Apache License 2.0.

Issues and pull requests welcome. Wanted: other sample rates, TDM mode, echo cancellation with `dac_reference: true`, the LCD sub board as an example.
