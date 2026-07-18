#include "qspi_service.h"

#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "hardware/adc.h"
#include "hardware/gpio.h"
#include "analog_probe.h"
#include "lime_jig_config.h"
#include "pico/stdlib.h"

#define LIME_QSPI_FLAG_JTAG_READY       0x01u
#define LIME_QSPI_FLAG_TRANSLATOR_OFF   0x02u
#define LIME_QSPI_FLAG_IDCODE_OK        0x04u
#define LIME_QSPI_FLAG_BRIDGE_TRIED     0x08u
#define LIME_QSPI_FLAG_JEDEC_OK         0x10u
#define LIME_QSPI_FLAG_STATUS_OK        0x20u
#define LIME_QSPI_FLAG_ERASE_GUARDED    0x40u
#define LIME_QSPI_FLAG_CFG_READY        0x80u

#define LIME_QSPI_EXPECTED_ECP5_IDCODE  0x41112043u
#define LIME_QSPI_EXPECTED_W25Q128      0xEF4018u
#define LIME_QSPI_SPI_XFER_MAX          64u
#define LIME_QSPI_PROGRAM_MAX_DATA      53u
#define LIME_QSPI_FLASH_PAGE_SIZE       256u
#define LIME_QSPI_VTREF_MIN_MV          2800u
#define LIME_QSPI_VTREF_MAX_MV          3600u
#define LIME_QSPI_ADC_REFERENCE_MV      3300u
#define LIME_QSPI_ADC_FULL_SCALE        4095u
#define LIME_QSPI_VTREF_DIV_TOP_KOHM    68u
#define LIME_QSPI_VTREF_DIV_BOTTOM_KOHM 100u
#define LIME_QSPI_VTREF_SAMPLE_COUNT    16u
#define LIME_QSPI_PROGRAM_TIMEOUT_MS     2000u
#define LIME_QSPI_FLASH_CAPACITY         0x01000000u

#define ECP5_PRELOAD_SAMPLE             0x1Cu
#define ECP5_ISC_ENABLE                 0xC6u
#define ECP5_ISC_DISABLE                0x26u
#define ECP5_ISC_ERASE                  0x0Eu
#define ECP5_READ_BUSY_FLAG             0xF0u
#define ECP5_READ_STATUS_REGISTER       0x3Cu
#define ECP5_BYPASS                     0xFFu
#define ECP5_ERASE_SRAM                 0x01u
#define ECP5_STATUS_ISC_EN              (1u << 9)
#define ECP5_STATUS_FAIL                (1u << 13)

static bool qspi_jtag_ready = false;
static bool qspi_translator_enabled = false;
static uint32_t qspi_last_idcode = 0;
static uint32_t qspi_last_jedec = 0;
static uint8_t qspi_last_status = 0;
static uint8_t qspi_last_flags = LIME_QSPI_FLAG_TRANSLATOR_OFF;
static uint8_t qspi_last_verify = 0;
static volatile bool qspi_program_active = false;
static volatile bool qspi_program_timed_out = false;
static volatile uint32_t qspi_program_deadline_ms = 0;
static uint32_t qspi_program_expected_size = 0;
static uint32_t qspi_program_next_address = 0;
static uint16_t qspi_last_vtref_mv = 0;
static uint16_t qspi_last_vtref_raw = 0;

static uint32_t write_text(uint8_t *buffer, uint32_t max_len, const char *text)
{
    uint32_t len = (uint32_t)strlen(text);
    if (len > max_len) {
        len = max_len;
    }
    if (len > 0) {
        memcpy(buffer, text, len);
    }
    return len;
}

static uint32_t write_formatted(
    uint8_t *buffer,
    uint32_t max_len,
    const char *format,
    ...)
{
    char text[64];
    va_list args;
    va_start(args, format);
    int written = vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (written < 0) {
        return 0;
    }
    return write_text(buffer, max_len, text);
}

#if LIME_JIG_QSPI_SERVICE_BUILD
static void qspi_set_translator(bool enable);

static uint32_t qspi_now_ms(void)
{
    return (uint32_t)(time_us_64() / 1000u);
}

static void qspi_refresh_program_deadline(void)
{
    qspi_program_deadline_ms = qspi_now_ms() + LIME_QSPI_PROGRAM_TIMEOUT_MS;
}

static uint16_t qspi_sample_vtref_raw(void)
{
    uint32_t sum = 0;

    adc_select_input(LIME_V0_VTREF_ADC_CHANNEL);
    (void)adc_read();
    for (uint32_t sample = 0; sample < LIME_QSPI_VTREF_SAMPLE_COUNT; ++sample) {
        sum += adc_read();
        sleep_us(10);
    }

    uint32_t average =
        (sum + (LIME_QSPI_VTREF_SAMPLE_COUNT / 2u)) / LIME_QSPI_VTREF_SAMPLE_COUNT;
    return (uint16_t)average;
}

