#!/usr/bin/env python3
"""Software verification gate for LimeJig RP2040 firmware sources.

This check intentionally does not need a connected Pico. It verifies the
source-level contract for the production and test firmware profiles, plus
optional build artifacts when a Pico SDK build directory is supplied.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path


EXPECTED_TEST_RESPONSE = "LIMET1 0.7"
EXPECTED_PRODUCTION_RESPONSE = "LIMET0 0.7"
EXPECTED_QSPI_SERVICE_RESPONSE = "LIMEQ1 0.2"
EXPECTED_UNIFIED_RESPONSE = "LIMEJ1 1.0"
EXPECTED_ANALOG_INFO = "LIMEA0"
EXPECTED_DIRTYJTAG_INFO = "DJTAG2"
EXPECTED_SAFE_PACKET = bytes(
    [
        ord("L"),
        ord("A"),
        0x00,  # analog protocol version
        0x00,  # firmware major
        0x07,  # firmware minor
        0x01,  # unconfigured
        0x00,
        0x80,  # guarded reset remains available in the safe Pico profile
        0x04,  # LDO channels
        0x08,  # rail channels
        0x01,  # analog_probe_init() has run
        0x00,
    ]
)


class Verifier:
    def __init__(self, root: Path) -> None:
        self.root = root
        self.failures: list[str] = []
        self.passes: list[str] = []

    def read(self, relative: str) -> str:
        return (self.root / relative).read_text(encoding="utf-8")

    def pass_(self, message: str) -> None:
        self.passes.append(message)

    def fail(self, message: str) -> None:
        self.failures.append(message)

    def require_contains(self, relative: str, needle: str, message: str) -> None:
        text = self.read(relative)
        if needle in text:
            self.pass_(message)
        else:
            self.fail(f"{relative}: missing {needle!r}")

    def require_regex(self, relative: str, pattern: str, message: str) -> None:
        text = self.read(relative)
        if re.search(pattern, text, flags=re.MULTILINE | re.DOTALL):
            self.pass_(message)
        else:
            self.fail(f"{relative}: pattern not found: {pattern}")

    def require_define(self, relative: str, name: str, value: str) -> None:
        text = self.read(relative)
        pattern = rf"^\s*#define\s+{re.escape(name)}\s+{re.escape(value)}\b"
        if re.search(pattern, text, flags=re.MULTILINE):
            self.pass_(f"{name} is {value}")
        else:
            self.fail(f"{relative}: expected '#define {name} {value}'")

    def verify_sources(self) -> None:
        self.require_regex(
            "CMakeLists.txt",
            r"add_limejig_dirtyjtag_target\s*\(\s*dirtyJtag\s+\"dirtyJtag\"\s+0\s+0\s+0\s+FALSE\s*\)",
            "production CMake target is present",
        )
        self.require_regex(
            "CMakeLists.txt",
            r"add_limejig_dirtyjtag_target\s*\(\s*dirtyJtag_test\s+\"dirtyJtag-test\"\s+1\s+0\s+0\s+TRUE\s*\)",
            "test CMake target is present and excluded from default build",
        )
        self.require_regex(
            "CMakeLists.txt",
            r"add_limejig_dirtyjtag_target\s*\(\s*dirtyJtag_qspi_service\s+\"dirtyJtag-qspi-service\"\s+0\s+1\s+0\s+TRUE\s*\)",
            "QSPI service CMake target is present and excluded from default build",
        )
        self.require_regex(
            "CMakeLists.txt",
            r"add_limejig_dirtyjtag_target\s*\(\s*limejig_unified\s+\"limejig-unified\"\s+1\s+1\s+1\s+TRUE\s*\)",
            "unified production CMake target is present and excluded from the generic build",
        )
        self.require_contains(
            "CMakeLists.txt",
            "LIME_JIG_TEST_BUILD=${test_build}",
            "test profile macro is wired through CMake",
        )
        self.require_contains(
            "CMakeLists.txt",
            "LIME_JIG_QSPI_SERVICE_BUILD=${qspi_service_build}",
            "QSPI service profile macro is wired through CMake",
        )
        self.require_contains(
            "CMakeLists.txt",
            "LIME_JIG_UNIFIED_BUILD=${unified_build}",
            "unified profile macro is wired through CMake",
        )
        self.require_contains(
            "CMakeLists.txt",
            "LIME_DUT_POWER_CONTROL_ENABLE=${LIME_DUT_POWER_CONTROL_ENABLE_VALUE}",
            "DUT power-control profile macro is wired through CMake",
        )
        self.require_contains(
            "CMakeLists.txt",
            "LIME_INA236_ENABLE=${LIME_INA236_ENABLE_VALUE}",
            "INA236 profile macro is wired through CMake",
        )
        self.require_contains(
            "CMakeLists.txt",
            "hardware_i2c",
            "firmware links the RP2040 I2C peripheral library",
        )
        self.require_contains(
            "CMakeLists.txt",
            "hardware_adc",
            "firmware links the RP2040 ADC peripheral library for DUT VTREF guarding",
        )
        self.require_contains(
            "CMakeLists.txt",
            "hardware_watchdog",
            "firmware links the watchdog reset library",
        )

        self.require_contains(
            "dirtyJtagConfig.h",
            '#include "lime_jig_config.h"',
            "board config imports LimeJig profile macros",
        )
        self.require_regex(
            "dirtyJtagConfig.h",
            r"#if\s+LIME_JIG_TEST_BUILD\s*\|\|\s*LIME_JIG_QSPI_SERVICE_BUILD\s*\|\|\s*LIME_INA236_ENABLE\s*\n#define\s+CDC_UART_INTF_COUNT\s+0",
            "restricted and INA236 profiles disable conflicting CDC UART pins",
        )
        self.require_regex(
            "dirtyJtag.c",
            r"#if\s+!LIME_JIG_TEST_BUILD\s*&&\s*!LIME_JIG_QSPI_SERVICE_BUILD\s*\n\s*djtag_init\(\);",
            "test and QSPI service profiles skip generic DirtyJTAG initialization",
        )

        self.require_define("lime_jig_config.h", "LIME_JIG_TEST_BUILD", "0")
        self.require_define("lime_jig_config.h", "LIME_JIG_QSPI_SERVICE_BUILD", "0")
        self.require_define("lime_jig_config.h", "LIME_JIG_UNIFIED_BUILD", "0")
        self.require_define("lime_jig_config.h", "LIME_UNIFIED_FW_MAJOR", "1u")
        self.require_define("lime_jig_config.h", "LIME_UNIFIED_FW_MINOR", "0u")
        self.require_define("lime_jig_config.h", "LIME_QSPI_ENABLE_DESTRUCTIVE_ERASE", "1")
        self.require_define("lime_jig_config.h", "LIME_ANALOG_ENABLE", "0")
        self.require_define("lime_jig_config.h", "LIME_ANALOG_FW_MAJOR", "0u")
        self.require_define("lime_jig_config.h", "LIME_ANALOG_FW_MINOR", "7u")
        self.require_define("lime_jig_config.h", "LIME_QSPI_FW_MAJOR", "0u")
        self.require_define("lime_jig_config.h", "LIME_QSPI_FW_MINOR", "2u")
        self.require_define("lime_jig_config.h", "LIME_V0_DUT_5V_EN_PIN", "9u")
        self.require_define("lime_jig_config.h", "LIME_V0_DUT_5V_FAULT_PIN", "10u")
        self.require_define("lime_jig_config.h", "LIME_V0_I2C_SDA_PIN", "4u")
        self.require_define("lime_jig_config.h", "LIME_V0_I2C_SCL_PIN", "5u")
        self.require_define("lime_jig_config.h", "LIME_V0_INA236_ALERT_PIN", "6u")
        self.require_define("lime_jig_config.h", "LIME_V0_USB_PERIPH_FAULT_PIN", "7u")
        self.require_define("lime_jig_config.h", "LIME_V0_JTAG_OE_N_PIN", "20u")

        self.require_regex(
            "cmd.c",
            r"CMD_LIME_TEST_INFO\s*=\s*0x0C",
            "private test-info command opcode is 0x0c",
        )
        self.require_regex(
            "cmd.c",
            r"CMD_LIME_QSPI_SERVICE\s*=\s*0x0D",
            "private QSPI service command opcode is 0x0d",
        )
        self.require_regex(
            "cmd.c",
            r"CMD_LIME_DUT_POWER\s*=\s*0x0E",
            "private board-control command opcode is 0x0e",
        )
        self.require_regex(
            "cmd.c",
            r"CMD_LIME_BOARD_RESET\s*=\s*0x0F",
            "guarded normal-reset command opcode is 0x0f",
        )
        self.require_contains(
            "cmd.c",
            f'"{EXPECTED_TEST_RESPONSE}\\n"',
            "test build reports LIMET1",
        )
        self.require_contains(
            "cmd.c",
            f'"{EXPECTED_PRODUCTION_RESPONSE}\\n"',
            "production build reports LIMET0",
        )
        self.require_contains(
            "cmd.c",
            f'"{EXPECTED_QSPI_SERVICE_RESPONSE}\\n"',
            "QSPI service build reports LIMEQ1",
        )
        self.require_contains(
            "cmd.c",
            f'"{EXPECTED_UNIFIED_RESPONSE}\\n"',
            "unified production build reports LIMEJ1",
        )
        self.require_contains(
            "cmd.c",
            "static bool lime_profile_allows_command",
            "restricted profiles have a command allowlist",
        )
        self.require_regex(
            "cmd.c",
            r"if\s*\(!lime_profile_allows_command\(\*commands\)\)\s*\{\s*return\s+0;\s*\}",
            "command handler rejects non-allowlisted restricted-profile commands",
        )
        self.require_contains(
            "dirtyJtag.c",
            "All TinyUSB calls stay on core 0.",
            "multicore command responses are handed back to the TinyUSB owner",
        )
        self.require_contains(
            "dirtyJtag.c",
            "tud_vendor_write_available() < count",
            "core 0 waits for vendor endpoint capacity before publishing a response",
        )
        self.require_regex(
            "cmd.c",
            r"case\s+CMD_GOTOBOOTLOADER:.*return\s+true;",
            "test profile allows the bootloader command",
        )
        self.require_contains(
            "cmd.c",
            "reset_usb_boot(0, 0);",
            "bootloader command enters RP2040 USB boot ROM",
        )
        self.require_contains(
            "cmd.c",
            "case CMD_LIME_QSPI_SERVICE:",
            "command handler dispatches QSPI service command",
        )
        self.require_contains(
            "cmd.c",
            'static const char token[] = "LBR1";',
            "normal RP2040 reset requires the board-reset guard token",
        )
        self.require_contains(
            "cmd.c",
            "watchdog_reboot(0, 0, 100);",
            "normal RP2040 reset exercises the boot-ROM QSPI_SS sample path",
        )

        self.require_contains(
            "qspi_service.c",
            "LIME_QSPI_EXPECTED_ECP5_IDCODE",
            "QSPI service records the accepted ECP5 IDCODE gate",
        )
        self.require_contains(
            "qspi_service.c",
            "LIME_QSPI_EXPECTED_W25Q128",
            "QSPI service records the expected W25Q128 JEDEC gate",
        )
        self.require_contains(
            "qspi_service.c",
            "qspi_vtref_ready",
            "QSPI service measures DUT VTREF before enabling the JTAG translator",
        )
        self.require_regex(
            "qspi_service.c",
            r"qspi_runtime_guards_ready\s*\([^)]*\)\s*\{\s*return\s+analog_probe_qspi_power_ready\(\)\s*&&\s*qspi_vtref_ready\(\);\s*\}",
            "QSPI drive requires healthy 5 V telemetry and valid DUT VTREF",
        )
        self.require_contains(
            "analog_probe.c",
            "bool analog_probe_qspi_power_ready(void)",
            "board-control layer exposes a fresh powered-state guard to QSPI",
        )
        self.require_contains(
            "qspi_service.c",
            "LIME_QSPI_PROGRAM_TIMEOUT_MS",
            "QSPI programming has a bounded inactivity timeout",
        )
        self.require_regex(
            "qspi_service.c",
            r"qspi_service_task.*qspi_program_timed_out\s*=\s*true;.*qspi_program_timeout_closeout\(\);",
            "QSPI inactivity timeout closes the programming session and disables U11",
        )
        self.require_regex(
            "qspi_service.c",
            r"qspi_program_timeout_closeout.*qspi_program_active\s*=\s*false;.*qspi_set_translator\(false\);",
            "cross-core QSPI timeout drops U11 without racing the PIO TAP",
        )
        self.require_regex(
            "qspi_service.c",
            r"address\s*!=\s*qspi_program_next_address.*address\s*\+\s*len\s*>\s*qspi_program_expected_size",
            "QSPI programming enforces contiguous bounded writes",
        )
        self.require_regex(
            "qspi_service.c",
            r"completed\s*!=\s*expected.*LQ prog incomplete",
            "QSPI completion requires the declared image length",
        )
        self.require_regex(
            "cmd.c",
            r"case\s+CMD_LIME_ANALOG_SAFE:.*qspi_service_force_safe\(jtag\);",
            "safe-state command force-closes any QSPI session",
        )
        self.require_contains(
            "qspi_service.c",
            "qspi_vtref_diagnostic",
            "QSPI service exposes a non-driving passive VTREF path diagnostic",
        )
        self.require_regex(
            "qspi_service.c",
            r"qspi_vtref_diagnostic.*qspi_set_translator\(false\).*gpio_set_pulls",
            "VTREF path diagnostic disables U11 before applying weak pad pulls",
        )
        self.require_contains(
            "qspi_service.c",
            "LIME_QSPI_FLAG_ERASE_GUARDED",
            "QSPI service keeps destructive erase guarded",
        )
        self.require_contains(
            "qspi_service.c",
            "qspi_erase_chip",
            "QSPI service implements the destructive erase handler",
        )
        self.require_regex(
            "qspi_service.c",
            r"qspi_erase_chip.*if\s*\(!qspi_runtime_guards_ready\(\)\).*LQ erase blocked power",
            "QSPI erase rechecks power immediately before enabling U11",
        )
        self.require_contains(
            "qspi_service.c",
            "qspi_verify_blank_sample",
            "QSPI erase verifies sampled blank flash after chip erase",
        )
        self.require_contains(
            "qspi_service.c",
            "0xC7u",
            "QSPI erase issues the chip erase opcode",
        )
        self.require_contains(
            "qspi_service.c",
            "LQ erase done",
            "QSPI erase reports explicit completion",
        )
        self.require_contains(
            "qspi_service.h",
            "LIME_QSPI_SUB_PROGRAM_CHUNK",
            "QSPI service exposes a guarded program chunk subcommand",
        )
        self.require_contains(
            "qspi_service.c",
            "qspi_program_chunk",
            "QSPI service implements page-program chunks",
        )
        self.require_contains(
            "qspi_service.c",
            "0x02u",
            "QSPI program issues the page-program opcode",
        )
        self.require_contains(
            "qspi_service.c",
            "qspi_flash_read(jtag, address, verify, len)",
            "QSPI program verifies each programmed chunk by readback",
        )

        self.require_regex(
            "analog_probe.c",
            r"#if\s+!LIME_ANALOG_ENABLE\s+caps\s*=\s*0\s*;",
            "analog capabilities are suppressed when analog hardware is disabled",
        )
        self.require_contains(
            "analog_probe.c",
            'write_ascii(buffer, max_len, "LIMEA0\\n")',
            "unconfigured analog info response is LIMEA0",
        )
        self.require_regex(
            "analog_probe.c",
            r"void\s+analog_probe_init\s*\([^)]*\)\s*\{.*put_dut_power\(false\);.*ina236_init\(\);",
            "firmware boots with DUT 5 V off before initializing telemetry",
        )
        self.require_regex(
            "analog_probe.c",
            r"void\s+analog_probe_task\s*\([^)]*\)\s*\{.*dut_power_fault_asserted\(\).*dut_power_fault_latched\s*=\s*true;.*put_dut_power\(false\);",
            "runtime U9 fault monitoring latches the event and forces DUT 5 V off",
        )
        self.require_contains(
            "dirtyJtag.c",
            "analog_probe_task();",
            "USB/main loop continuously services the DUT power fail-off task",
        )
        self.require_contains(
            "analog_probe.c",
            'memcmp(payload + 2u, "LPA1", DUT_POWER_TOKEN_LEN)',
            "DUT 5 V arm requires the dedicated guard token",
        )
        self.require_contains(
            "analog_probe.c",
            "LIME_BOARD_SUB_INA_SAMPLE",
            "board-control protocol exposes INA236 samples",
        )
        self.require_contains(
            "analog_probe.c",
            "LIME_BOARD_SUB_INA_DRAIN",
            "board-control protocol exposes buffered INA236 drain",
        )
        self.require_contains(
            "analog_probe.c",
            "#define INA_DRAIN_MAX_RECORDS 2u",
            "buffered drain avoids an ambiguous 64-byte full endpoint packet",
        )
        self.require_contains(
            "analog_probe.c",
            "ina236_task(dut_power_enabled);",
            "USB/main core continuously services the INA236 producer",
        )
        self.require_contains(
            "analog_probe.c",
            "ina236_read_latest(&record, &stream)",
            "single-sample command returns the cached INA236 record",
        )
        self.require_contains(
            "analog_probe.c",
            "LIME_V0_USB_PERIPH_FAULT_PIN",
            "board status reads the CM5 USB-peripheral eFuse fault",
        )
        self.require_contains(
            "ina236.c",
            "#define INA236_CONFIGURATION 0x4527u",
            "INA236 conversion and averaging configuration is fixed",
        )
        self.require_contains(
            "ina236.c",
            "#define INA236_CALIBRATION 0x1400u",
            "INA236 calibration matches the 20 milliohm shunt",
        )
        self.require_contains(
            "ina236.c",
            "#define INA236_EXPECTED_MANUFACTURER_ID 0x5449u",
            "INA236 identity is verified before telemetry use",
        )
        self.require_contains(
            "ina236.c",
            "#define INA236_RING_CAPACITY 4096u",
            "INA236 producer retains a bounded command-blackout history",
        )
        self.require_contains(
            "ina236.c",
            "critical_section_enter_blocking(&telemetry_lock);",
            "INA236 cache and ring publication is cross-core guarded",
        )

        self.require_contains(
            "tools/lime_analog_probe.py",
            '"test-info"',
            "live USB probe exposes test-info command",
        )
        self.require_contains(
            "tools/lime_analog_probe.py",
            "return os.open(DEVICE_LOCK_PATH, os.O_RDONLY)",
            "RP2040 USB lock avoids protected-regular O_CREAT denial across users",
        )
        self.require_contains(
            "tools/lime_analog_probe.py",
            "discard_stale_responses(dev)",
            "short-lived CLI commands resynchronize the untagged vendor endpoint",
        )
        self.require_contains(
            "led.c",
            "gpio_put(LedTxPin, LedInverted ^ state)",
            "TX LED helper writes the configured TX pin",
        )
        self.require_contains(
            "tools/lime_analog_probe.py",
            "CMD_LIME_TEST_INFO = 0x0C",
            "live USB probe uses opcode 0x0c",
        )
        self.require_contains(
            "tools/lime_analog_probe.py",
            '"bootloader"',
            "live USB probe exposes bootloader command",
        )
        self.require_contains(
            "tools/lime_analog_probe.py",
            '"ina-drain"',
            "live USB probe exposes buffered current drain",
        )
        self.require_contains(
            "tools/lime_analog_probe.py",
            '"qspi-detect"',
            "live USB probe exposes QSPI detect command",
        )
        self.require_contains(
            "tools/lime_analog_probe.py",
            '"qspi-vtref-diag"',
            "live USB probe exposes the passive VTREF diagnostic command",
        )
        self.require_contains(
            "tools/lime_analog_probe.py",
            '"qspi-program"',
            "live USB probe exposes QSPI program command",
        )
        self.require_contains(
            "tools/lime_analog_probe.py",
            "len(data).to_bytes(4, \"big\")",
            "QSPI program begin declares the complete image length",
        )
        self.require_contains(
            "tools/lime_analog_probe.py",
            '"LQ prog end"',
            "QSPI host accepts only an explicit completed-length closeout",
        )
        self.require_contains(
            "tools/lime_analog_probe.py",
            "qspi_current_sample phase=",
            "QSPI owner streams INA236 samples during page programming",
        )
        self.require_contains(
            "tools/lime_analog_probe.py",
            "minimum_powered_current_ma=minimum_powered_current_ma",
            "QSPI current stream retains the powered-current guard",
        )
        self.require_contains(
            "tools/lime_analog_probe.py",
            "CMD_LIME_QSPI_SERVICE = 0x0D",
            "live USB probe uses opcode 0x0d",
        )
        self.require_contains(
            "tools/lime_analog_probe.py",
            '"dut-power-cycle"',
            "live USB probe exposes guarded DUT power-cycle command",
        )
        self.require_contains(
            "tools/lime_analog_probe.py",
            "CMD_LIME_DUT_POWER = 0x0E",
            "live USB probe uses opcode 0x0e",
        )
        self.require_contains(
            "tools/lime_analog_probe.py",
            '"current-profile"',
            "live USB probe exposes sampled current profiling",
        )
        self.require_contains(
            "tools/lime_analog_probe.py",
            '"power-on"',
            "live USB probe exposes guarded persistent DUT power control",
        )
        self.require_contains(
            "tools/lime_analog_probe.py",
            "CMD_LIME_BOARD_RESET = 0x0F",
            "live USB probe exposes the guarded normal reset path",
        )
        self.require_contains(
            "analog_probe.c",
            "LIME_DUT_POWER_CONTROL_ENABLE",
            "DUT power-cycle control is compile-time gated",
        )
        self.require_contains(
            "README.md",
            "limejig_unified",
            "README documents the unified production firmware target",
        )

    def verify_artifacts(self, build_dir: Path, require_artifacts: bool, artifact_target: str) -> None:
        target_names = {
            "unified": ["limejig_unified"],
            "safe": ["dirtyJtag_test"],
            "jtag": ["dirtyJtag"],
            "qspi-service": ["dirtyJtag_qspi_service"],
            "both": ["dirtyJtag", "dirtyJtag_test"],
            "all": ["limejig_unified", "dirtyJtag", "dirtyJtag_test", "dirtyJtag_qspi_service"],
        }[artifact_target]
        expected = []
        for target_name in target_names:
            expected.extend([build_dir / f"{target_name}.uf2", build_dir / f"{target_name}.elf"])
        missing = [path for path in expected if not path.exists()]
        if missing and require_artifacts:
            for path in missing:
                self.fail(f"missing build artifact: {path}")
            return
        if missing:
            for path in missing:
                print(f"WARN missing optional build artifact: {path}")
            return
        for path in expected:
            if path.stat().st_size <= 0:
                self.fail(f"empty build artifact: {path}")
            else:
                self.pass_(f"artifact present: {path}")

    def report(self) -> int:
        for item in self.passes:
            print(f"PASS {item}")
        print(f"PASS expected CMD_INFO response: {EXPECTED_DIRTYJTAG_INFO}")
        print(f"PASS expected analog info response: {EXPECTED_ANALOG_INFO}")
        print(f"PASS expected production test-info response: {EXPECTED_PRODUCTION_RESPONSE}")
        print(f"PASS expected test test-info response: {EXPECTED_TEST_RESPONSE}")
        print(f"PASS expected QSPI service test-info response: {EXPECTED_QSPI_SERVICE_RESPONSE}")
        print(f"PASS expected unified test-info response: {EXPECTED_UNIFIED_RESPONSE}")
        print(f"PASS expected safe/status packet: {EXPECTED_SAFE_PACKET.hex()}")
        if self.failures:
            for item in self.failures:
                print(f"FAIL {item}", file=sys.stderr)
            return 1
        return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--root",
        type=Path,
        default=Path(__file__).resolve().parents[1],
        help="firmware/rp2040 source root",
    )
    parser.add_argument(
        "--build-dir",
        type=Path,
        help="optional CMake build directory to check for RP2040 artifacts",
    )
    parser.add_argument(
        "--require-artifacts",
        action="store_true",
        help="fail if --build-dir does not contain the requested UF2/ELF artifacts",
    )
    parser.add_argument(
        "--artifact-target",
        choices=("unified", "safe", "jtag", "qspi-service", "both", "all"),
        default="unified",
        help="artifact set to check when --build-dir is supplied",
    )
    args = parser.parse_args()

    root = args.root.resolve()
    verifier = Verifier(root)
    verifier.verify_sources()
    if args.build_dir:
        verifier.verify_artifacts(args.build_dir.resolve(), args.require_artifacts, args.artifact_target)
    elif args.require_artifacts:
        verifier.fail("--require-artifacts needs --build-dir")
    return verifier.report()


if __name__ == "__main__":
    sys.exit(main())
