/*
 * Copyright (c) 2017 Jean THOMAS.
 * Copyright (c) 2020-2022 Patrick Dussud
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the Software
 * is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES
 * OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
 * CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE
 * OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
*/

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include <pico/stdlib.h>
#include <hardware/clocks.h>
#include <hardware/gpio.h>
#include <hardware/watchdog.h>

#include "jtag.pio.h"
#include "tusb.h"
#include "pio_jtag.h"
#include "cmd.h"
#include "analog_probe.h"
#include "qspi_service.h"
#include "lime_jig_config.h"
#include "pico/bootrom.h"

#define CMD_TX_BUF_SIZE 64u

enum CommandIdentifier {
  CMD_STOP = 0x00,
  CMD_INFO = 0x01,
  CMD_FREQ = 0x02,
  CMD_XFER = 0x03,
  CMD_SETSIG = 0x04,
  CMD_GETSIG = 0x05,
  CMD_CLK = 0x06,
  CMD_SETVOLTAGE = 0x07,
  CMD_GOTOBOOTLOADER = 0x08,
  CMD_LIME_ANALOG_INFO = 0x09,
  CMD_LIME_ANALOG_SAFE = 0x0A,
  CMD_LIME_ANALOG_STATUS = 0x0B,
  CMD_LIME_TEST_INFO = 0x0C,
  CMD_LIME_QSPI_SERVICE = 0x0D,
  CMD_LIME_DUT_POWER = 0x0E,
  CMD_LIME_BOARD_RESET = 0x0F
};

enum CommandModifier
{
  // CMD_XFER
  NO_READ = 0x80,
  EXTEND_LENGTH = 0x40,
  // CMD_CLK
  READOUT = 0x80,
};

enum SignalIdentifier {
  SIG_TCK = 1 << 1,
  SIG_TDI = 1 << 2,
  SIG_TDO = 1 << 3,
  SIG_TMS = 1 << 4,
  SIG_TRST = 1 << 5,
  SIG_SRST = 1 << 6
};

/**
 * @brief Handle CMD_INFO command
 *
 * CMD_INFO returns a string to the host software. This
 * could be used to check DirtyJTAG firmware version
 * or supported commands.
 *
 * @param usbd_dev USB device
 */
static uint32_t  cmd_info(uint8_t *buffer);

/**
 * @brief Handle CMD_FREQ command
 *
 * CMD_FREQ sets the clock frequency on the probe.
 * Currently this does not changes anything.
 *
 * @param commands Command data
 */
static void cmd_freq(pio_jtag_inst_t* jtag, const uint8_t *commands);

/**
 * @brief Handle CMD_XFER command
 *
 * CMD_XFER reads and writes data simultaneously.
 *
 * @param usbd_dev USB device
 * @param commands Command data
 */
static uint32_t cmd_xfer(pio_jtag_inst_t* jtag, const uint8_t *commands, bool extend_length, bool no_read, uint8_t* tx_buf);

/**
 * @brief Handle CMD_SETSIG command
 *
 * CMD_SETSIG set the logic state of the JTAG signals.
 *
 * @param commands Command data
 */
static void cmd_setsig(pio_jtag_inst_t* jtag, const uint8_t *commands);

/**
 * @brief Handle CMD_GETSIG command
 *
 * CMD_GETSIG gets the current signal state.
 * 
 * @param usbd_dev USB device
 */
static uint32_t cmd_getsig(pio_jtag_inst_t* jtag, uint8_t *buffer);

/**
 * @brief Handle CMD_CLK command
 *
 * CMD_CLK sends clock pulses with specific TMS and TDI state.
 *
 * @param usbd_dev USB device
 * @param commands Command data
 * @param readout Enable TDO readout
 */
static uint32_t cmd_clk(pio_jtag_inst_t *jtag, const uint8_t *commands, bool readout, uint8_t *buffer);
/**
 * @brief Handle CMD_SETVOLTAGE command
 *
 * CMD_SETVOLTAGE sets the I/O voltage for devices that support this feature.
 *
 * @param commands Command data
 */
static void cmd_setvoltage(const uint8_t *commands);

/**
 * @brief Handle CMD_GOTOBOOTLOADER command
 *
 * CMD_GOTOBOOTLOADER resets the MCU and enters its bootloader (if installed)
 */
static void cmd_gotobootloader(void);
static uint32_t cmd_lime_test_info(uint8_t *buffer);
static uint32_t cmd_lime_board_reset(uint8_t *buffer, const uint8_t *commands,
                                     uint32_t remaining);

static uint32_t tx_remaining(uint8_t *tx_buf, uint8_t *output_buffer)
{
  return CMD_TX_BUF_SIZE - (uint32_t)(output_buffer - tx_buf);
}

