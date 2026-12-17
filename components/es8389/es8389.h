#pragma once

#include "esphome/components/audio_dac/audio_dac.h"
#include "esphome/components/i2c/i2c.h"
#include "esphome/core/component.h"
#include "esphome/core/hal.h"

namespace esphome::es8389 {

/// ES8389 stereo codec (ADC + DAC) as I2S slave, internal MCLK derived from SCLK (no MCLK pin needed).
/// Register settings from Espressif esp_codec_dev, device/es8389 (Apache-2.0).
class ES8389 final : public audio_dac::AudioDac, public Component, public i2c::I2CDevice {
 public:
  void setup() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::DATA; }

  bool set_volume(float volume) override;
  float volume() override { return this->volume_; }
  bool set_mute_off() override { return this->set_mute_state_(false); }
  bool set_mute_on() override { return this->set_mute_state_(true); }
  bool is_muted() override { return this->is_muted_; }
  /// The ES8389 derives its clock from SCLK: re-enable the analog side after the I2S clock (re)starts.
  void on_audio_started() override;
  /// Full re-initialisation; call while the I2S clock is running (without BCLK the codec is in standby).
  void reinit();
  /// Diagnostics: log registers 0x00-0x7F and 0xF0-0xFF.
  void dump_registers();

  void set_bits_per_sample(uint8_t bits) { this->bits_ = bits; }
  void set_sample_rate(uint32_t rate) { this->sample_rate_ = rate; }
  void set_mic_gain(uint8_t gain) { this->mic_gain_ = gain; }
  void set_dac_reference(bool ref) { this->dac_reference_ = ref; }
  void set_pa_pin(GPIOPin *pin) { this->pa_pin_ = pin; }

 protected:
  bool w_(uint8_t reg, uint8_t val) { return this->write_byte(reg, val); }
  bool upd_(uint8_t reg, uint8_t mask, uint8_t val);
  bool init_codec_();
  bool open_();
  bool config_sample_();
  bool bias_on_();
  bool set_mute_state_(bool mute_state);
  uint8_t volume_reg_() const;

  uint8_t bits_{16};
  uint32_t sample_rate_{16000};
  uint8_t mic_gain_{0xA};
  bool dac_reference_{true};
  float volume_{0.85f};
  GPIOPin *pa_pin_{nullptr};
};

}  // namespace esphome::es8389
