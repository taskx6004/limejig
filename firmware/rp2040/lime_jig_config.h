/*
 * LimeSDR Mini / LimeUSB Mini jig local configuration.
 *
 * V0 uses the Pico/DirtyJTAG-compatible RP2040 pinout for JTAG and adds a
 * small board-control layer around the actual V0 jig hardware. The larger
 * analog rail-signature AFE remains disabled until that future PCBA exists.
 */

#ifndef LIME_JIG_CONFIG_H
#define LIME_JIG_CONFIG_H

#define LIME_ANALOG_FW_MAJOR 0u
#define LIME_ANALOG_FW_MINOR 7u

#define LIME_GPIO_UNUSED 255u

/*
 * Test firmware builds keep the DirtyJTAG USB identity but expose an extra
 * private software-verification command so a flashed Pico can prove that it is
 * running the test image, not the production image.
 */
#ifndef LIME_JIG_TEST_BUILD
#define LIME_JIG_TEST_BUILD 0
#endif

/*
 * This flag enables the private QSPI implementation. Production sets it as
 * part of the unified image; the legacy service-only target remains available
 * for source-tree recovery work. Neither may expose generic host-driven JTAG.
 */
#ifndef LIME_JIG_QSPI_SERVICE_BUILD
#define LIME_JIG_QSPI_SERVICE_BUILD 0
#endif

/*
 * The production LimeJig image combines the non-driving test/control surface
 * with the internally guarded QSPI service.  It never enables the generic
 * DirtyJTAG transfer surface; QSPI access remains limited to the private
 * command handler and its VTREF/identity/power guards.
 */
#ifndef LIME_JIG_UNIFIED_BUILD
#define LIME_JIG_UNIFIED_BUILD 0
#endif

#define LIME_UNIFIED_FW_MAJOR 1u
#define LIME_UNIFIED_FW_MINOR 0u

#define LIME_QSPI_FW_MAJOR 0u
#define LIME_QSPI_FW_MINOR 2u

/*
 * Destructive erase is reachable only through the private QSPI command and its
 * explicit host token, then only after the runtime power, VTREF, FPGA identity,
 * flash identity, and protection checks pass.
 */
#ifndef LIME_QSPI_ENABLE_DESTRUCTIVE_ERASE
#define LIME_QSPI_ENABLE_DESTRUCTIVE_ERASE 1
#endif

/*
 * V0 hardware pin map from hardware/kicad/limejig.kicad_sch.
 * These are available to a V0 board-control module without changing the
 * DirtyJTAG USB identity or JTAG command behavior.
 */
#define LIME_JIG_HW_V0 1u

#define LIME_V0_I2C_SDA_PIN 4u
#define LIME_V0_I2C_SCL_PIN 5u
#define LIME_V0_INA236_ALERT_PIN 6u

/* U10 is the CM5 USB-peripheral VBUS eFuse. EN is driven by CM5 VBUS_EN. */
#define LIME_V0_USB_PERIPH_FAULT_PIN 7u

/* U9 is the DUT 5 V eFuse/load-switch path. */
#define LIME_V0_DUT_5V_EN_PIN 9u
#define LIME_V0_DUT_5V_ENABLE_LEVEL 1u
#define LIME_V0_DUT_5V_FAULT_PIN 10u

/* Pico/DirtyJTAG-compatible JTAG pins. */
#define LIME_V0_JTAG_TDI_PIN 16u
#define LIME_V0_JTAG_TDO_PIN 17u
#define LIME_V0_JTAG_TCK_PIN 18u
#define LIME_V0_JTAG_TMS_PIN 19u

/* U11 active-low output enable. Pull-up disables translator at reset. */
#define LIME_V0_JTAG_OE_N_PIN 20u
#define LIME_V0_JTAG_ENABLE_LEVEL 0u
#define LIME_V0_JTAG_DISABLE_LEVEL 1u