static uint16_t qspi_vtref_raw_to_mv(uint16_t raw)
{
    uint32_t numerator =
        raw * LIME_QSPI_ADC_REFERENCE_MV *
        (LIME_QSPI_VTREF_DIV_TOP_KOHM + LIME_QSPI_VTREF_DIV_BOTTOM_KOHM);
    uint32_t denominator = LIME_QSPI_ADC_FULL_SCALE * LIME_QSPI_VTREF_DIV_BOTTOM_KOHM;
    return (uint16_t)((numerator + (denominator / 2u)) / denominator);
}

static uint16_t qspi_sample_vtref_mv(void)
{
    qspi_last_vtref_raw = qspi_sample_vtref_raw();
    return qspi_vtref_raw_to_mv(qspi_last_vtref_raw);
}

static uint32_t qspi_vtref_diagnostic(uint8_t *buffer, uint32_t max_len)
{
    /*
     * Keep U11 disabled throughout.  The weak RP2040 pad pulls exercise only
     * the passive R24/R15 divider and make an open sense path distinguishable
     * from a low target rail without ever driving JTAG.
     */
    qspi_set_translator(false);
    gpio_set_pulls(LIME_V0_VTREF_ADC_PIN, false, false);
    sleep_us(200);
    const uint16_t normal_raw = qspi_sample_vtref_raw();

    gpio_set_pulls(LIME_V0_VTREF_ADC_PIN, true, false);
    sleep_ms(2);
    const uint16_t pull_up_raw = qspi_sample_vtref_raw();

    gpio_set_pulls(LIME_V0_VTREF_ADC_PIN, false, true);
    sleep_ms(2);
    const uint16_t pull_down_raw = qspi_sample_vtref_raw();

    gpio_set_pulls(LIME_V0_VTREF_ADC_PIN, false, false);
    /* Let the 100 nF VCCB/VTREF capacitor recover before a following detect. */
    sleep_ms(20);
    qspi_last_vtref_raw = normal_raw;
    qspi_last_vtref_mv = qspi_vtref_raw_to_mv(normal_raw);
    return write_formatted(
        buffer,
        max_len,
        "LQ vd vt=%04lu raw=%04lu up=%04lu dn=%04lu\n",
        qspi_last_vtref_mv,
        normal_raw,
        pull_up_raw,
        pull_down_raw);
}

static bool qspi_vtref_ready(void)
{
    qspi_last_vtref_mv = qspi_sample_vtref_mv();
    return qspi_last_vtref_mv >= LIME_QSPI_VTREF_MIN_MV &&
           qspi_last_vtref_mv <= LIME_QSPI_VTREF_MAX_MV;
}

static bool qspi_runtime_guards_ready(void)
{
    return analog_probe_qspi_power_ready() && qspi_vtref_ready();
}

static void qspi_set_translator(bool enable)
{
    gpio_init(LIME_V0_JTAG_OE_N_PIN);
    gpio_put(
        LIME_V0_JTAG_OE_N_PIN,
        enable ? LIME_V0_JTAG_ENABLE_LEVEL : LIME_V0_JTAG_DISABLE_LEVEL);
    gpio_set_dir(LIME_V0_JTAG_OE_N_PIN, true);
    qspi_translator_enabled = enable;
    if (enable) {
        qspi_last_flags &= (uint8_t)~LIME_QSPI_FLAG_TRANSLATOR_OFF;
    } else {
        qspi_last_flags |= LIME_QSPI_FLAG_TRANSLATOR_OFF;
    }
}

static void qspi_ensure_jtag(pio_jtag_inst_t *jtag)
{
    if (qspi_jtag_ready) {
        return;
    }
    init_jtag(
        jtag,
        1000,
        LIME_V0_JTAG_TCK_PIN,
        LIME_V0_JTAG_TDI_PIN,
        LIME_V0_JTAG_TDO_PIN,
        LIME_V0_JTAG_TMS_PIN,
        LIME_GPIO_UNUSED,
        LIME_GPIO_UNUSED);
    qspi_jtag_ready = true;
    qspi_last_flags |= LIME_QSPI_FLAG_JTAG_READY;
}

static bool qspi_clock_bit(pio_jtag_inst_t *jtag, bool tms, bool tdi)
{
    return jtag_strobe(jtag, 1, tms, tdi) != 0;
}

static void qspi_tap_reset(pio_jtag_inst_t *jtag)
{
    (void)jtag_strobe(jtag, 6, true, true);
    (void)jtag_strobe(jtag, 1, false, true);
}

static void qspi_program_closeout(pio_jtag_inst_t *jtag)
{
    qspi_program_active = false;
    qspi_program_deadline_ms = 0;
    qspi_program_expected_size = 0;
    qspi_program_next_address = 0;
    if (qspi_jtag_ready) {
        qspi_tap_reset(jtag);
    }
    qspi_set_translator(false);
}

static void qspi_program_timeout_closeout(void)
{
    /*
     * The timeout runs on core 0 while QSPI commands run on core 1.  Drop U11
     * immediately, but leave PIO/TAP cleanup to the command core so the two
     * cores never strobe the same JTAG state machine concurrently.
     */
    qspi_program_active = false;
    qspi_program_deadline_ms = 0;
    qspi_set_translator(false);
}

