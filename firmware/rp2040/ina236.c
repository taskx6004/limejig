/*
 * INA236 current/power monitor used by the LimeJig V0 DUT 5 V path.
 *
 * Schematic contract:
 *   GPIO4 = I2C0 SDA, GPIO5 = I2C0 SCL, GPIO6 = active-low ALERT
 *   A0 = GND, INA236A address = 0x40, RSHUNT = 20 milliohms
 *
 * Calibration uses ADCRANGE=0 and CURRENT_LSB=50 uA.  This gives
 * SHUNT_CAL=0x1400, a 1.638 A signed current range, and 1.6 mW/power LSB.
 */

#include "ina236.h"

#include <stddef.h>
#include <string.h>

#include "hardware/gpio.h"
#include "hardware/i2c.h"
#include "lime_jig_config.h"
#include "pico/sync.h"
#include "pico/stdlib.h"

#define INA236_I2C i2c0
#define INA236_ADDRESS 0x40u
#define INA236_I2C_BAUD 400000u
#define INA236_TIMEOUT_US 3000u
#define INA236_SAMPLE_PERIOD_US 50000u
#define INA236_RING_CAPACITY 4096u

#define INA236_REG_CONFIG 0x00u
#define INA236_REG_SHUNT 0x01u
#define INA236_REG_BUS 0x02u
#define INA236_REG_POWER 0x03u
#define INA236_REG_CURRENT 0x04u
#define INA236_REG_CALIBRATION 0x05u
#define INA236_REG_MASK_ENABLE 0x06u
#define INA236_REG_MANUFACTURER_ID 0x3eu
#define INA236_REG_DEVICE_ID 0x3fu

/* ADCRANGE=0, AVG=16, 1.1 ms bus/shunt conversions, continuous both. */
#define INA236_CONFIGURATION 0x4527u
#define INA236_CALIBRATION 0x1400u
#define INA236_EXPECTED_MANUFACTURER_ID 0x5449u
#define INA236_EXPECTED_DEVICE_ID 0xa080u

enum ina236_error {
    INA236_ERROR_NONE = 0,
    INA236_ERROR_DISABLED = 1,
    INA236_ERROR_ID_READ = 2,
    INA236_ERROR_ID_MISMATCH = 3,
    INA236_ERROR_CONFIG_WRITE = 4,
    INA236_ERROR_CONFIG_VERIFY = 5,
    INA236_ERROR_SAMPLE_READ = 6,
};

static bool device_present;
static bool device_configured;
static uint8_t last_error = INA236_ERROR_DISABLED;
static ina236_info_t cached_info;
static critical_section_t telemetry_lock;
static ina236_record_t telemetry_ring[INA236_RING_CAPACITY];
static uint16_t telemetry_head;
static uint16_t telemetry_tail;
static uint16_t telemetry_count;
static uint32_t telemetry_dropped;
static uint32_t telemetry_sequence;
static ina236_record_t latest_record;
static bool latest_record_available;
static volatile bool sampler_enabled;
static uint64_t next_sample_us;

enum sampler_phase {
    SAMPLER_IDLE,
    SAMPLER_READ_SHUNT,
    SAMPLER_READ_BUS,
    SAMPLER_READ_POWER,
    SAMPLER_READ_CURRENT,
    SAMPLER_READ_MASK,
};

static enum sampler_phase sampler_phase;
static ina236_record_t working_record;

#if LIME_INA236_ENABLE
static bool read_register(uint8_t reg, uint16_t *value)
{
    uint8_t data[2];
    int written = i2c_write_timeout_us(
        INA236_I2C, INA236_ADDRESS, &reg, 1, true, INA236_TIMEOUT_US);
    if (written != 1) {
        return false;
    }
    int read = i2c_read_timeout_us(
        INA236_I2C, INA236_ADDRESS, data, sizeof(data), false, INA236_TIMEOUT_US);
    if (read != (int)sizeof(data)) {
        return false;
    }
    *value = (uint16_t)(((uint16_t)data[0] << 8u) | data[1]);
    return true;
}

static bool write_register(uint8_t reg, uint16_t value)
{
    uint8_t data[3] = {
        reg,
        (uint8_t)(value >> 8u),
        (uint8_t)(value & 0xffu),
    };
    return i2c_write_timeout_us(
               INA236_I2C, INA236_ADDRESS, data, sizeof(data), false,
               INA236_TIMEOUT_US) == (int)sizeof(data);
}