static bool lime_profile_allows_command(uint8_t cmd)
{
#if LIME_JIG_TEST_BUILD || LIME_JIG_QSPI_SERVICE_BUILD
  switch (cmd & 0x0F) {
  case CMD_INFO:
  case CMD_LIME_ANALOG_INFO:
  case CMD_LIME_ANALOG_SAFE:
  case CMD_LIME_ANALOG_STATUS:
  case CMD_LIME_TEST_INFO:
  case CMD_GOTOBOOTLOADER:
#if LIME_JIG_QSPI_SERVICE_BUILD
  case CMD_LIME_QSPI_SERVICE:
#endif
#if LIME_DUT_POWER_CONTROL_ENABLE
  case CMD_LIME_DUT_POWER:
#endif
  case CMD_LIME_BOARD_RESET:
    return true;
  default:
    return false;
  }
#else
  (void)cmd;
  return true;
#endif
}

uint32_t cmd_handle(pio_jtag_inst_t* jtag, uint8_t* rxbuf, uint32_t count,
                    uint8_t* tx_buf) {
  uint8_t *commands= (uint8_t*)rxbuf;
  uint8_t *output_buffer = tx_buf;
  while ((commands < (rxbuf + count)) && (*commands != CMD_STOP))
  {
    if (!lime_profile_allows_command(*commands))
    {
      return 0;
    }

    switch ((*commands)&0x0F) {
    case CMD_INFO:
    {
      uint32_t trbytes = cmd_info(output_buffer);
      output_buffer += trbytes;
      break;
    }
    case CMD_FREQ:
      cmd_freq(jtag, commands);
      commands += 2;
      break;

    case CMD_XFER:
    {
      bool no_read = *commands & NO_READ;
      uint32_t trbytes = cmd_xfer(jtag, commands, *commands & EXTEND_LENGTH, no_read, output_buffer);
      commands += 1 + trbytes;
      output_buffer += (no_read ? 0 : trbytes);
      break;
    }
    case CMD_SETSIG:
      cmd_setsig(jtag, commands);
      commands += 2;
      break;

    case CMD_GETSIG:
    {
      uint32_t trbytes = cmd_getsig(jtag, output_buffer);
      output_buffer += trbytes;
      break;
    }
    case CMD_CLK:
    {
      uint32_t trbytes = cmd_clk(jtag, commands, !!(*commands & READOUT), output_buffer);
      output_buffer += trbytes;
      commands += 2;
      break;
    }
    case CMD_SETVOLTAGE:
      cmd_setvoltage(commands);
      commands += 1;
      break;

    case CMD_GOTOBOOTLOADER:
      cmd_gotobootloader();
      break;

    case CMD_LIME_ANALOG_INFO:
    {
      uint32_t trbytes = analog_probe_write_info(output_buffer, tx_remaining(tx_buf, output_buffer));
      output_buffer += trbytes;
      break;
    }

    case CMD_LIME_ANALOG_SAFE:
    {
      qspi_service_force_safe(jtag);
      uint32_t trbytes = analog_probe_safe_state(output_buffer, tx_remaining(tx_buf, output_buffer));
      output_buffer += trbytes;
      break;
    }

    case CMD_LIME_ANALOG_STATUS:
    {
      uint32_t trbytes = analog_probe_write_status(output_buffer, tx_remaining(tx_buf, output_buffer));
      output_buffer += trbytes;
      break;
    }

    case CMD_LIME_TEST_INFO:
    {
      uint32_t trbytes = cmd_lime_test_info(output_buffer);
      output_buffer += trbytes;
      break;
    }

    case CMD_LIME_QSPI_SERVICE:
    {
      uint32_t consumed_extra = 0;
      uint32_t remaining = (uint32_t)((rxbuf + count) - commands);
      uint32_t trbytes = qspi_service_handle(
          jtag,
          commands,
          remaining,
          output_buffer,
          tx_remaining(tx_buf, output_buffer),
          &consumed_extra);
      commands += consumed_extra;
      output_buffer += trbytes;
      break;
    }

    case CMD_LIME_DUT_POWER:
    {
      uint32_t remaining = (uint32_t)((rxbuf + count) - commands);
      if (remaining >= 2u && commands[1] == LIME_BOARD_SUB_POWER_OFF) {
        qspi_service_force_safe(jtag);
      }
      uint32_t trbytes = analog_probe_board_control(
          output_buffer,
          tx_remaining(tx_buf, output_buffer),
          commands,
          remaining);
      commands += remaining;
      output_buffer += trbytes;
      break;
    }

    case CMD_LIME_BOARD_RESET:
    {
      uint32_t remaining = (uint32_t)((rxbuf + count) - commands);
      uint32_t trbytes = cmd_lime_board_reset(output_buffer, commands, remaining);
      commands += remaining;
      output_buffer += trbytes;
      break;
    }
	      
    default:
      return 0; /* Unsupported command, halt */
      break;
    }

    commands++;
  }
  /* TinyUSB is serviced by core 0; return the completed response to it. */
  return (uint32_t)(output_buffer - tx_buf);
}