static void qspi_goto_shift_ir_from_idle(pio_jtag_inst_t *jtag)
{
    (void)qspi_clock_bit(jtag, true, true);
    (void)qspi_clock_bit(jtag, true, true);
    (void)qspi_clock_bit(jtag, false, true);
    (void)qspi_clock_bit(jtag, false, true);
}

static void qspi_goto_shift_dr_from_idle(pio_jtag_inst_t *jtag)
{
    (void)qspi_clock_bit(jtag, true, true);
    (void)qspi_clock_bit(jtag, false, true);
    (void)qspi_clock_bit(jtag, false, true);
}

static void qspi_exit_shift_to_idle(pio_jtag_inst_t *jtag)
{
    (void)qspi_clock_bit(jtag, true, true);
    (void)qspi_clock_bit(jtag, false, true);
}

static uint32_t qspi_shift_lsb(
    pio_jtag_inst_t *jtag,
    uint32_t value,
    uint32_t bit_count)
{
    uint32_t readback = 0;
    for (uint32_t bit = 0; bit < bit_count; ++bit) {
        bool last = bit == (bit_count - 1);
        bool tdi = ((value >> bit) & 1u) != 0;
        if (qspi_clock_bit(jtag, last, tdi)) {
            readback |= (1u << bit);
        }
    }
    qspi_exit_shift_to_idle(jtag);
    return readback;
}

static void qspi_shift_bytes_lsb(
    pio_jtag_inst_t *jtag,
    const uint8_t *tx,
    uint8_t *rx,
    uint32_t byte_count)
{
    if (rx != NULL) {
        memset(rx, 0, byte_count);
    }
    for (uint32_t bit = 0; bit < byte_count * 8u; ++bit) {
        uint32_t byte_index = bit / 8u;
        uint32_t bit_index = bit % 8u;
        bool last = bit == ((byte_count * 8u) - 1u);
        bool tdi = tx != NULL && ((tx[byte_index] >> bit_index) & 1u) != 0;
        if (qspi_clock_bit(jtag, last, tdi) && rx != NULL) {
            rx[byte_index] |= (uint8_t)(1u << bit_index);
        }
    }
    qspi_exit_shift_to_idle(jtag);
}

static uint8_t qspi_reverse8(uint8_t value)
{
    value = (uint8_t)(((value & 0xF0u) >> 4u) | ((value & 0x0Fu) << 4u));
    value = (uint8_t)(((value & 0xCCu) >> 2u) | ((value & 0x33u) << 2u));
    value = (uint8_t)(((value & 0xAAu) >> 1u) | ((value & 0x55u) << 1u));
    return value;
}

static uint32_t qspi_read_idcode(pio_jtag_inst_t *jtag)
{
    qspi_tap_reset(jtag);
    qspi_goto_shift_dr_from_idle(jtag);
    return qspi_shift_lsb(jtag, 0xFFFFFFFFu, 32);
}

static void qspi_shift_ir8(pio_jtag_inst_t *jtag, uint8_t ir)
{
    qspi_goto_shift_ir_from_idle(jtag);
    (void)qspi_shift_lsb(jtag, ir, 8);
}

static void qspi_shift_dr_bytes(
    pio_jtag_inst_t *jtag,
    const uint8_t *tx,
    uint8_t *rx,
    uint32_t byte_count)
{
    qspi_goto_shift_dr_from_idle(jtag);
    qspi_shift_bytes_lsb(jtag, tx, rx, byte_count);
}

static void qspi_run_idle_cycles(pio_jtag_inst_t *jtag, uint32_t cycles)
{
    for (uint32_t i = 0; i < cycles; ++i) {
        (void)qspi_clock_bit(jtag, false, true);
    }
}

static void qspi_lattice_cmd(
    pio_jtag_inst_t *jtag,
    uint8_t ir,
    const uint8_t *tx,
    uint8_t *rx,
    uint32_t byte_count)
{
    qspi_shift_ir8(jtag, ir);
    if (byte_count > 0) {
        qspi_shift_dr_bytes(jtag, tx, rx, byte_count);
    }
}

static bool qspi_poll_ecp5_busy(pio_jtag_inst_t *jtag)
{
    uint8_t busy = 0xFFu;
    for (uint32_t poll = 0; poll < 10000u; ++poll) {
        qspi_lattice_cmd(jtag, ECP5_READ_BUSY_FLAG, NULL, &busy, 1);
        qspi_run_idle_cycles(jtag, 1000);
        if (busy == 0) {
            return true;
        }
    }
    return false;
}

static uint32_t qspi_read_ecp5_status(pio_jtag_inst_t *jtag)
{
    uint8_t rx[4] = {0};
    uint8_t tx[4] = {0};
    qspi_lattice_cmd(jtag, ECP5_READ_STATUS_REGISTER, tx, rx, sizeof(rx));
    qspi_run_idle_cycles(jtag, 1000);
    return
        ((uint32_t)rx[3] << 24u) |
        ((uint32_t)rx[2] << 16u) |
        ((uint32_t)rx[1] << 8u) |
        (uint32_t)rx[0];
}

