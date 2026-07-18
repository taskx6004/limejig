/*
 * Private Lime jig analog-probe extension for the DirtyJTAG vendor endpoint.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <hardware/gpio.h>
#include <pico/stdlib.h>

#include "analog_probe.h"
#include "ina236.h"
#include "lime_jig_config.h"

#define ANALOG_MAGIC0 'L'
#define ANALOG_MAGIC1 'A'
#define ANALOG_PROTO_VERSION 0u
#define ANALOG_LDO_CHANNELS 4u
#define ANALOG_RAIL_CHANNELS 8u
#define DUT_POWER_TOKEN_LEN 4u
#define DUT_POWER_MIN_MS 100u
#define DUT_POWER_MAX_OFF_MS 5000u
#define DUT_POWER_MAX_SETTLE_MS 15000u
#define DUT_POWER_ON_SETTLE_MS 20u
#define BOARD_PACKET_VERSION 2u
#define INA_DRAIN_HEADER_SIZE 16u
#define INA_DRAIN_RECORD_SIZE 16u
/* Keep responses below the 64-byte bulk max packet; no protocol ZLP exists. */
#define INA_DRAIN_MAX_RECORDS 2u

#define POWER_FLAG_AVAILABLE (1u << 0)
#define POWER_FLAG_ENABLED (1u << 1)
#define POWER_FLAG_FAULT (1u << 2)
#define POWER_FLAG_INA_PRESENT (1u << 3)
#define POWER_FLAG_INA_CONFIGURED (1u << 4)
#define POWER_FLAG_ALERT (1u << 5)
#define POWER_FLAG_TELEMETRY_ERROR (1u << 6)
#define POWER_FLAG_CM5_USB_FAULT (1u << 7)

static bool analog_initialized;
static volatile bool dut_power_enabled;
static volatile bool dut_power_fault_latched;

static bool pin_is_valid(uint32_t pin)
{
    return pin != LIME_GPIO_UNUSED;
}

static void put_output_level(uint32_t pin, bool level)
{
#if LIME_ANALOG_ENABLE
    if (pin_is_valid(pin)) {
        gpio_init(pin);
        gpio_put(pin, level);
        gpio_set_dir(pin, GPIO_OUT);
    }
#else
    (void)pin;
    (void)level;
#endif
}

static bool dut_power_control_available(void)
{
#if LIME_DUT_POWER_CONTROL_ENABLE
    return pin_is_valid(LIME_V0_DUT_5V_EN_PIN);
#else
    return false;
#endif
}

static void put_dut_power(bool enable)
{
#if LIME_DUT_POWER_CONTROL_ENABLE
    if (pin_is_valid(LIME_V0_DUT_5V_EN_PIN)) {
        bool level = enable ? (bool)LIME_V0_DUT_5V_ENABLE_LEVEL
                            : !((bool)LIME_V0_DUT_5V_ENABLE_LEVEL);
        gpio_init(LIME_V0_DUT_5V_EN_PIN);
        gpio_put(LIME_V0_DUT_5V_EN_PIN, level);
        gpio_set_dir(LIME_V0_DUT_5V_EN_PIN, GPIO_OUT);
        dut_power_enabled = enable;
    }
#else
    (void)enable;
#endif
}

static int dut_power_fault_raw(void)
{
#if LIME_DUT_POWER_CONTROL_ENABLE
    if (pin_is_valid(LIME_V0_DUT_5V_FAULT_PIN)) {
        return gpio_get(LIME_V0_DUT_5V_FAULT_PIN) ? 1 : 0;
    }
#endif
    return -1;
}

static bool dut_power_fault_asserted(void)
{
    int raw = dut_power_fault_raw();
    return raw == 0;
}

static bool dut_power_fault_active(void)
{
    return dut_power_fault_latched || dut_power_fault_asserted();
}

static int usb_periph_fault_raw(void)
{
#if LIME_DUT_POWER_CONTROL_ENABLE
    if (pin_is_valid(LIME_V0_USB_PERIPH_FAULT_PIN)) {
        return gpio_get(LIME_V0_USB_PERIPH_FAULT_PIN) ? 1 : 0;
    }
#endif
    return -1;
}