static uint32_t cmd_info(uint8_t *buffer) {
  char info_string[10] = "DJTAG2\n";
  memcpy(buffer, info_string, 10);
  return 10;
}

static void cmd_freq(pio_jtag_inst_t* jtag, const uint8_t *commands) {
  jtag_set_clk_freq(jtag, (commands[1] << 8) | commands[2]);
}

//static uint8_t output_buffer[64];

static uint32_t cmd_xfer(pio_jtag_inst_t* jtag, const uint8_t *commands, bool extend_length, bool no_read, uint8_t* tx_buf) {
  uint16_t transferred_bits;
  uint8_t* output_buffer = 0;
  transferred_bits = commands[1];
  if (extend_length)
  {
    transferred_bits += 256;
  }
  // Ensure we don't do over-read
  if (transferred_bits > 62 * 8)
  {
    transferred_bits = 62 * 8;
  }

  /* Fill the output buffer with zeroes */
  if (!no_read)
  {
    output_buffer = tx_buf;
    memset(output_buffer, 0, (transferred_bits + 7) / 8);
  }

  jtag_transfer(jtag, transferred_bits, commands+2, output_buffer);

  return (transferred_bits + 7) / 8;
}

static void cmd_setsig(pio_jtag_inst_t* jtag, const uint8_t *commands) {
  uint8_t signal_mask, signal_status;

  signal_mask = commands[1];
  signal_status = commands[2];

  if (signal_mask & SIG_TCK) {
    jtag_set_clk(jtag,signal_status & SIG_TCK);
  }

  if (signal_mask & SIG_TDI) {
    jtag_set_tdi(jtag, signal_status & SIG_TDI);
  }

  if (signal_mask & SIG_TMS) {
    jtag_set_tms(jtag, signal_status & SIG_TMS);
  }
  
  if (signal_mask & SIG_TRST) {
    jtag_set_trst(jtag, signal_status & SIG_TRST);
  }

  if (signal_mask & SIG_SRST) {
    jtag_set_rst(jtag, signal_status & SIG_SRST);
  }
}

static uint32_t cmd_getsig(pio_jtag_inst_t* jtag, uint8_t *buffer)
{
  uint8_t signal_status = 0;
  
  if (jtag_get_tdo(jtag)) {
    signal_status |= SIG_TDO;
  }
  buffer[0] = signal_status;
  return 1;
}

static uint32_t cmd_clk(pio_jtag_inst_t *jtag, const uint8_t *commands, bool readout, uint8_t *buffer)
{
  uint8_t signals, clk_pulses;
  signals = commands[1];
  clk_pulses = commands[2];
  uint8_t readout_val = jtag_strobe(jtag, clk_pulses, signals & SIG_TMS, signals & SIG_TDI);

  if (readout)
  {
    buffer[0] = readout_val;
  }
  return readout ? 1 : 0;
}

static void cmd_setvoltage(const uint8_t *commands) {
  (void)commands;
}

static void cmd_gotobootloader(void) {
  reset_usb_boot(0, 0);
}

static uint32_t cmd_lime_test_info(uint8_t *buffer)
{
#if LIME_JIG_UNIFIED_BUILD
  char info_string[12] = "LIMEJ1 1.0\n";
#elif LIME_JIG_QSPI_SERVICE_BUILD
  char info_string[12] = "LIMEQ1 0.2\n";
#elif LIME_JIG_TEST_BUILD
  char info_string[12] = "LIMET1 0.7\n";
#else
  char info_string[12] = "LIMET0 0.7\n";
#endif
  memcpy(buffer, info_string, sizeof(info_string));
  return sizeof(info_string);
}

static uint32_t cmd_lime_board_reset(uint8_t *buffer, const uint8_t *commands,
                                     uint32_t remaining)
{
  static const char token[] = "LBR1";
  static const char blocked[] = "LBR guard token missing\n";
  static const char accepted[] = "LBR reset accepted\n";
  if (remaining < 5u || memcmp(commands + 1u, token, sizeof(token) - 1u) != 0) {
    memcpy(buffer, blocked, sizeof(blocked) - 1u);
    return sizeof(blocked) - 1u;
  }

  /*
   * A watchdog reset, unlike reset_usb_boot(), exercises the real boot-ROM
   * QSPI_SS sample.  With CM5 GPIO23 asserted through U8, the RP2040 must
   * enumerate in BOOTSEL.  The 100 ms delay lets TinyUSB flush this response.
   */
  watchdog_reboot(0, 0, 100);
  memcpy(buffer, accepted, sizeof(accepted) - 1u);
  return sizeof(accepted) - 1u;
}