static bool qspi_ecp5_enable_isc(pio_jtag_inst_t *jtag, uint8_t mode)
{
    qspi_lattice_cmd(jtag, ECP5_ISC_ENABLE, &mode, NULL, 1);
    qspi_run_idle_cycles(jtag, 1000);
    if (!qspi_poll_ecp5_busy(jtag)) {
        return false;
    }
    return (qspi_read_ecp5_status(jtag) & ECP5_STATUS_ISC_EN) != 0;
}

static bool qspi_ecp5_disable_isc(pio_jtag_inst_t *jtag)
{
    qspi_lattice_cmd(jtag, ECP5_ISC_DISABLE, NULL, NULL, 0);
    qspi_run_idle_cycles(jtag, 1000);
    if (!qspi_poll_ecp5_busy(jtag)) {
        return false;
    }
    return (qspi_read_ecp5_status(jtag) & ECP5_STATUS_ISC_EN) == 0;
}

static bool qspi_ecp5_erase_sram(pio_jtag_inst_t *jtag)
{
    uint8_t preload[26];
    uint8_t erase = ECP5_ERASE_SRAM;

    memset(preload, 0xFF, sizeof(preload));
    qspi_lattice_cmd(jtag, ECP5_PRELOAD_SAMPLE, preload, NULL, sizeof(preload));
    qspi_lattice_cmd(jtag, ECP5_BYPASS, NULL, NULL, 0);

    if (!qspi_ecp5_enable_isc(jtag, 0x00u)) {
        return false;
    }

    qspi_lattice_cmd(jtag, ECP5_ISC_ERASE, &erase, NULL, 1);
    qspi_run_idle_cycles(jtag, 1000);
    if (!qspi_poll_ecp5_busy(jtag)) {
        (void)qspi_ecp5_disable_isc(jtag);
        return false;
    }
    if ((qspi_read_ecp5_status(jtag) & ECP5_STATUS_FAIL) != 0) {
        (void)qspi_ecp5_disable_isc(jtag);
        return false;
    }

    return qspi_ecp5_disable_isc(jtag);
}

static bool qspi_enter_ecp5_spi_bridge(pio_jtag_inst_t *jtag)
{
    const uint8_t bridge_dr[2] = {0xFEu, 0x68u};

    qspi_last_flags |= LIME_QSPI_FLAG_BRIDGE_TRIED;
    qspi_shift_ir8(jtag, 0x3Au);
    qspi_shift_dr_bytes(jtag, bridge_dr, NULL, sizeof(bridge_dr));
    return true;
}

static void qspi_spi_transfer(
    pio_jtag_inst_t *jtag,
    uint8_t command,
    const uint8_t *tx,
    uint32_t tx_len,
    uint8_t *rx,
    uint32_t rx_len)
{
    uint8_t jtx[LIME_QSPI_SPI_XFER_MAX];
    uint8_t jrx[LIME_QSPI_SPI_XFER_MAX];
    uint32_t byte_count = tx_len + rx_len + 1u;
    if (byte_count > sizeof(jtx)) {
        byte_count = sizeof(jtx);
    }

    memset(jtx, 0, sizeof(jtx));
    memset(jrx, 0, sizeof(jrx));
    jtx[0] = qspi_reverse8(command);
    for (uint32_t i = 0; i < tx_len && (i + 1u) < byte_count; ++i) {
        jtx[i + 1u] = tx != NULL ? qspi_reverse8(tx[i]) : 0;
    }

    qspi_shift_dr_bytes(jtag, jtx, jrx, byte_count);

    if (rx != NULL) {
        for (uint32_t i = 0; i < rx_len && (i + tx_len + 1u) < byte_count; ++i) {
            rx[i] = qspi_reverse8(jrx[i + tx_len + 1u]);
        }
    }
}

static void qspi_spi_xfer(
    pio_jtag_inst_t *jtag,
    uint8_t command,
    const uint8_t *tx,
    uint8_t *rx,
    uint32_t rx_or_tx_len)
{
    uint8_t jtx[LIME_QSPI_SPI_XFER_MAX];
    uint8_t jrx[LIME_QSPI_SPI_XFER_MAX];
    uint32_t byte_count = rx_or_tx_len + 1u;
    if (byte_count > sizeof(jtx)) {
        byte_count = sizeof(jtx);
    }

    memset(jtx, 0, sizeof(jtx));
    memset(jrx, 0, sizeof(jrx));
    jtx[0] = qspi_reverse8(command);
    for (uint32_t i = 0; i < rx_or_tx_len && (i + 1u) < byte_count; ++i) {
        jtx[i + 1u] = tx != NULL ? qspi_reverse8(tx[i]) : 0;
    }

    qspi_shift_dr_bytes(jtag, jtx, jrx, byte_count);

    if (rx != NULL) {
        for (uint32_t i = 0; i < rx_or_tx_len && (i + 1u) < byte_count; ++i) {
            rx[i] = qspi_reverse8(jrx[i + 1u]);
        }
    }
}