static void init_board_fault_inputs(void)
{
#if LIME_DUT_POWER_CONTROL_ENABLE
    const uint32_t pins[] = {
        LIME_V0_DUT_5V_FAULT_PIN,
        LIME_V0_USB_PERIPH_FAULT_PIN,
    };
    for (size_t index = 0; index < sizeof(pins) / sizeof(pins[0]); ++index) {
        if (!pin_is_valid(pins[index])) {
            continue;
        }
        gpio_init(pins[index]);
        gpio_set_dir(pins[index], GPIO_IN);
        gpio_pull_up(pins[index]);
    }
    sleep_ms(2);
#endif
}

static void force_safe_gpio_state(void)
{
    put_output_level(LIME_ANALOG_SOURCE_EN_PIN,
                     !((bool)LIME_ANALOG_SOURCE_ENABLE_LEVEL));
    put_output_level(LIME_ANALOG_LDO_MUX_EN_PIN,
                     (bool)LIME_ANALOG_LDO_MUX_DISABLE_LEVEL);
    put_output_level(LIME_ANALOG_RAIL_MUX_EN_PIN,
                     (bool)LIME_ANALOG_RAIL_MUX_DISABLE_LEVEL);
    put_output_level(LIME_ANALOG_ADC_MODE_EN_PIN,
                     (bool)LIME_ANALOG_ADC_MODE_DISABLE_LEVEL);

    put_output_level(LIME_ANALOG_LDO_MUX_A0_PIN, false);
    put_output_level(LIME_ANALOG_LDO_MUX_A1_PIN, false);
    put_output_level(LIME_ANALOG_RAIL_MUX_A0_PIN, false);
    put_output_level(LIME_ANALOG_RAIL_MUX_A1_PIN, false);
    put_output_level(LIME_ANALOG_RAIL_MUX_A2_PIN, false);
    put_output_level(LIME_ANALOG_ADC_MODE_SEL_PIN,
                     (bool)LIME_ANALOG_ADC_MODE_DIODE_LEVEL);
    put_output_level(LIME_ANALOG_ADC_CS_PIN, true);
}

static uint16_t capability_bits(void)
{
    uint16_t caps = LIME_ANALOG_CAP_PREPOWER_SIGNATURE |
                    LIME_ANALOG_CAP_POWERED_RAIL_SCAN |
                    LIME_ANALOG_CAP_MCP3561_ADC |
                    LIME_ANALOG_CAP_ADC_MODE_ISOLATION |
                    LIME_ANALOG_CAP_CURRENT_SOURCE_HW_OFF;

#if !LIME_ANALOG_ENABLE
    caps = 0;
#endif
    if (dut_power_control_available()) {
        caps |= LIME_ANALOG_CAP_DUT_POWER_CYCLE;
    }
#if LIME_INA236_ENABLE
    caps |= LIME_ANALOG_CAP_INA236_TELEMETRY;
#endif
    caps |= LIME_ANALOG_CAP_GUARDED_RESET;
    return caps;
}

static uint8_t status_code(void)
{
#if LIME_ANALOG_ENABLE
    return LIME_ANALOG_STATUS_OK;
#else
    return LIME_ANALOG_STATUS_UNCONFIGURED;
#endif
}

static uint32_t write_ascii(uint8_t *buffer, uint32_t max_len, const char *text)
{
    uint32_t len = (uint32_t)strlen(text);
    if (max_len < len) {
        return 0;
    }
    memcpy(buffer, text, len);
    return len;
}

static uint16_t read_be16(const uint8_t *data)
{
    return (uint16_t)(((uint16_t)data[0] << 8) | (uint16_t)data[1]);
}

static void write_be16(uint8_t *data, uint16_t value)
{
    data[0] = (uint8_t)(value >> 8u);
    data[1] = (uint8_t)(value & 0xffu);
}

static void write_be32(uint8_t *data, uint32_t value)
{
    data[0] = (uint8_t)(value >> 24u);
    data[1] = (uint8_t)(value >> 16u);
    data[2] = (uint8_t)(value >> 8u);
    data[3] = (uint8_t)(value & 0xffu);
}