static bool configure_device(void)
{
    uint16_t manufacturer_id;
    uint16_t device_id;
    uint16_t configuration;
    uint16_t calibration;

    if (!read_register(INA236_REG_MANUFACTURER_ID, &manufacturer_id) ||
        !read_register(INA236_REG_DEVICE_ID, &device_id)) {
        last_error = INA236_ERROR_ID_READ;
        return false;
    }

    device_present = true;
    if (manufacturer_id != INA236_EXPECTED_MANUFACTURER_ID ||
        (device_id & 0xfff0u) != INA236_EXPECTED_DEVICE_ID) {
        last_error = INA236_ERROR_ID_MISMATCH;
        return false;
    }

    if (!write_register(INA236_REG_CONFIG, INA236_CONFIGURATION) ||
        !write_register(INA236_REG_CALIBRATION, INA236_CALIBRATION)) {
        last_error = INA236_ERROR_CONFIG_WRITE;
        return false;
    }
    sleep_ms(40);
    if (!read_register(INA236_REG_CONFIG, &configuration) ||
        !read_register(INA236_REG_CALIBRATION, &calibration) ||
        configuration != INA236_CONFIGURATION ||
        calibration != INA236_CALIBRATION) {
        last_error = INA236_ERROR_CONFIG_VERIFY;
        return false;
    }

    cached_info.present = true;
    cached_info.configured = true;
    cached_info.error = INA236_ERROR_NONE;
    cached_info.manufacturer_id = manufacturer_id;
    cached_info.device_id = device_id;
    cached_info.configuration = configuration;
    cached_info.calibration = calibration;
    cached_info.mask_enable = 0;
    (void)read_register(INA236_REG_MASK_ENABLE, &cached_info.mask_enable);
    device_configured = true;
    last_error = INA236_ERROR_NONE;
    return true;
}
#endif

static uint32_t monotonic_ms(void)
{
    return (uint32_t)(time_us_64() / 1000u);
}

static void write_stream_status_locked(ina236_stream_status_t *status)
{
    if (status == NULL) {
        return;
    }
    status->now_ms = monotonic_ms();
    status->dropped = telemetry_dropped;
    status->latest_sequence = telemetry_sequence;
    status->queued = telemetry_count;
    status->sampling = sampler_enabled;
}

static void clear_stream_locked(void)
{
    telemetry_head = 0;
    telemetry_tail = 0;
    telemetry_count = 0;
    telemetry_dropped = 0;
    latest_record_available = false;
}

static void publish_record(ina236_record_t *record, bool valid)
{
    record->timestamp_ms = monotonic_ms();
    record->flags = valid ? INA236_RECORD_VALID : 0u;
    if (ina236_alert_asserted()) {
        record->flags |= INA236_RECORD_ALERT;
    }
    record->error = valid ? INA236_ERROR_NONE : last_error;

    critical_section_enter_blocking(&telemetry_lock);
    record->sequence = ++telemetry_sequence;
    latest_record = *record;
    latest_record_available = true;
    if (telemetry_count == INA236_RING_CAPACITY) {
        telemetry_tail = (uint16_t)((telemetry_tail + 1u) % INA236_RING_CAPACITY);
        --telemetry_count;
        ++telemetry_dropped;
    }
    telemetry_ring[telemetry_head] = *record;
    telemetry_head = (uint16_t)((telemetry_head + 1u) % INA236_RING_CAPACITY);
    ++telemetry_count;
    cached_info.error = record->error;
    cached_info.mask_enable = record->mask_enable;
    critical_section_exit(&telemetry_lock);
}

static void finish_sample(uint64_t now_us, bool valid)
{
    publish_record(&working_record, valid);
    sampler_phase = SAMPLER_IDLE;
    if (next_sample_us <= now_us) {
        next_sample_us = now_us + INA236_SAMPLE_PERIOD_US;
    }
}

void ina236_init(void)
{
    critical_section_init(&telemetry_lock);
    memset(&cached_info, 0, sizeof(cached_info));
    memset(&latest_record, 0, sizeof(latest_record));
    memset(&working_record, 0, sizeof(working_record));
    device_present = false;
    device_configured = false;
    telemetry_sequence = 0;
    sampler_enabled = false;
    sampler_phase = SAMPLER_IDLE;
    next_sample_us = 0;
    clear_stream_locked();
#if LIME_INA236_ENABLE
    last_error = INA236_ERROR_ID_READ;
    i2c_init(INA236_I2C, INA236_I2C_BAUD);
    gpio_set_function(LIME_V0_I2C_SDA_PIN, GPIO_FUNC_I2C);
    gpio_set_function(LIME_V0_I2C_SCL_PIN, GPIO_FUNC_I2C);
    gpio_pull_up(LIME_V0_I2C_SDA_PIN);
    gpio_pull_up(LIME_V0_I2C_SCL_PIN);
    gpio_init(LIME_V0_INA236_ALERT_PIN);
    gpio_set_dir(LIME_V0_INA236_ALERT_PIN, GPIO_IN);
    gpio_pull_up(LIME_V0_INA236_ALERT_PIN);
    sleep_ms(2);
    (void)configure_device();
    cached_info.present = device_present;
    cached_info.configured = device_configured;
    cached_info.error = last_error;
#else
    last_error = INA236_ERROR_DISABLED;
    cached_info.error = last_error;
#endif
}