static uint8_t qspi_read_flash_status(pio_jtag_inst_t *jtag)
{
    uint8_t status[1] = {0};
    qspi_spi_transfer(jtag, 0x05u, NULL, 0, status, sizeof(status));
    qspi_last_status = status[0];
    return status[0];
}

static void qspi_detect(pio_jtag_inst_t *jtag)
{
    uint8_t jedec[4] = {0};
    uint8_t status[1] = {0};

    qspi_last_idcode = 0;
    qspi_last_jedec = 0;
    qspi_last_status = 0;
    qspi_last_flags &= (uint8_t)(LIME_QSPI_FLAG_JTAG_READY |
                                 LIME_QSPI_FLAG_TRANSLATOR_OFF |
                                 LIME_QSPI_FLAG_ERASE_GUARDED);
    if (!qspi_runtime_guards_ready()) {
        qspi_set_translator(false);
        return;
    }

    qspi_ensure_jtag(jtag);
    qspi_set_translator(true);
    sleep_us(10);

    qspi_last_idcode = qspi_read_idcode(jtag);
    if (qspi_last_idcode == LIME_QSPI_EXPECTED_ECP5_IDCODE) {
        qspi_last_flags |= LIME_QSPI_FLAG_IDCODE_OK;
    } else {
        qspi_last_flags &= (uint8_t)~LIME_QSPI_FLAG_IDCODE_OK;
    }

    if ((qspi_last_flags & LIME_QSPI_FLAG_IDCODE_OK) != 0 && qspi_ecp5_erase_sram(jtag)) {
        qspi_last_flags |= LIME_QSPI_FLAG_CFG_READY;
    } else {
        qspi_last_flags &= (uint8_t)~LIME_QSPI_FLAG_CFG_READY;
    }

    if ((qspi_last_flags & LIME_QSPI_FLAG_CFG_READY) != 0 && qspi_enter_ecp5_spi_bridge(jtag)) {
        qspi_spi_xfer(jtag, 0xABu, NULL, NULL, 0);
        qspi_spi_xfer(jtag, 0x9Fu, NULL, jedec, sizeof(jedec));
        qspi_spi_xfer(jtag, 0x05u, NULL, status, sizeof(status));
        qspi_last_jedec =
            ((uint32_t)jedec[0] << 16u) |
            ((uint32_t)jedec[1] << 8u) |
            (uint32_t)jedec[2];
        qspi_last_status = status[0];
        if (qspi_last_jedec == LIME_QSPI_EXPECTED_W25Q128) {
            qspi_last_flags |= LIME_QSPI_FLAG_JEDEC_OK;
        } else {
            qspi_last_flags &= (uint8_t)~LIME_QSPI_FLAG_JEDEC_OK;
        }
        qspi_last_flags |= LIME_QSPI_FLAG_STATUS_OK;
    }

    qspi_tap_reset(jtag);
    qspi_set_translator(false);
}

static bool qspi_accepts_erase_token(const uint8_t *commands, uint32_t count)
{
    return count >= 6u &&
        commands[2] == 'L' &&
        commands[3] == 'Q' &&
        commands[4] == 'E' &&
        commands[5] == '1';
}

static bool qspi_accepts_program_token(const uint8_t *commands, uint32_t count)
{
    return count >= 6u &&
        commands[2] == 'L' &&
        commands[3] == 'Q' &&
        commands[4] == 'P' &&
        commands[5] == '1';
}

static bool qspi_wait_flash_ready(pio_jtag_inst_t *jtag)
{
    for (uint32_t poll = 0; poll < 18000u; ++poll) {
        if (!qspi_runtime_guards_ready()) {
            return false;
        }
        uint8_t status = qspi_read_flash_status(jtag);
        if ((status & 0x01u) == 0) {
            return true;
        }
        sleep_ms(10);
    }
    return false;
}

static bool qspi_wait_flash_ready_page(pio_jtag_inst_t *jtag)
{
    for (uint32_t poll = 0; poll < 5000u; ++poll) {
        if (!qspi_program_active || !qspi_runtime_guards_ready()) {
            return false;
        }
        uint8_t status = qspi_read_flash_status(jtag);
        if ((status & 0x01u) == 0) {
            return true;
        }
        sleep_us(200);
    }
    return false;
}

static void qspi_flash_read(
    pio_jtag_inst_t *jtag,
    uint32_t address,
    uint8_t *rx,
    uint32_t len)
{
    const uint8_t tx[3] = {
        (uint8_t)((address >> 16u) & 0xFFu),
        (uint8_t)((address >> 8u) & 0xFFu),
        (uint8_t)(address & 0xFFu),
    };
    qspi_spi_transfer(jtag, 0x03u, tx, sizeof(tx), rx, len);
}

