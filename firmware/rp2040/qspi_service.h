#ifndef LIME_QSPI_SERVICE_H
#define LIME_QSPI_SERVICE_H

#include <stdint.h>

#include "pio_jtag.h"

enum LimeQspiServiceSubcommand {
    LIME_QSPI_SUB_INFO = 0x00,
    LIME_QSPI_SUB_STATUS = 0x01,
    LIME_QSPI_SUB_DETECT = 0x02,
    LIME_QSPI_SUB_ERASE = 0x03,
    LIME_QSPI_SUB_PROGRAM_BEGIN = 0x04,
    LIME_QSPI_SUB_PROGRAM_CHUNK = 0x05,
    LIME_QSPI_SUB_PROGRAM_END = 0x06,
    LIME_QSPI_SUB_VTREF_DIAG = 0x07,
};

void qspi_service_init(void);
void qspi_service_task(pio_jtag_inst_t *jtag);
void qspi_service_force_safe(pio_jtag_inst_t *jtag);

uint32_t qspi_service_handle(
    pio_jtag_inst_t *jtag,
    const uint8_t *commands,
    uint32_t count,
    uint8_t *buffer,
    uint32_t max_len,
    uint32_t *consumed_extra);

#endif