void ina236_task(bool sampling_enabled)
{
#if LIME_INA236_ENABLE
    const uint64_t now_us = time_us_64();

    if (!sampling_enabled || !device_configured) {
        sampler_enabled = false;
        sampler_phase = SAMPLER_IDLE;
        next_sample_us = 0;
        return;
    }

    if (!sampler_enabled) {
        critical_section_enter_blocking(&telemetry_lock);
        clear_stream_locked();
        critical_section_exit(&telemetry_lock);
        sampler_enabled = true;
        sampler_phase = SAMPLER_IDLE;
        next_sample_us = now_us + INA236_SAMPLE_PERIOD_US;
        return;
    }

    switch (sampler_phase) {
    case SAMPLER_IDLE:
        if ((int64_t)(now_us - next_sample_us) < 0) {
            return;
        }
        memset(&working_record, 0, sizeof(working_record));
        working_record.mask_enable = cached_info.mask_enable;
        next_sample_us += INA236_SAMPLE_PERIOD_US;
        sampler_phase = SAMPLER_READ_SHUNT;
        return;

    case SAMPLER_READ_SHUNT: {
        uint16_t value;
        if (!read_register(INA236_REG_SHUNT, &value)) {
            last_error = INA236_ERROR_SAMPLE_READ;
            finish_sample(now_us, false);
            return;
        }
        working_record.shunt_raw = (int16_t)value;
        sampler_phase = SAMPLER_READ_BUS;
        return;
    }

    case SAMPLER_READ_BUS:
        if (!read_register(INA236_REG_BUS, &working_record.bus_raw)) {
            last_error = INA236_ERROR_SAMPLE_READ;
            finish_sample(now_us, false);
            return;
        }
        sampler_phase = SAMPLER_READ_POWER;
        return;

    case SAMPLER_READ_POWER:
        if (!read_register(INA236_REG_POWER, &working_record.power_raw)) {
            last_error = INA236_ERROR_SAMPLE_READ;
            finish_sample(now_us, false);
            return;
        }
        sampler_phase = SAMPLER_READ_CURRENT;
        return;

    case SAMPLER_READ_CURRENT: {
        uint16_t value;
        if (!read_register(INA236_REG_CURRENT, &value)) {
            last_error = INA236_ERROR_SAMPLE_READ;
            finish_sample(now_us, false);
            return;
        }
        working_record.current_raw = (int16_t)value;
        sampler_phase = SAMPLER_READ_MASK;
        return;
    }

    case SAMPLER_READ_MASK:
        if (!read_register(INA236_REG_MASK_ENABLE, &working_record.mask_enable)) {
            last_error = INA236_ERROR_SAMPLE_READ;
            finish_sample(now_us, false);
            return;
        }
        last_error = INA236_ERROR_NONE;
        finish_sample(now_us, true);
        return;
    }
#else
    (void)sampling_enabled;
#endif
}

bool ina236_available(void)
{
    critical_section_enter_blocking(&telemetry_lock);
    bool available = device_present && device_configured;
    critical_section_exit(&telemetry_lock);
    return available;
}

bool ina236_alert_asserted(void)
{
#if LIME_INA236_ENABLE
    return device_present && !gpio_get(LIME_V0_INA236_ALERT_PIN);
#else
    return false;
#endif
}

bool ina236_read_info(ina236_info_t *info)
{
    if (info == NULL) {
        return false;
    }
    critical_section_enter_blocking(&telemetry_lock);
    *info = cached_info;
    bool available = device_present && device_configured;
    critical_section_exit(&telemetry_lock);
    return available;
}

bool ina236_read_sample(ina236_sample_t *sample)
{
    if (sample == NULL) {
        return false;
    }
    ina236_record_t record;
    if (!ina236_read_latest(&record, NULL)) {
        memset(sample, 0, sizeof(*sample));
        return false;
    }
    critical_section_enter_blocking(&telemetry_lock);
    sample->shunt_raw = record.shunt_raw;
    sample->bus_raw = record.bus_raw;
    sample->power_raw = record.power_raw;
    sample->current_raw = record.current_raw;
    sample->mask_enable = record.mask_enable;
    sample->configuration = cached_info.configuration;
    sample->calibration = cached_info.calibration;
    critical_section_exit(&telemetry_lock);
    return (record.flags & INA236_RECORD_VALID) != 0u;
}

bool ina236_read_latest(ina236_record_t *record, ina236_stream_status_t *status)
{
    if (record == NULL) {
        return false;
    }
    critical_section_enter_blocking(&telemetry_lock);
    bool available = latest_record_available;
    if (available) {
        *record = latest_record;
    } else {
        memset(record, 0, sizeof(*record));
        record->error = last_error;
    }
    write_stream_status_locked(status);
    critical_section_exit(&telemetry_lock);
    return available && (record->flags & INA236_RECORD_VALID) != 0u;
}

size_t ina236_drain(ina236_record_t *records, size_t maximum,
                    ina236_stream_status_t *status)
{
    if (records == NULL && maximum != 0u) {
        return 0;
    }
    critical_section_enter_blocking(&telemetry_lock);
    size_t count = maximum < telemetry_count ? maximum : telemetry_count;
    for (size_t index = 0; index < count; ++index) {
        records[index] = telemetry_ring[telemetry_tail];
        telemetry_tail = (uint16_t)((telemetry_tail + 1u) % INA236_RING_CAPACITY);
        --telemetry_count;
    }
    write_stream_status_locked(status);
    critical_section_exit(&telemetry_lock);
    return count;
}