static bool qspi_verify_blank_sample(pio_jtag_inst_t *jtag)
{
    uint8_t sample[16] = {0};
    qspi_flash_read(jtag, 0, sample, sizeof(sample));
    qspi_last_verify = 0;
    for (uint32_t i = 0; i < sizeof(sample); ++i) {
        qspi_last_verify |= (uint8_t)(sample[i] ^ 0xFFu);
    }
    return qspi_last_verify == 0;
}

static uint32_t qspi_erase_chip(pio_jtag_inst_t *jtag, uint8_t *buffer, uint32_t max_len)
{
    qspi_detect(jtag);
    if ((qspi_last_flags & LIME_QSPI_FLAG_IDCODE_OK) == 0) {
        return write_formatted(
            buffer,
            max_len,
            "LQ erase blocked id=%08lx vt=%04lu\n",
            qspi_last_idcode,
            qspi_last_vtref_mv,
            0,
            0);
    }
    if ((qspi_last_flags & LIME_QSPI_FLAG_JEDEC_OK) == 0) {
        return write_formatted(
            buffer,
            max_len,
            "LQ erase blocked je=%06lx\n",
            qspi_last_jedec,
            0,
            0,
            0);
    }
    if ((qspi_last_status & 0x1Cu) != 0) {
        return write_formatted(
            buffer,
            max_len,
            "LQ erase blocked sr=%02lx\n",
            qspi_last_status,
            0,
            0,
            0);
    }
    if (!qspi_runtime_guards_ready()) {
        qspi_set_translator(false);
        return write_text(buffer, max_len, "LQ erase blocked power\n");
    }

    qspi_ensure_jtag(jtag);
    qspi_set_translator(true);
    qspi_enter_ecp5_spi_bridge(jtag);

    qspi_spi_transfer(jtag, 0x06u, NULL, 0, NULL, 0);
    if ((qspi_read_flash_status(jtag) & 0x02u) == 0) {
        qspi_tap_reset(jtag);
        qspi_set_translator(false);
        return write_formatted(
            buffer,
            max_len,
            "LQ erase fail wel sr=%02lx\n",
            qspi_last_status,
            0,
            0,
            0);
    }

    qspi_spi_transfer(jtag, 0xC7u, NULL, 0, NULL, 0);
    if (!qspi_wait_flash_ready(jtag)) {
        qspi_tap_reset(jtag);
        qspi_set_translator(false);
        return write_formatted(
            buffer,
            max_len,
            "LQ erase timeout sr=%02lx\n",
            qspi_last_status,
            0,
            0,
            0);
    }

    if (!qspi_verify_blank_sample(jtag)) {
        qspi_tap_reset(jtag);
        qspi_set_translator(false);
        return write_formatted(
            buffer,
            max_len,
            "LQ erase verify=%02lx sr=%02lx\n",
            qspi_last_verify,
            qspi_last_status,
            0,
            0);
    }

    qspi_tap_reset(jtag);
    qspi_set_translator(false);
    return write_formatted(
        buffer,
        max_len,
        "LQ erase done sr=%02lx f=%02lx\n",
        qspi_last_status,
        qspi_last_flags,
        0,
        0);
}

static bool qspi_program_precheck_ok(void)
{
    return
        (qspi_last_flags & LIME_QSPI_FLAG_IDCODE_OK) != 0 &&
        (qspi_last_flags & LIME_QSPI_FLAG_JEDEC_OK) != 0 &&
        (qspi_last_status & 0x1Cu) == 0;
}

static uint32_t qspi_program_begin(
    pio_jtag_inst_t *jtag,
    const uint8_t *commands,
    uint32_t count,
    uint8_t *buffer,
    uint32_t max_len)
{
    qspi_program_closeout(jtag);
    qspi_program_timed_out = false;
    if (!qspi_accepts_program_token(commands, count) || count < 10u) {
        return write_text(buffer, max_len, "LQ prog blocked begin\n");
    }
    uint32_t expected_size =
        ((uint32_t)commands[6] << 24u) |
        ((uint32_t)commands[7] << 16u) |
        ((uint32_t)commands[8] << 8u) |
        (uint32_t)commands[9];
    if (expected_size == 0u || expected_size > LIME_QSPI_FLASH_CAPACITY) {
        return write_formatted(
            buffer, max_len, "LQ prog blocked size=%08lx\n", expected_size, 0, 0, 0);
    }
    qspi_detect(jtag);
    if (!qspi_program_precheck_ok()) {
        return write_formatted(
            buffer,
            max_len,
            "LQ prog blocked id=%08lx je=%06lx sr=%02lx f=%02lx vt=%04lu\n",
            qspi_last_idcode,
            qspi_last_jedec,
            qspi_last_status,
            qspi_last_flags,
            qspi_last_vtref_mv);
    }

    qspi_ensure_jtag(jtag);
    if (!qspi_runtime_guards_ready()) {
        qspi_program_closeout(jtag);
        return write_text(buffer, max_len, "LQ prog blocked power\n");
    }
    qspi_set_translator(true);
    qspi_enter_ecp5_spi_bridge(jtag);
    qspi_program_expected_size = expected_size;
    qspi_program_next_address = 0;
    qspi_program_active = true;
    qspi_refresh_program_deadline();
    return write_formatted(
        buffer,
        max_len,
        "LQ prog begin id=%08lx je=%06lx n=%08lx f=%02lx\n",
        qspi_last_idcode,
        qspi_last_jedec,
        qspi_program_expected_size,
        qspi_last_flags);
}

