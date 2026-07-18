# LimeJig V0 RP2040 Firmware

Local jig fork of `pico-dirtyJtag` for the LimeJig V0 fixture.

Fork source:

- upstream: `https://github.com/phdussud/pico-dirtyJtag.git`
- imported commit: `59b7f34fb031e164dafae6b3a56875687d1acf77`

Compatibility rule: keep the USB VID:PID `1209:c0ca`, product string
`DirtyJTAG`, and `CMD_INFO` response `DJTAG2` unless the host toolchain is also
changed. The explicit development-only `dirtyJtag` target retains
OpenFPGALoader compatibility; the production fixture image rejects generic
host-driven JTAG commands.

V0 firmware role:

- retain DirtyJTAG/OpenFPGALoader as an explicit development target
- add board-control commands for the V0 hardware that exists now
- keep deferred analog rail-signature commands safe/unconfigured
- do not require CM5 factory authorization checks in RP2040 firmware

The V0 firmware design will be maintained in the standalone project docs and
in the `limejig-support` package context.

Current implemented private Lime jig commands use the same vendor bulk
endpoints:

| Command | Opcode | Payload | Response |
| --- | ---: | --- | --- |
| `CMD_LIME_ANALOG_INFO` | `0x09` | none | ASCII `LIMEA0` or `LIMEA1` |
| `CMD_LIME_ANALOG_SAFE` | `0x0a` | none | 12-byte `LA` status packet |
| `CMD_LIME_ANALOG_STATUS` | `0x0b` | none | 12-byte `LA` status packet |
| `CMD_LIME_TEST_INFO` | `0x0c` | none | ASCII profile marker |
| `CMD_LIME_QSPI_SERVICE` | `0x0d` | service subcommand | ASCII QSPI service result |
| `CMD_LIME_DUT_POWER` | `0x0e` | board subcommand; `LPA1` required for ON | `LP`, `LI`, or `LM` board packet |
| `CMD_LIME_BOARD_RESET` | `0x0f` | token `LBR1` | guarded normal watchdog reset |

`LIMEA0` means the deferred analog rail-signature command surface is present but
not enabled. `LIMEA1` is reserved for a later schematic-assigned analog AFE
build after `lime_jig_config.h` is populated and `LIME_ANALOG_ENABLE` is set.

Implemented V0 board-control command surface:

- persistent U9 DUT 5 V status/OFF/guarded-ON plus the compatible guarded
  power-cycle command
- U9 active-low fault and U10 CM5 USB-peripheral eFuse fault readback
- INA236 ID/configuration/calibration checks and current/bus/power sampling
- sampled current profiles in the host helper
- guarded normal watchdog reset, used with CM5 GPIO23/U8 to prove the physical
  RP2040 BOOTSEL path

The real-board profile sets both `LIME_DUT_POWER_CONTROL_ENABLE=1` and
`LIME_INA236_ENABLE=1`. It advertises `dut_power_cycle`, `ina236_telemetry`,
and `guarded_reset`. U9 is driven OFF at every RP2040 boot.

The private QSPI service inside the unified production image owns the
hardware-provided JTAG guard:

- it samples target `VTREF` through the 68k/100k divider on `GPIO26` / ADC0;
- it accepts 2.8..3.6 V at the DUT VTREF rail;
- it requires U9 enabled, no U9/U10 fault, and a fresh INA236 bus sample above
  4.5 V before enabling U11 and rechecks these conditions while erasing or
  programming;
- it keeps the GPIO20 active-low U11 OE disabled when VTREF is absent or invalid;
- it reports measured DUT millivolts as `vt=<mV>` in QSPI status/detect output.
- `qspi-vtref-diag` keeps U11 disabled and reports normal, weak-pull-up, and
  weak-pull-down GPIO26 ADC codes so an assembled divider/open-contact fault can
  be distinguished without driving JTAG.

- guarded programming declares the complete image length, accepts only
  contiguous bounded page writes, verifies each page by readback, and requires
  exact length at closeout;
- a two-second inactive programming session timeout resets the TAP and disables
  U11, as do `safe` and `power-off-dut`.

Generic JTAG remains disabled in the unified production image and is not
authorized by the private service guard.

Deferred analog hardware target:

- four-channel pre-power LDO rail-signature scan
- one fixed about 100 uA current source
- hardware-off gate for the 100 uA current source
- one selected DUT rail at a time
- pre-power LDO force/sense mux through `TMUX1309ABQBR`
- powered-rail monitor through `TMUX1308ABQBR` into the `MCP3561R` ADC path
- default-off ADC mode-select/isolation switch between diode/pre-power and
  powered-voltage buffer paths
- all DUT-facing source and mux controls forced to safe state at boot

The V0 hardware source is the standalone KiCad project under
`../../hardware/kicad/`.