/* VTREF divider into RP2040 ADC0. */
#define LIME_V0_VTREF_ADC_PIN 26u
#define LIME_V0_VTREF_ADC_CHANNEL 0u

/*
 * U5 USB mux SEL is not RP2040-driven in V0. It is pulled high by hardware and
 * optionally overridden by CM5 GPIO22 through R18.
 */
#define LIME_V0_USB_MUX_SEL_RP2040_PIN LIME_GPIO_UNUSED

/*
 * Set to 1 only after the PCBA pin map below has been reviewed against the
 * schematic. With the default value, analog commands report capability and
 * stay in a non-driving safe state.
 */
#ifndef LIME_ANALOG_ENABLE
#define LIME_ANALOG_ENABLE 0
#endif

/*
 * DUT 5 V power-cycle control is a separate V0 board-control feature, not part
 * of the deferred analog rail-signature AFE. Keep it off for the current Pico
 * CM5-IO package-test profile; enable it only for real LimeJig PCB firmware
 * after the U9 EN/FAULT path has passed bring-up.
 */
#ifndef LIME_DUT_POWER_CONTROL_ENABLE
#define LIME_DUT_POWER_CONTROL_ENABLE 0
#endif

/*
 * INA236 telemetry is enabled only for the real LimeJig board profile.  The
 * temporary Pico/CM5-IO profile leaves GPIO4/GPIO5 untouched and advertises no
 * current-monitor capability.
 */
#ifndef LIME_INA236_ENABLE
#define LIME_INA236_ENABLE 0
#endif

/*
 * Fixed-current source hardware gate. This is the board-level source disable
 * required by the PCBA handoff; it must default to the non-injecting state.
 */
#define LIME_ANALOG_SOURCE_EN_PIN LIME_GPIO_UNUSED
#define LIME_ANALOG_SOURCE_ENABLE_LEVEL 1u

/* Pre-power TMUX1309ABQBR 4:1 LDO return/sense mux. */
#define LIME_ANALOG_LDO_MUX_EN_PIN LIME_GPIO_UNUSED
#define LIME_ANALOG_LDO_MUX_DISABLE_LEVEL 0u
#define LIME_ANALOG_LDO_MUX_A0_PIN LIME_GPIO_UNUSED
#define LIME_ANALOG_LDO_MUX_A1_PIN LIME_GPIO_UNUSED

/* Powered-rail TMUX1308ABQBR 8:1 monitor mux. */
#define LIME_ANALOG_RAIL_MUX_EN_PIN LIME_GPIO_UNUSED
#define LIME_ANALOG_RAIL_MUX_DISABLE_LEVEL 0u
#define LIME_ANALOG_RAIL_MUX_A0_PIN LIME_GPIO_UNUSED
#define LIME_ANALOG_RAIL_MUX_A1_PIN LIME_GPIO_UNUSED
#define LIME_ANALOG_RAIL_MUX_A2_PIN LIME_GPIO_UNUSED

/*
 * ADC mode isolation between diode/pre-power and powered-voltage paths.
 * The enable pin must default open/off so the two analog paths are not tied
 * together at reset or during firmware boot.
 */
#define LIME_ANALOG_ADC_MODE_EN_PIN LIME_GPIO_UNUSED
#define LIME_ANALOG_ADC_MODE_DISABLE_LEVEL 0u
#define LIME_ANALOG_ADC_MODE_SEL_PIN LIME_GPIO_UNUSED
#define LIME_ANALOG_ADC_MODE_DIODE_LEVEL 0u
#define LIME_ANALOG_ADC_MODE_POWERED_LEVEL 1u

/* MCP3561R ADC control pins. SPI wiring is added with the ADC driver. */
#define LIME_ANALOG_ADC_CS_PIN LIME_GPIO_UNUSED
#define LIME_ANALOG_ADC_DRDY_PIN LIME_GPIO_UNUSED

#endif
