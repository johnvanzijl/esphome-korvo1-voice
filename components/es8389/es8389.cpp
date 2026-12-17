#include "es8389.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"
#include <cinttypes>
#include <cmath>

// Register sequences and clock coefficients: Espressif esp_codec_dev, device/es8389/es8389.c
// (SPDX-License-Identifier: Apache-2.0). Ported to an ESPHome audio_dac component.

namespace esphome::es8389 {

static const char *const TAG = "es8389";

// PGA analog input select (bits [6:4] of REG0x72/0x73): differential MIC1P-MIC1N / MIC2N-MIC1P
static constexpr uint8_t ADCL_INSEL = 1;
static constexpr uint8_t ADCR_INSEL = 1;

struct Coeff {
  uint32_t mclk;  // internal MCLK = 2 x SCLK (esp_codec_dev: rate x bits x 4)
  uint32_t lrck;
  uint8_t r04, r05, r06, r07, r08, r09, r0a, r0f, r11, r21, r22, r26, r30, r41, r42, r43, rf0, rf1, r16, r18, r19;
};

// 16 kHz and 48 kHz rows; for other rates add rows from esp_codec_dev coeff_div.
static const Coeff COEFFS[] = {
    // 16 kHz, 16 bit, with DAC reference (internal MCLK 1.024 MHz)
    {1024000, 16000, 0x00, 0x45, 0x24, 0xC0, 0x01, 0xD1, 0x90, 0x00, 0x00, 0x1F, 0x7F, 0xBF, 0xC0, 0xFF, 0x7F, 0x00,
     0x12, 0x00, 0x12, 0x31, 0x0E},
    // 16 kHz, 16 bit, without DAC reference (internal MCLK 512 kHz)
    {512000, 16000, 0x00, 0x55, 0x84, 0xD0, 0x01, 0xC1, 0x90, 0x00, 0x00, 0x1F, 0x7F, 0xBF, 0xC0, 0xFF, 0x7F, 0x00,
     0x12, 0x00, 0x12, 0x31, 0x0E},
    // 48 kHz, 16-bit slots (BCLK 1.536 MHz) - esp_codec_dev coeff_div / es8389 Rust crate
    {1536000, 48000, 0x00, 0x45, 0xA4, 0xD0, 0x10, 0xD1, 0x80, 0x00, 0x00, 0x1F, 0x7F, 0xBF, 0xC0, 0x7F, 0x7F, 0x00,
     0x12, 0x00, 0x35, 0x91, 0x28},
};

static const Coeff *find_coeff(uint32_t mclk, uint32_t rate) {
  for (const auto &c : COEFFS)
    if (c.mclk == mclk && c.lrck == rate)
      return &c;
  return nullptr;
}

bool ES8389::upd_(uint8_t reg, uint8_t mask, uint8_t val) {
  uint8_t v = 0;
  if (!this->read_byte(reg, &v))
    return false;
  v = (v & ~mask) | (val & mask);
  return this->write_byte(reg, v);
}

#define ES8389_FAIL(x) \
  if (!(x)) { \
    this->mark_failed(); \
    return; \
  }

void ES8389::setup() {
  if (this->pa_pin_ != nullptr) {
    this->pa_pin_->setup();
    this->pa_pin_->digital_write(false);
  }
  // The first I2C transfer after power-up is sometimes not ACKed (see the es8389 Rust example):
  // try reading the chip ID up to 3 times before writing anything.
  uint8_t id1 = 0, id2 = 0;
  bool gevonden = false;
  for (int poging = 1; poging <= 3 && !gevonden; poging++) {
    gevonden = this->read_byte(0xFD, &id1) && this->read_byte(0xFE, &id2);
    if (!gevonden)
      delay(10);
  }
  if (!gevonden) {
    ESP_LOGE(TAG, "ES8389 does not respond on I2C");
    this->mark_failed();
    return;
  }
  ESP_LOGD(TAG, "ES8389 chip-ID %02X %02X", id1, id2);
  // Initial configuration. Without BCLK the ES8389 drops into analog standby, so everything is
  // configured again once the I2S clock is running (call reinit() after the API client connects).
  ES8389_FAIL(this->init_codec_());
}

bool ES8389::init_codec_() {
  bool ok = this->open_();
  ok &= this->config_sample_();
  ok &= this->bias_on_();
  // unmute ADC (REG0x20 bits[1:0]) and set mic gain
  ok &= this->upd_(0x20, 0x03, 0x00);
  ok &= this->w_(0x72, (ADCL_INSEL << 4) | (this->mic_gain_ & 0x0F));
  ok &= this->w_(0x73, (ADCR_INSEL << 4) | (this->mic_gain_ & 0x0F));
  ok &= this->set_volume(this->volume_);
  if (this->is_muted_)
    ok &= this->set_mute_state_(true);
  if (this->pa_pin_ != nullptr)
    this->pa_pin_->digital_write(true);
  return ok;
}

void ES8389::reinit() {
  if (this->init_codec_()) {
    ESP_LOGD(TAG, "Codec re-initialised (I2S clock running)");
  } else {
    ESP_LOGW(TAG, "Codec re-initialisation failed");
  }
}

bool ES8389::open_() {
  bool ok = true;
  ok &= this->w_(0xF3, 0x00);
  ok &= this->w_(0x00, 0x7E);
  ok &= this->w_(0xF3, 0x38);
  ok &= this->w_(0x24, 0x64);
  ok &= this->w_(0x25, 0x04);
  ok &= this->w_(0x45, 0x03);
  ok &= this->w_(0x60, 0x2A);
  ok &= this->w_(0x61, 0xC9);
  ok &= this->w_(0x62, 0x4F);
  ok &= this->w_(0x63, 0x06);
  ok &= this->w_(0x6B, 0x00);
  ok &= this->w_(0x6D, 0x16);
  ok &= this->w_(0x6E, 0xAA);
  ok &= this->w_(0x6F, 0x66);
  ok &= this->w_(0x70, 0x99);
  ok &= this->w_(0x23, 0x00);
  ok &= this->w_(0x72, ADCL_INSEL << 4);
  ok &= this->w_(0x73, ADCR_INSEL << 4);
  ok &= this->w_(0x10, 0xC4);
  ok &= this->w_(0x01, 0x08);
  ok &= this->w_(0xF1, 0x00);
  static const uint8_t R12_1C[] = {0x01, 0x01, 0x01, 0x01, 0x35, 0x09, 0x91, 0x28, 0x01, 0x01, 0x11};
  for (uint8_t i = 0; i < sizeof(R12_1C); i++)
    ok &= this->w_(0x12 + i, R12_1C[i]);
  ok &= this->w_(0x2A, 0x00);
  ok &= this->w_(0x20, 0x60);  // S16_LE (3<<5), I2S
  ok &= this->w_(0x40, 0x60);
  ok &= this->w_(0xF0, 0x01);
  ok &= this->w_(0x02, 0x00);
  ok &= this->w_(0x04, 0x00);
  ok &= this->w_(0x05, 0x10);
  ok &= this->w_(0x06, 0x00);
  ok &= this->w_(0x07, 0xC0);
  ok &= this->w_(0x08, 0x00);
  ok &= this->w_(0x09, 0xC0);
  ok &= this->w_(0x0A, 0x80);
  ok &= this->w_(0x0B, 0x04);
  ok &= this->w_(0x0C, 0x01);
  ok &= this->w_(0x0D, 0x00);
  ok &= this->w_(0x0F, 0x10);
  ok &= this->w_(0x21, 0x1F);
  ok &= this->w_(0x22, 0x7F);
  ok &= this->w_(0x2F, 0xC0);
  ok &= this->w_(0x30, 0xF4);
  ok &= this->w_(0x31, 0x00);
  ok &= this->w_(0x44, 0x00);
  ok &= this->w_(0x41, 0x7F);
  ok &= this->w_(0x42, 0x7F);
  ok &= this->w_(0x43, 0x10);
  ok &= this->w_(0x49, 0x0F);
  ok &= this->w_(0x4C, 0xC0);
  ok &= this->w_(0x00, 0x00);
  ok &= this->w_(0x03, 0xC1);
  ok &= this->w_(0x00, 0x01);
  ok &= this->w_(0x4D, 0x00);
  ok &= this->w_(0x26, 191);
  ok &= this->w_(0x27, 191);
  ok &= this->w_(0x28, 191);
  ok &= this->w_(0x46, 191);
  ok &= this->w_(0x47, 191);
  ok &= this->w_(0x48, 95 << 1);
  ok &= this->upd_(0x01, 0x01, 0x00);  // slave
  ok &= this->upd_(0x02, 0xC0, 1 << 6);  // internal MCLK derived from SCLK
  ok &= this->upd_(0x02, 0x02, 0x00);    // MCLK not inverted
  if (this->dac_reference_) {
    ok &= this->upd_(0x23, 0x80, 0x80);  // ADCL = microphone, ADCR = DAC reference
    ok &= this->w_(0xF0, 0x12 + (1 << 3));
  } else {
    ok &= this->w_(0xF0, 0x12);
  }
  ok &= this->upd_(0x02, 0x01, 0x00);  // SCLK not inverted
  return ok;
}

bool ES8389::config_sample_() {
  // Clock from BCLK: two slots of bits_ per frame -> BCLK = 2 x bits x sample rate (16 bit: 512 kHz at 16 kHz).
  const uint32_t mclk = this->sample_rate_ * this->bits_ * 2;
  const Coeff *c = find_coeff(mclk, this->sample_rate_);
  if (c == nullptr) {
    ESP_LOGE(TAG, "No clock setting for %" PRIu32 " Hz at %u bit (internal MCLK %" PRIu32 " Hz)", this->sample_rate_,
             this->bits_, mclk);
    return false;
  }
  bool ok = true;
  ok &= this->w_(0x04, c->r04);
  ok &= this->w_(0x05, c->r05);
  ok &= this->w_(0x06, c->r06);
  ok &= this->w_(0x07, c->r07);
  ok &= this->w_(0x08, c->r08);
  ok &= this->w_(0x09, c->r09);
  ok &= this->w_(0x0A, c->r0a);
  ok &= this->upd_(0x0F, 0xC0, c->r0f);
  ok &= this->w_(0x11, c->r11);
  ok &= this->w_(0x21, c->r21);
  ok &= this->w_(0x22, c->r22);
  ok &= this->w_(0x26, c->r26);
  ok &= this->upd_(0x30, 0xC0, c->r30);
  ok &= this->w_(0x41, c->r41);
  ok &= this->w_(0x42, c->r42);
  ok &= this->upd_(0x43, 0x81, c->r43);
  ok &= this->upd_(0xF0, 0x73, c->rf0);
  ok &= this->w_(0xF1, c->rf1);
  ok &= this->w_(0x16, c->r16);
  ok &= this->w_(0x18, c->r18);
  ok &= this->w_(0x19, c->r19);
  // word length and I2S format for ADC and DAC
  const uint8_t len = this->bits_ == 32 ? (4 << 5) : this->bits_ == 24 ? (0 << 5) : (3 << 5);
  ok &= this->upd_(0x20, 0xE0, len);
  ok &= this->upd_(0x40, 0xE0, len);
  ok &= this->upd_(0x0C, 0xE0, 0x00);
  ok &= this->upd_(0x20, 0x1C, 0x00);
  ok &= this->upd_(0x40, 0x1C, 0x00);
  return ok;
}

bool ES8389::bias_on_() {
  bool ok = true;
  ok &= this->w_(0x4D, 0x00);
  ok &= this->upd_(0x69, 0x20, 0x20);
  ok &= this->w_(0x61, 0xD9);
  ok &= this->w_(0x64, 0x8F);
  ok &= this->w_(0x10, 0xE4);
  ok &= this->w_(0x00, 0x01);
  ok &= this->w_(0x03, 0xC3);
  ok &= this->w_(0x24, 0x6A);
  ok &= this->w_(0x25, 0x0A);
  return ok;
}

void ES8389::dump_registers() {
  // Diagnostics: log all relevant registers (16 per line)
  static const uint8_t blocks[][2] = {{0x00, 0x80}, {0xF0, 0x100 - 0xF0}};
  ESP_LOGI(TAG, "ES8389 register dump (sample rate %" PRIu32 ", %u bit):", this->sample_rate_, this->bits_);
  for (auto &b : blocks) {
    for (int start = b[0]; start < b[0] + b[1]; start += 16) {
      char line[16 * 3 + 1];
      int p = 0;
      for (int r = start; r < start + 16; r++) {
        uint8_t v = 0;
        if (!this->read_byte(static_cast<uint8_t>(r), &v)) {
          p += snprintf(line + p, sizeof(line) - p, "-- ");
        } else {
          p += snprintf(line + p, sizeof(line) - p, "%02X ", v);
        }
      }
      ESP_LOGI(TAG, "  %02X: %s", start, line);
    }
  }
}

void ES8389::on_audio_started() {
  // Speaker start: only re-enable the analog side (bias_on) and unmute the ADC. No full re-init here:
  // that briefly powers the codec down (REG0x00) while audio is already starting -> bad sound.
  bool ok = this->bias_on_();
  ok &= this->upd_(0x20, 0x03, 0x00);
  if (!ok)
    ESP_LOGW(TAG, "Re-enabling codec after I2S clock start failed");
  else
    ESP_LOGD(TAG, "Speaker started: analog side re-enabled, ADC unmuted");
}

uint8_t ES8389::volume_reg_() const {
  // 0x00 = -95.5 dB ... 0xBF = 0 dB (0.5 dB per step); never above 0 dB (distortion).
  // Volume in dB: 0 = silent, otherwise linear in dB from -45 dB (1%) to 0 dB (100%) so the whole slider is usable.
  const float v = clamp(this->volume_, 0.0f, 1.0f);
  if (v <= 0.0f)
    return 0;
  const int steps = static_cast<int>(lroundf((1.0f - v) * 90.0f));  // 90 x 0.5 dB = 45 dB
  return static_cast<uint8_t>(0xBF - steps);
}

bool ES8389::set_volume(float volume) {
  this->volume_ = clamp(volume, 0.0f, 1.0f);
  if (this->is_muted_)
    return true;
  const uint8_t r = this->volume_reg_();
  return this->w_(0x46, r) && this->w_(0x47, r);
}

bool ES8389::set_mute_state_(bool mute_state) {
  this->is_muted_ = mute_state;
  const uint8_t r = mute_state ? 0x00 : this->volume_reg_();
  return this->w_(0x46, r) && this->w_(0x47, r);
}

void ES8389::dump_config() {
  ESP_LOGCONFIG(TAG,
                "ES8389 Audio Codec:\n"
                "  Sample rate: %" PRIu32 " Hz\n"
                "  Bits per sample: %u\n"
                "  DAC reference on ADCR: %s\n"
                "  Mic gain code: 0x%X",
                this->sample_rate_, this->bits_, YESNO(this->dac_reference_), this->mic_gain_);
  LOG_I2C_DEVICE(this);
  LOG_PIN("  PA pin: ", this->pa_pin_);
  if (this->is_failed())
    ESP_LOGE(TAG, "  Communication with ES8389 failed or setup failed");
}

}  // namespace esphome::es8389