static uint8_t power_flags(bool telemetry_error)
{
    ina236_info_t info;
    bool ina_ok = ina236_read_info(&info);
    uint8_t flags = 0;
    if (dut_power_control_available()) {
        flags |= POWER_FLAG_AVAILABLE;
    }
    if (dut_power_enabled) {
        flags |= POWER_FLAG_ENABLED;
    }
    if (dut_power_fault_active()) {
        flags |= POWER_FLAG_FAULT;
    }
    if (info.present) {
        flags |= POWER_FLAG_INA_PRESENT;
    }
    if (ina_ok && info.configured) {
        flags |= POWER_FLAG_INA_CONFIGURED;
    }
    if (ina236_alert_asserted()) {
        flags |= POWER_FLAG_ALERT;
    }
    if (telemetry_error) {
        flags |= POWER_FLAG_TELEMETRY_ERROR;
    }
    if (usb_periph_fault_raw() == 0) {
        flags |= POWER_FLAG_CM5_USB_FAULT;
    }
    return flags;
}

static uint32_t write_power_packet(uint8_t *buffer, uint32_t max_len,
                                   bool telemetry_error)
{
    if (max_len < 8u) {
        return 0;
    }
    int fault_raw = dut_power_fault_raw();
    buffer[0] = 'L';
    buffer[1] = 'P';
    buffer[2] = BOARD_PACKET_VERSION;
    buffer[3] = power_flags(telemetry_error);
    buffer[4] = dut_power_enabled ? 1u : 0u;
    buffer[5] = fault_raw < 0 ? 0xffu : (uint8_t)fault_raw;
    buffer[6] = ina236_alert_asserted() ? 0u : 1u;
    int usb_fault_raw = usb_periph_fault_raw();
    buffer[7] = usb_fault_raw < 0 ? 0xffu : (uint8_t)usb_fault_raw;
    return 8u;
}

static uint32_t write_ina_info_packet(uint8_t *buffer, uint32_t max_len)
{
    if (max_len < 16u) {
        return 0;
    }
    ina236_info_t info;
    bool ok = ina236_read_info(&info);
    buffer[0] = 'L';
    buffer[1] = 'I';
    buffer[2] = BOARD_PACKET_VERSION;
    buffer[3] = power_flags(!ok);
    buffer[4] = 0x40u;
    buffer[5] = info.error;
    write_be16(buffer + 6u, info.manufacturer_id);
    write_be16(buffer + 8u, info.device_id);
    write_be16(buffer + 10u, info.configuration);
    write_be16(buffer + 12u, info.calibration);
    write_be16(buffer + 14u, info.mask_enable);
    return 16u;
}

static uint32_t write_ina_sample_packet(uint8_t *buffer, uint32_t max_len)
{
    if (max_len < 38u) {
        return 0;
    }
    ina236_record_t record;
    ina236_stream_status_t stream;
    ina236_info_t info;
    bool ok = ina236_read_latest(&record, &stream);
    (void)ina236_read_info(&info);
    buffer[0] = 'L';
    buffer[1] = 'M';
    buffer[2] = BOARD_PACKET_VERSION;
    buffer[3] = power_flags(!ok);
    write_be16(buffer + 4u, (uint16_t)record.shunt_raw);
    write_be16(buffer + 6u, record.bus_raw);
    write_be16(buffer + 8u, record.power_raw);
    write_be16(buffer + 10u, (uint16_t)record.current_raw);
    write_be16(buffer + 12u, record.mask_enable);
    write_be16(buffer + 14u, info.configuration);
    write_be16(buffer + 16u, info.calibration);
    write_be32(buffer + 18u, record.sequence);
    write_be32(buffer + 22u, record.timestamp_ms);
    write_be32(buffer + 26u, stream.now_ms);
    write_be32(buffer + 30u, stream.dropped);
    write_be16(buffer + 34u, stream.queued);
    buffer[36] = record.error;
    buffer[37] = stream.sampling ? 1u : 0u;
    return 38u;
}