The firmware safe state must keep the current source disabled, both rail muxes
disabled, the ADC mode-select switch open, and ADC chip select inactive until
the schematic-assigned pin map is reviewed and `LIME_ANALOG_ENABLE` is set.

Quick command check after flashing:

```sh
python3 tools/lime_analog_probe.py info
python3 tools/lime_analog_probe.py safe
python3 tools/lime_analog_probe.py status
```

Firmware profiles:

- `limejig_unified` is the only packaged and deployed fixture target. It is
  excluded from CMake's generic default only to prevent an accidental
  development build from being mistaken for a fixture artifact.
- It reports `LIMEJ1 1.0`, disables CDC UART and generic DirtyJTAG
  initialization, and combines the guarded board-control, INA236, safe/reset,
  and private QSPI surfaces in one persistent image.
- `dirtyJtag`, `dirtyJtag_test`, and `dirtyJtag_qspi_service` remain source-tree
  development/recovery targets only. They are not installed by `limejig-core`
  and are never switched during an eleven-step DUT procedure.
- `dirtyJtag` reports `LIMET0 0.7` and enables JTAG. Treat it as a development
  and debug artifact, not production fixture firmware.
- The test target disables CDC UART interfaces, skips JTAG pin initialization,
  and rejects generic JTAG-driving commands. On the real-board build it still
  exposes only the guarded power/INA/reset board-control surface.
- The private `CMD_LIME_TEST_INFO` command (`0x0c`) returns `LIMEJ1 1.0` on
  unified firmware, `LIMET0 0.7` on
  production firmware, `LIMET1 0.7` on test firmware, and `LIMEQ1 0.2` on QSPI
  service firmware, so software can reject any non-unified carrier state.
- The QSPI service target rejects generic DirtyJTAG transfer commands and only
  exposes private `qspi-info`, `qspi-status`, `qspi-detect`, and guarded
  `qspi-erase` subcommands. `qspi-detect` is read-only and attempts the ECP5
  IDCODE and Winbond W25Q128 JEDEC/status read path through the internal JTAG
  bridge. It first checks the GPIO26 VTREF measurement and leaves GPIO20/U11
  disabled unless DUT VTREF is 2.8..3.6 V. `qspi-erase` requires the explicit host token, checks the accepted
  ECP5 IDCODE and W25Q128 JEDEC/status state, issues write-enable plus chip
  erase, polls WIP with a timeout, verifies sampled flash bytes read blank, and
  returns the JTAG translator to the disabled state.
- The standard DirtyJTAG bootloader command (`0x08`) enters the RP2040 USB boot
  ROM from either image after that image has been flashed once.

No-hardware software verification:

```sh
python3 tools/verify_lime_firmware.py
```

Live unified-image check after flashing the jig RP2040:

```sh
python3 tools/lime_analog_probe.py test-info
```

The expected response is:

```text
LIMEJ1 1.0
```

Standalone build rule:

- Use the Raspberry Pi-managed Pico SDK/toolchain path on CM5.
- Do not download Pico SDK during `debian/rules build`.
- If Raspberry Pi OS does not provide a suitable SDK package, use the internal
  `pico-sdk` source package from this project.

Example local build shape after SDK/toolchain packages are installed:

```sh
cmake -S . -B build -G Ninja \
  -DPICO_BOARD=pico \
  -DPICO_SDK_PATH="${PICO_SDK_PATH}" \
  -DLIME_DUT_POWER_CONTROL_ENABLE=1 \
  -DLIME_INA236_ENABLE=1

cmake --build build
```

Build the package-supported image:

```sh
cmake --build build --target limejig_unified
python3 tools/verify_lime_firmware.py --build-dir build --require-artifacts --artifact-target unified
```

Build real LimeJig board-control artifacts without flashing:

```sh
tools/cm5/build-rp2040-firmware.sh --profile limejig-board
```

That profile sets both real-board gates. Flash it through the CM5-controlled
path with `--flash-via-cm5`; the script releases GPIO23 before reboot and
verifies U9 is OFF plus the INA236 identity afterward.

The rest of this file is the upstream `pico-dirtyJtag` README retained for
build and JTAG usage context.

# PICO-DIRTYJTAG

