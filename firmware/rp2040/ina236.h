/*
 * INA236 current/power monitor used by the LimeJig V0 DUT 5 V path.
 */

#ifndef LIMEJIG_INA236_H
#define LIMEJIG_INA236_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    bool present;
    bool configured;
    uint8_t error;
    uint16_t manufacturer_id;
    uint16_t device_id;
    uint16_t configuration;
    uint16_t calibration;
    uint16_t mask_enable;
} ina236_info_t;

typedef struct {
    int16_t shunt_raw;
    uint16_t bus_raw;
    uint16_t power_raw;
    int16_t current_raw;
    uint16_t mask_enable;
    uint16_t configuration;
    uint16_t calibration;
} ina236_sample_t;

enum ina236_record_flag {
    INA236_RECORD_VALID = 1u << 0,
    INA236_RECORD_ALERT = 1u << 1,
};

/*
 * Compact cross-core telemetry record. Configuration and calibration are
 * device-wide constants kept in ina236_info_t rather than duplicated in every
 * ring entry.
 */
typedef struct {
    uint32_t sequence;
    uint32_t timestamp_ms;
    int16_t shunt_raw;
    int16_t current_raw;
    uint16_t bus_raw;
    uint16_t power_raw;
    uint16_t mask_enable;
    uint8_t flags;
    uint8_t error;
} ina236_record_t;

typedef struct {
    uint32_t now_ms;
    uint32_t dropped;
    uint32_t latest_sequence;
    uint16_t queued;
    bool sampling;
} ina236_stream_status_t;

void ina236_init(void);
void ina236_task(bool sampling_enabled);
bool ina236_available(void);
bool ina236_alert_asserted(void);
bool ina236_read_info(ina236_info_t *info);
bool ina236_read_sample(ina236_sample_t *sample);
bool ina236_read_latest(ina236_record_t *record, ina236_stream_status_t *status);
size_t ina236_drain(ina236_record_t *records, size_t maximum,
                    ina236_stream_status_t *status);

#endif