static uint32_t qspi_program_end(pio_jtag_inst_t *jtag, uint8_t *buffer, uint32_t max_len)
{
    if (!qspi_program_active) {
        qspi_program_closeout(jtag);
        return write_text(buffer, max_len, "LQ prog blocked inactive\n");
    }
    uint32_t completed = qspi_program_next_address;
    uint32_t expected = qspi_program_expected_size;
    qspi_program_closeout(jtag);
    if (completed != expected) {
        return write_formatted(
            buffer, max_len, "LQ prog incomplete a=%08lx n=%08lx\n",
            completed, expected, 0, 0);
    }
    return write_formatted(
        buffer,
        max_len,
        "LQ prog end n=%08lx sr=%02lx f=%02lx\n",
        completed,
        qspi_last_status,
        qspi_last_flags,
        0);
}

static uint32_t qspi_program_chunk(
    pio_jtag_inst_t *jtag,
    const uint8_t *commands,
    uint32_t count,
    uint8_t *buffer,
    uint32_t max_len)
{
    uint8_t verify[LIME_QSPI_PROGRAM_MAX_DATA];
    uint8_t tx[3u + LIME_QSPI_PROGRAM_MAX_DATA];
    uint32_t address;
    uint32_t len;

    if (!qspi_program_active) {
        return write_text(buffer, max_len, "LQ prog blocked inactive\n");
    }
    if (!qspi_accepts_program_token(commands, count)) {
        qspi_program_closeout(jtag);
        return write_text(buffer, max_len, "LQ prog blocked token\n");
    }
    if (count < 10u) {
        qspi_program_closeout(jtag);
        return write_text(buffer, max_len, "LQ prog blocked short\n");
    }

    address =
        ((uint32_t)commands[6] << 16u) |
        ((uint32_t)commands[7] << 8u) |
        (uint32_t)commands[8];
    len = commands[9];

    if (len == 0 || len > LIME_QSPI_PROGRAM_MAX_DATA || count < (10u + len)) {
        qspi_program_closeout(jtag);
        return write_formatted(buffer, max_len, "LQ prog blocked len=%02lx\n", len, 0, 0, 0);
    }
    if (((address & 0xFFu) + len) > LIME_QSPI_FLASH_PAGE_SIZE) {
        qspi_program_closeout(jtag);
        return write_formatted(buffer, max_len, "LQ prog blocked page=%06lx\n", address, len, 0, 0);
    }
    if (address != qspi_program_next_address ||
        address + len > qspi_program_expected_size) {
        qspi_program_closeout(jtag);
        return write_formatted(
            buffer, max_len, "LQ prog blocked order=%06lx\n", address, 0, 0, 0);
    }
    if (!qspi_runtime_guards_ready()) {
        qspi_program_closeout(jtag);
        return write_text(buffer, max_len, "LQ prog blocked power\n");
    }
    qspi_refresh_program_deadline();

    qspi_spi_transfer(jtag, 0x06u, NULL, 0, NULL, 0);
    if ((qspi_read_flash_status(jtag) & 0x02u) == 0) {
        qspi_program_closeout(jtag);
        return write_formatted(buffer, max_len, "LQ prog fail wel sr=%02lx\n", qspi_last_status, 0, 0, 0);
    }

    tx[0] = (uint8_t)((address >> 16u) & 0xFFu);
    tx[1] = (uint8_t)((address >> 8u) & 0xFFu);
    tx[2] = (uint8_t)(address & 0xFFu);
    memcpy(&tx[3], &commands[10], len);
    qspi_spi_transfer(jtag, 0x02u, tx, 3u + len, NULL, 0);

    if (!qspi_wait_flash_ready_page(jtag)) {
        qspi_program_closeout(jtag);
        return write_formatted(buffer, max_len, "LQ prog timeout sr=%02lx\n", qspi_last_status, 0, 0, 0);
    }

    qspi_flash_read(jtag, address, verify, len);
    qspi_last_verify = 0;
    for (uint32_t i = 0; i < len; ++i) {
        qspi_last_verify |= (uint8_t)(verify[i] ^ commands[10u + i]);
    }
    if (qspi_last_verify != 0) {
        qspi_program_closeout(jtag);
        return write_formatted(
            buffer,
            max_len,
            "LQ prog verify=%02lx a=%06lx\n",
            qspi_last_verify,
            address,
            0,
            0);
    }

    qspi_program_next_address += len;
    qspi_refresh_program_deadline();

    return write_formatted(
        buffer,
        max_len,
        "LQ prog ok a=%06lx n=%02lx\n",
        address,
        len,
        0,
        0);
}
#endif

