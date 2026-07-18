/*
 * Private Lime jig analog-probe extension for the DirtyJTAG vendor endpoint.
 */

#ifndef ANALOG_PROBE_H
#define ANALOG_PROBE_H

#include <stdbool.h>
#include <stdint.h>

#define LIME_ANALOG_RESPONSE_MAX 64u

enum lime_analog_status {
    LIME_ANALOG_STATUS_OK = 0x00,
    LIME_ANALOG_STATUS_UNCONFIGURED = 0x01,
};

enum lime_analog_capability {
    LIME_ANALOG_CAP_PREPOWER_SIGNATURE = 1u << 0,
    LIME_ANALOG_CAP_POWERED_RAIL_SCAN = 1u << 1,
    LIME_ANALOG_CAP_MCP3561_ADC = 1u << 2,
    LIME_ANALOG_CAP_ADC_MODE_ISOLATION = 1u << 3,
    LIME_ANALOG_CAP_CURRENT_SOURCE_HW_OFF = 1u << 4,
    LIME_ANALOG_CAP_DUT_POWER_CYCLE = 1u << 5,
    LIME_ANALOG_CAP_INA236_TELEMETRY = 1u << 6,
    LIME_ANALOG_CAP_GUARDED_RESET = 1u << 7,
};

enum lime_board_subcommand {
    LIME_BOARD_SUB_POWER_STATUS = 0x00,
    LIME_BOARD_SUB_POWER_OFF = 0x01,
    LIME_BOARD_SUB_POWER_ON = 0x02,
    LIME_BOARD_SUB_INA_INFO = 0x10,
    LIME_BOARD_SUB_INA_SAMPLE = 0x11,
    LIME_BOARD_SUB_INA_DRAIN = 0x12,
};

void analog_probe_init(void);
void analog_probe_task(void);
bool analog_probe_qspi_power_ready(void);
uint32_t analog_probe_write_info(uint8_t *buffer, uint32_t max_len);
uint32_t analog_probe_safe_state(uint8_t *buffer, uint32_t max_len);
uint32_t analog_probe_write_status(uint8_t *buffer, uint32_t max_len);
uint32_t analog_probe_board_control(uint8_t *buffer, uint32_t max_len,
                                    const uint8_t *payload, uint32_t payload_len);

#endif