static uint32_t write_ina_drain_packet(uint8_t *buffer, uint32_t max_len,
                                       uint8_t requested_records)
{
    if (max_len < INA_DRAIN_HEADER_SIZE) {
        return 0;
    }
    size_t maximum = requested_records;
    if (maximum == 0u || maximum > INA_DRAIN_MAX_RECORDS) {
        maximum = INA_DRAIN_MAX_RECORDS;
    }
    if (INA_DRAIN_HEADER_SIZE + maximum * INA_DRAIN_RECORD_SIZE > max_len) {
        maximum = (max_len - INA_DRAIN_HEADER_SIZE) / INA_DRAIN_RECORD_SIZE;
    }

    ina236_record_t records[INA_DRAIN_MAX_RECORDS];
    ina236_stream_status_t stream;
    size_t count = ina236_drain(records, maximum, &stream);
    bool telemetry_error = false;
    for (size_t index = 0; index < count; ++index) {
        if ((records[index].flags & INA236_RECORD_VALID) == 0u) {
            telemetry_error = true;
        }
    }

    buffer[0] = 'L';
    buffer[1] = 'D';
    buffer[2] = BOARD_PACKET_VERSION;
    buffer[3] = power_flags(telemetry_error);
    buffer[4] = (uint8_t)count;
    buffer[5] = INA_DRAIN_RECORD_SIZE;
    write_be16(buffer + 6u, stream.queued);
    write_be32(buffer + 8u, stream.dropped);
    write_be32(buffer + 12u, stream.now_ms);

    uint8_t *output = buffer + INA_DRAIN_HEADER_SIZE;
    for (size_t index = 0; index < count; ++index) {
        const ina236_record_t *record = &records[index];
        write_be32(output, record->sequence);
        write_be32(output + 4u, record->timestamp_ms);
        write_be16(output + 8u, (uint16_t)record->current_raw);
        write_be16(output + 10u, record->bus_raw);
        write_be16(output + 12u, record->power_raw);
        output[14] = record->flags;
        output[15] = record->error;
        output += INA_DRAIN_RECORD_SIZE;
    }
    return INA_DRAIN_HEADER_SIZE + (uint32_t)count * INA_DRAIN_RECORD_SIZE;
}

static uint32_t write_status_packet(uint8_t *buffer, uint32_t max_len)
{
    if (max_len < 12u) {
        return 0;
    }

    uint16_t caps = capability_bits();
    buffer[0] = ANALOG_MAGIC0;
    buffer[1] = ANALOG_MAGIC1;
    buffer[2] = ANALOG_PROTO_VERSION;
    buffer[3] = (uint8_t)LIME_ANALOG_FW_MAJOR;
    buffer[4] = (uint8_t)LIME_ANALOG_FW_MINOR;
    buffer[5] = status_code();
    buffer[6] = (uint8_t)(caps & 0xffu);
    buffer[7] = (uint8_t)(caps >> 8);
    buffer[8] = ANALOG_LDO_CHANNELS;
    buffer[9] = ANALOG_RAIL_CHANNELS;
    buffer[10] = analog_initialized ? 1u : 0u;
    buffer[11] = 0u;
    return 12u;
}

void analog_probe_init(void)
{
    dut_power_enabled = false;
    dut_power_fault_latched = false;
    put_dut_power(false);
    init_board_fault_inputs();
    force_safe_gpio_state();
    ina236_init();
    analog_initialized = true;
}

void analog_probe_task(void)
{
#if LIME_DUT_POWER_CONTROL_ENABLE
    /*
     * U9 /FAULT is active-low. Poll it from the USB/main core so an overload
     * that occurs after the arm-time check cannot leave the DUT energized
     * until the host happens to request another status sample. Keep the event
     * latched after U9 recovers; only a new guarded arm clears it.
     */
    if (dut_power_enabled && dut_power_fault_asserted()) {
        dut_power_fault_latched = true;
        put_dut_power(false);
    }
#endif
    ina236_task(dut_power_enabled);
}

bool analog_probe_qspi_power_ready(void)
{
#if LIME_DUT_POWER_CONTROL_ENABLE && LIME_INA236_ENABLE
    ina236_record_t record;
    ina236_stream_status_t stream;
    ina236_info_t info;
    bool info_ok = ina236_read_info(&info);
    bool sample_ok = ina236_read_latest(&record, &stream);
    uint32_t age_ms = stream.now_ms - record.timestamp_ms;

    /* INA236 bus LSB is 1.6 mV; require a fresh powered-bus sample. */
    return dut_power_enabled && !dut_power_fault_active() &&
           usb_periph_fault_raw() != 0 && info_ok && info.present &&
           info.configured && sample_ok && stream.sampling && age_ms <= 500u &&
           record.bus_raw >= 2813u;
#else
    return false;
#endif
}

uint32_t analog_probe_write_info(uint8_t *buffer, uint32_t max_len)
{
#if LIME_ANALOG_ENABLE
    return write_ascii(buffer, max_len, "LIMEA1\n");
#else
    return write_ascii(buffer, max_len, "LIMEA0\n");
#endif
}

