import esphome.codegen as cg
from esphome import pins
from esphome.components import i2c
from esphome.components.audio_dac import AudioDac
import esphome.config_validation as cv
from esphome.const import CONF_BITS_PER_SAMPLE, CONF_ID, CONF_MIC_GAIN, CONF_SAMPLE_RATE

DEPENDENCIES = ["i2c"]

es8389_ns = cg.esphome_ns.namespace("es8389")
ES8389 = es8389_ns.class_("ES8389", AudioDac, cg.Component, i2c.I2CDevice)

CONF_PA_PIN = "pa_pin"
CONF_DAC_REFERENCE = "dac_reference"

# ES8389 PGA steps (dB -> register code, bits [3:0] of REG0x72/0x73)
MIC_GAIN = {
    "0DB": 0x0, "3.5DB": 0x1, "6.5DB": 0x2, "9.5DB": 0x3, "12.5DB": 0x6, "15.5DB": 0x7,
    "18.5DB": 0x8, "21.5DB": 0x9, "24.5DB": 0xA, "27.5DB": 0xB, "30.5DB": 0xC,
    "33.5DB": 0xD, "36.5DB": 0xE,
}

_validate_bits = cv.float_with_unit("bits", "bit")

CONFIG_SCHEMA = (
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(ES8389),
            cv.Optional(CONF_BITS_PER_SAMPLE, default="16bit"): cv.All(
                _validate_bits, cv.int_, cv.one_of(16, 24, 32)
            ),
            cv.Optional(CONF_SAMPLE_RATE, default=16000): cv.one_of(16000, 48000, int=True),
            cv.Optional(CONF_MIC_GAIN, default="24.5DB"): cv.one_of(*MIC_GAIN, upper=True),
            # Speaker amplifier (NS4150B) enable; Korvo-1: GPIO7
            cv.Optional(CONF_PA_PIN): pins.gpio_output_pin_schema,
            # true (as in esp-bsp): right ADC channel = DAC reference (for echo cancellation),
            # the microphone is then only on the left channel
            cv.Optional(CONF_DAC_REFERENCE, default=True): cv.boolean,
        }
    )
    .extend(cv.COMPONENT_SCHEMA)
    .extend(i2c.i2c_device_schema(0x10))
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await i2c.register_i2c_device(var, config)
    cg.add(var.set_bits_per_sample(config[CONF_BITS_PER_SAMPLE]))
    cg.add(var.set_sample_rate(config[CONF_SAMPLE_RATE]))
    cg.add(var.set_mic_gain(MIC_GAIN[config[CONF_MIC_GAIN]]))
    cg.add(var.set_dac_reference(config[CONF_DAC_REFERENCE]))
    if CONF_PA_PIN in config:
        pin = await cg.gpio_pin_expression(config[CONF_PA_PIN])
        cg.add(var.set_pa_pin(pin))