This code allows the Pico to become a JTAG cable.  It uses the PIO unit to produce and capture the JTAG signals.  This is a port of the excellent [DirtyJtag project](https://github.com/jeanthom/DirtyJTAG)

An additional feature provides a bridge to an external UART.  This is often useful when the target provides debugging output or a console over a UART.

## Pinout

![Pinout image](doc/detailed_pinout.png)


| Pin name | GPIO   | Pico Pin Number |
|:---------|:-------| -          |
| TDI      | GPIO16 | 21         |
| TDO      | GPIO17 | 22         |
| TCK      | GPIO18 | 24         |
| TMS      | GPIO19 | 25         |
| RST      | GPIO20 | 26         |
| TRST     | GPIO21 | 27         |
| DBG TX   | GPIO12 | 16         |
| DBG RX   | GPIO13 | 17         |


## Configuration

Other configurations and RP2040 boards are supported.  

In `dirtyJtagConfig.h`, select the board you want to use, or define a new one.

``` C
#define BOARD_TYPE BOARD_PICO
//#define BOARD_TYPE BOARD_ADAFRUIT_ITSY
//#define BOARD_TYPE BOARD_SPOKE_RP2040
//#define BOARD_TYPE BOARD_WERKZEUG
//#define BOARD_TYPE BOARD_QMTECH_RP2040_DAUGHTERBOARD
//#define BOARD_TYPE BOARD_RP2040_ZERO
```

The following values control where the code expects to find functionality.  Of course, not all pins can can be used for all functions.  Take care, especially with the UART pins, to ensure compatibility.

``` C
#define PIN_TDI 16 
#define PIN_TDO 17
#define PIN_TCK 18
#define PIN_TMS 19
#define PIN_RST 20
#define PIN_TRST 21

#define LED_INVERTED   0
#define PIN_LED_TX     25
#define PIN_LED_ERROR  25
#define PIN_LED_RX     25

#define CDC_UART_INTF_COUNT 2
#define PIN_UART0 uart0
#define PIN_UART0_TX    12
#define PIN_UART0_RX    13
#define PIN_UART1 uart1
#define PIN_UART1_TX    4
#define PIN_UART1_RX    5
```

If the CDC to UART bridge is not required, or interfers in any way, it can be disabled by setting `CDC_UART_INTF_COUNT` to 0

``` C
#define CDC_UART_INTF_COUNT  0
```
You can define 1 or 2 bridges by setting `CDC_UART_INTF_COUNT` appropriately
``` C
#define CDC_UART_INTF_COUNT 2
```
See the `dirtyJtagConfig.h` file for these and other configuration options.

## Building pico-dirtyJtag

### Nix

Run `nix build .#<target>` or `nix build .#<target>.flash`, where target is one of:

- default
- rpi-pico
- adafruit-itsy
- adafruit-kb2040
- spoke-rp2040
- machdyne-werkzeug
- qmtech-rp2040-daughterboard
- waveshare-rp2040-zero

The `flash` output will produce a flash script that runs `picotool`.

Note that `nix develop` will drop you into a devshell.

### The old fashioned way

Follow [the instructions](https://github.com/raspberrypi/pico-sdk) for installing the official Raspberry Pi Pico SDK, then clone this repository and use the following commands:

```
mkdir -p build
cd build
cmake ..
make
```

If everything succeeds you should have a `dirtyJtag.uf2` file that you can directly upload to the Pi Pico.

## JTAG Usage

Once the board is running `pico-dirtyJtag` and connected to your host you will see a new USB device

```
$ lsusb
...
Bus 003 Device 112: ID 1209:c0ca Generic Jean THOMAS DirtyJTAG
...
```

You can connect to JTAG functionality using `UrJTAG`, `openFPGALoader` or other JTAG tools.  Depending on how your system is set up, you may have to run these commands as root.

For example, using `openFPGALoader`, the following command will connect to the Pico and read the IDCODE from the attached device:

```
> sudo openFPGALoader --cable dirtyJtag --detect
Jtag frequency : requested 6000000Hz -> real 6000000Hz
index 0:
	idcode 0x1112043
	manufacturer lattice
	family ECP5
	model  LFE5UM-45
	irlength 8
```

`UrTag` use is similar:

```
$ sudo jtag

UrJTAG 2021.03 #d9a2943f
Copyright (C) 2002, 2003 ETC s.r.o.
Copyright (C) 2007, 2008, 2009 Kolja Waschk and the respective authors

UrJTAG is free software, covered by the GNU General Public License, and you are
welcome to change it and/or distribute copies of it under certain conditions.
There is absolutely no warranty for UrJTAG.

warning: UrJTAG may damage your hardware!
Type "quit" to exit, "help" for help.

jtag> cable dirtyjtag
jtag> detect
IR length: 8
Chain length: 1
Device Id: 01000001000100010010000001000011 (0x41112043)
  Manufacturer: Lattice Semiconductors (0x043)
  Part(0):      LFE5U-45F-CABGA256 (0x1112)
  Stepping:     0
  Filename:     /usr/local/share/urjtag/lattice/lfe5u-45f-cabga256/lfe5u-45f-cabga256
jtag> 
```

## Debug UART

Once connected, a new port appears as an additional USB interface.  This port can be opened from a terminal emulation program or by custom code.

```
$ ls -la /dev/tty*
...
crw-rw---- 1 root  dialout 166,  0 May 28 08:25 /dev/ttyACM0
...
```