uint32_t analog_probe_safe_state(uint8_t *buffer, uint32_t max_len)
{
    force_safe_gpio_state();
    return write_status_packet(buffer, max_len);
}

uint32_t analog_probe_write_status(uint8_t *buffer, uint32_t max_len)
{
    return write_status_packet(buffer, max_len);
}

static uint32_t legacy_dut_power_cycle(uint8_t *buffer, uint32_t max_len,
                                       const uint8_t *payload, uint32_t payload_len)
{
    if (!dut_power_control_available()) {
        return write_ascii(buffer, max_len, "LDP unsupported\n");
    }
    if (payload_len < 9u || memcmp(payload + 1u, "LPC1", DUT_POWER_TOKEN_LEN) != 0) {
        return write_ascii(buffer, max_len, "LDP guard token missing\n");
    }

    uint32_t off_ms = read_be16(payload + 5u);
    uint32_t settle_ms = read_be16(payload + 7u);
    if (off_ms < DUT_POWER_MIN_MS || off_ms > DUT_POWER_MAX_OFF_MS ||
        settle_ms < DUT_POWER_MIN_MS || settle_ms > DUT_POWER_MAX_SETTLE_MS) {
        return write_ascii(buffer, max_len, "LDP invalid timing\n");
    }

    put_dut_power(false);
    sleep_ms(off_ms);
    dut_power_fault_latched = false;
    put_dut_power(true);
    sleep_ms(settle_ms);

    bool fault = dut_power_fault_active() || !dut_power_enabled;
    if (fault) {
        put_dut_power(false);
        return write_ascii(buffer, max_len, "LDP cycle fault; power off\n");
    }
    char text[64];
    int len = snprintf(text, sizeof(text),
                       "LDP cycle done off_ms=%lu settle_ms=%lu fault=%d\n",
                       (unsigned long)off_ms, (unsigned long)settle_ms,
                       fault ? 1 : 0);
    if (len <= 0 || (uint32_t)len >= sizeof(text)) {
        return write_ascii(buffer, max_len, "LDP cycle done\n");
    }
    return write_ascii(buffer, max_len, text);
}

uint32_t analog_probe_board_control(uint8_t *buffer, uint32_t max_len,
                                    const uint8_t *payload, uint32_t payload_len)
{
    /* Preserve the deployed LPC1 power-cycle payload. */
    if (payload_len >= 5u && memcmp(payload + 1u, "LPC1", DUT_POWER_TOKEN_LEN) == 0) {
        return legacy_dut_power_cycle(buffer, max_len, payload, payload_len);
    }
    if (payload_len < 2u) {
        return write_ascii(buffer, max_len, "LB short\n");
    }

    switch (payload[1]) {
    case LIME_BOARD_SUB_POWER_STATUS:
        return write_power_packet(buffer, max_len, false);
    case LIME_BOARD_SUB_POWER_OFF:
        put_dut_power(false);
        sleep_ms(DUT_POWER_ON_SETTLE_MS);
        return write_power_packet(buffer, max_len, false);
    case LIME_BOARD_SUB_POWER_ON:
        if (payload_len < 6u || memcmp(payload + 2u, "LPA1", DUT_POWER_TOKEN_LEN) != 0) {
            return write_ascii(buffer, max_len, "LDP arm token missing\n");
        }
        if (!dut_power_control_available()) {
            return write_power_packet(buffer, max_len, false);
        }
        dut_power_fault_latched = false;
        put_dut_power(true);
        sleep_ms(DUT_POWER_ON_SETTLE_MS);
        if (dut_power_fault_active() || !dut_power_enabled) {
            dut_power_fault_latched = true;
            put_dut_power(false);
            return write_power_packet(buffer, max_len, false);
        }
        return write_power_packet(buffer, max_len, false);
    case LIME_BOARD_SUB_INA_INFO:
        return write_ina_info_packet(buffer, max_len);
    case LIME_BOARD_SUB_INA_SAMPLE:
        return write_ina_sample_packet(buffer, max_len);
    case LIME_BOARD_SUB_INA_DRAIN:
        return write_ina_drain_packet(buffer, max_len,
                                      payload_len >= 3u ? payload[2] : 0u);
    default:
        return write_ascii(buffer, max_len, "LB bad-subcmd\n");
    }
}