void qspi_service_init(void)
{
#if LIME_JIG_QSPI_SERVICE_BUILD
    qspi_program_active = false;
    qspi_program_timed_out = false;
    qspi_program_deadline_ms = 0;
    qspi_set_translator(false);
    adc_init();
    adc_gpio_init(LIME_V0_VTREF_ADC_PIN);
    qspi_last_vtref_mv = qspi_sample_vtref_mv();
#endif
}

void qspi_service_force_safe(pio_jtag_inst_t *jtag)
{
#if LIME_JIG_QSPI_SERVICE_BUILD
    qspi_program_closeout(jtag);
#else
    (void)jtag;
#endif
}

void qspi_service_task(pio_jtag_inst_t *jtag)
{
#if LIME_JIG_QSPI_SERVICE_BUILD
    (void)jtag;
    uint32_t deadline = qspi_program_deadline_ms;
    if (qspi_program_active && deadline != 0u &&
        (int32_t)(qspi_now_ms() - deadline) >= 0) {
        qspi_program_timed_out = true;
        qspi_program_timeout_closeout();
    }
#else
    (void)jtag;
#endif
}

uint32_t qspi_service_handle(
    pio_jtag_inst_t *jtag,
    const uint8_t *commands,
    uint32_t count,
    uint8_t *buffer,
    uint32_t max_len,
    uint32_t *consumed_extra)
{
    uint8_t subcommand = LIME_QSPI_SUB_INFO;
    if (consumed_extra != NULL) {
        *consumed_extra = 0;
    }
    if (count >= 2u) {
        subcommand = commands[1];
        if (consumed_extra != NULL) {
            *consumed_extra = 1;
        }
    }

#if !LIME_JIG_QSPI_SERVICE_BUILD
    (void)jtag;
    (void)commands;
    (void)count;
    (void)subcommand;
    return write_text(buffer, max_len, "LIMEQ0 unavailable\n");
#else
    if (qspi_program_active && subcommand != LIME_QSPI_SUB_PROGRAM_CHUNK &&
        subcommand != LIME_QSPI_SUB_PROGRAM_END) {
        qspi_program_closeout(jtag);
    }
    switch (subcommand) {
    case LIME_QSPI_SUB_INFO:
        return write_formatted(
            buffer, max_len, "LIMEQ1 0.2 unified p=%lu to=%lu\n",
            qspi_program_active ? 1u : 0u,
            qspi_program_timed_out ? 1u : 0u,
            0,
            0);
    case LIME_QSPI_SUB_STATUS:
        return write_formatted(
            buffer,
            max_len,
            "LQ stat id=%08lx je=%06lx f=%02lx vt=%04lu p=%lu to=%lu\n",
            qspi_last_idcode,
            qspi_last_jedec,
            qspi_last_flags,
            qspi_last_vtref_mv,
            qspi_program_active ? 1u : 0u,
            qspi_program_timed_out ? 1u : 0u);
    case LIME_QSPI_SUB_DETECT:
        qspi_detect(jtag);
        return write_formatted(
            buffer,
            max_len,
            "LQ det id=%08lx je=%06lx sr=%02lx f=%02lx vt=%04lu\n",
            qspi_last_idcode,
            qspi_last_jedec,
            qspi_last_status,
            qspi_last_flags,
            qspi_last_vtref_mv);
    case LIME_QSPI_SUB_ERASE:
        if (consumed_extra != NULL && count >= 6u) {
            *consumed_extra = 5;
        }
        qspi_last_flags |= LIME_QSPI_FLAG_ERASE_GUARDED;
        if (!qspi_accepts_erase_token(commands, count)) {
            return write_text(buffer, max_len, "LQ erase blocked token\n");
        }
#if LIME_QSPI_ENABLE_DESTRUCTIVE_ERASE
        return qspi_erase_chip(jtag, buffer, max_len);
#else
        return write_text(buffer, max_len, "LQ erase blocked recovery\n");
#endif
    case LIME_QSPI_SUB_PROGRAM_BEGIN:
        if (consumed_extra != NULL && count >= 10u) {
            *consumed_extra = 9;
        }
        return qspi_program_begin(jtag, commands, count, buffer, max_len);
    case LIME_QSPI_SUB_PROGRAM_CHUNK:
        if (count >= 10u && consumed_extra != NULL) {
            *consumed_extra = 9u + commands[9];
        }
        return qspi_program_chunk(jtag, commands, count, buffer, max_len);
    case LIME_QSPI_SUB_PROGRAM_END:
        if (consumed_extra != NULL && count >= 6u) {
            *consumed_extra = 5;
        }
        if (!qspi_accepts_program_token(commands, count)) {
            return write_text(buffer, max_len, "LQ prog blocked token\n");
        }
        return qspi_program_end(jtag, buffer, max_len);
    case LIME_QSPI_SUB_VTREF_DIAG:
        return qspi_vtref_diagnostic(buffer, max_len);
    default:
        return write_text(buffer, max_len, "LQ bad-subcmd\n");
    }
#endif
}
