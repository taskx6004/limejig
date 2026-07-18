#!/usr/bin/env python3
"""Exercise Lime jig private analog commands on the DirtyJTAG vendor endpoint."""

from __future__ import annotations

import argparse
import fcntl
import hashlib
import os
import sys
import time
from pathlib import Path

import usb.core
import usb.util


VID = 0x1209
PID = 0xC0CA
EP_OUT = 0x01
EP_IN = 0x82
DEVICE_LOCK_PATH = Path("/tmp/limejig-rp2040-usb.lock")
STALE_RESPONSE_DRAIN_TIMEOUT_MS = 25
STALE_RESPONSE_DRAIN_LIMIT = 8

CMD_STOP = 0x00
CMD_GOTOBOOTLOADER = 0x08
CMD_ANALOG_INFO = 0x09
CMD_ANALOG_SAFE = 0x0A
CMD_ANALOG_STATUS = 0x0B
CMD_LIME_TEST_INFO = 0x0C
CMD_LIME_QSPI_SERVICE = 0x0D
CMD_LIME_DUT_POWER = 0x0E
CMD_LIME_BOARD_RESET = 0x0F

QSPI_SUB_INFO = 0x00
QSPI_SUB_STATUS = 0x01
QSPI_SUB_DETECT = 0x02
QSPI_SUB_ERASE = 0x03
QSPI_SUB_PROGRAM_BEGIN = 0x04
QSPI_SUB_PROGRAM_CHUNK = 0x05
QSPI_SUB_PROGRAM_END = 0x06
QSPI_SUB_VTREF_DIAG = 0x07
QSPI_ERASE_TOKEN = b"LQE1"
QSPI_PROGRAM_TOKEN = b"LQP1"
QSPI_PROGRAM_CHUNK_SIZE = 53
QSPI_CURRENT_SAMPLE_INTERVAL_S = 0.25
QSPI_MIN_POWERED_CURRENT_MA = 10.0
DUT_POWER_TOKEN = b"LPC1"
DUT_POWER_ARM_TOKEN = b"LPA1"
BOARD_RESET_TOKEN = b"LBR1"

BOARD_SUB_POWER_STATUS = 0x00
BOARD_SUB_POWER_OFF = 0x01
BOARD_SUB_POWER_ON = 0x02
BOARD_SUB_INA_INFO = 0x10
BOARD_SUB_INA_SAMPLE = 0x11
BOARD_SUB_INA_DRAIN = 0x12

INA_DRAIN_HEADER_SIZE = 16
INA_DRAIN_RECORD_SIZE = 16
INA_DRAIN_RECORDS_PER_PACKET = 2
INA_RECORD_VALID = 1 << 0
INA_RECORD_ALERT = 1 << 1

POWER_FLAG_AVAILABLE = 1 << 0
POWER_FLAG_ENABLED = 1 << 1
POWER_FLAG_FAULT = 1 << 2
POWER_FLAG_INA_PRESENT = 1 << 3
POWER_FLAG_INA_CONFIGURED = 1 << 4
POWER_FLAG_ALERT = 1 << 5
POWER_FLAG_TELEMETRY_ERROR = 1 << 6
POWER_FLAG_CM5_USB_FAULT = 1 << 7

CAP_NAMES = (
    (0x0001, "prepower_signature"),
    (0x0002, "powered_rail_scan"),
    (0x0004, "mcp3561_adc"),
    (0x0008, "adc_mode_isolation"),
    (0x0010, "current_source_hw_off"),
    (0x0020, "dut_power_cycle"),
    (0x0040, "ina236_telemetry"),
    (0x0080, "guarded_reset"),
)


def find_device():
    dev = usb.core.find(idVendor=VID, idProduct=PID)
    if dev is None:
        raise SystemExit("DirtyJTAG device 1209:c0ca not found")

    try:
        cfg = dev.get_active_configuration()
    except usb.core.USBError:
        dev.set_configuration()
        time.sleep(0.2)
        cfg = dev.get_active_configuration()

    intf = cfg[(0, 0)]
    if dev.is_kernel_driver_active(intf.bInterfaceNumber):
        dev.detach_kernel_driver(intf.bInterfaceNumber)
    usb.util.claim_interface(dev, intf.bInterfaceNumber)
    discard_stale_responses(dev)
    return dev, intf.bInterfaceNumber


def discard_stale_responses(dev) -> int:
    """Discard responses abandoned by an earlier short-lived CLI process.

    DirtyJTAG's vendor protocol has no transaction identifier. If a process is
    killed or times out after sending OUT but before consuming IN, that packet
    must not be mistaken for the next command's response.
    """

    discarded = 0
    for _ in range(STALE_RESPONSE_DRAIN_LIMIT):
        try:
            raw = bytes(dev.read(EP_IN, 64, timeout=STALE_RESPONSE_DRAIN_TIMEOUT_MS))
        except usb.core.USBError as exc:
            if exc.errno is None or exc.errno == 110:
                break
            raise
        if not raw:
            break
        discarded += 1
    return discarded


def open_device_lock() -> int:
    """Open the shared lock without O_CREAT when it already exists.

    With fs.protected_regular=2, root cannot combine O_CREAT with opening a
    kiosk-user-owned file in a sticky directory. The lock is never written, so
    a read-only descriptor safely coordinates root and service-user callers.
    """

    try:
        return os.open(DEVICE_LOCK_PATH, os.O_RDONLY)
    except FileNotFoundError:
        previous_umask = os.umask(0)
        try:
            try:
                return os.open(
                    DEVICE_LOCK_PATH,
                    os.O_RDWR | os.O_CREAT | os.O_EXCL,
                    0o666,
                )
            except FileExistsError:
                return os.open(DEVICE_LOCK_PATH, os.O_RDONLY)
        finally:
            os.umask(previous_umask)


def transact_payload(
    dev,
    payload: bytes,
    attempts: int = 3,
    read_timeout_ms: int = 1000,
) -> bytes:
    dev.write(EP_OUT, payload + bytes([CMD_STOP]), timeout=1000)
    for attempt in range(attempts):
        try:
            return bytes(dev.read(EP_IN, 64, timeout=read_timeout_ms))
        except usb.core.USBError as exc:
            if exc.errno is not None and exc.errno != 110:
                raise
            if attempt + 1 == attempts:
                return b""
            time.sleep(0.2)
    return b""


def transact(dev, cmd: int, attempts: int = 3) -> bytes:
    return transact_payload(dev, bytes([cmd]), attempts=attempts)


def send_no_response(dev, cmd: int) -> None:
    dev.write(EP_OUT, bytes([cmd, CMD_STOP]), timeout=1000)


def send_payload_no_response(dev, payload: bytes) -> None:
    dev.write(EP_OUT, payload + bytes([CMD_STOP]), timeout=1000)


def qspi_program_payload(address: int, chunk: bytes) -> bytes:
    if not 0 < len(chunk) <= QSPI_PROGRAM_CHUNK_SIZE:
        raise ValueError(f"invalid QSPI chunk length: {len(chunk)}")
    if address < 0 or address > 0xFFFFFF:
        raise ValueError(f"invalid QSPI address: 0x{address:x}")
    if (address & 0xFF) + len(chunk) > 256:
        raise ValueError("QSPI chunk crosses a flash page boundary")
    return (
        bytes([CMD_LIME_QSPI_SERVICE, QSPI_SUB_PROGRAM_CHUNK])
        + QSPI_PROGRAM_TOKEN
        + address.to_bytes(3, "big")
        + bytes([len(chunk)])
        + chunk
    )


def dut_power_cycle_payload(off_ms: int, settle_ms: int) -> bytes:
    if off_ms < 100 or off_ms > 5000:
        raise ValueError(f"invalid off-ms: {off_ms}")
    if settle_ms < 100 or settle_ms > 15000:
        raise ValueError(f"invalid settle-ms: {settle_ms}")
    return (
        bytes([CMD_LIME_DUT_POWER])
        + DUT_POWER_TOKEN
        + off_ms.to_bytes(2, "big")
        + settle_ms.to_bytes(2, "big")
    )


def board_payload(subcommand: int, token: bytes = b"") -> bytes:
    return bytes([CMD_LIME_DUT_POWER, subcommand]) + token


def decode_power_packet(raw: bytes) -> dict[str, int | str | bool]:
    if len(raw) < 8 or raw[0:2] != b"LP":
        raise ValueError(f"invalid LimeJig power packet: {raw.hex()}")
    flags = raw[3]
    return {
        "packet_version": raw[2],
        "flags": flags,
        "control_available": bool(flags & POWER_FLAG_AVAILABLE),
        "power": "on" if flags & POWER_FLAG_ENABLED else "off",
        "fault": bool(flags & POWER_FLAG_FAULT),
        "ina_present": bool(flags & POWER_FLAG_INA_PRESENT),
        "ina_configured": bool(flags & POWER_FLAG_INA_CONFIGURED),
        "alert": bool(flags & POWER_FLAG_ALERT),
        "telemetry_error": bool(flags & POWER_FLAG_TELEMETRY_ERROR),
        "cm5_usb_fault": bool(flags & POWER_FLAG_CM5_USB_FAULT),
        "enable_raw": raw[4],
        "fault_raw": raw[5],
        "alert_raw": raw[6],
        "cm5_usb_fault_raw": raw[7],
    }


def format_power_packet(raw: bytes) -> str:
    try:
        data = decode_power_packet(raw)
    except ValueError:
        return f"raw={raw.hex()}"
    return (
        f"power={data['power']} control_available={int(data['control_available'])} "
        f"fault={int(data['fault'])} ina_present={int(data['ina_present'])} "
        f"ina_configured={int(data['ina_configured'])} alert={int(data['alert'])} "
        f"telemetry_error={int(data['telemetry_error'])} "
        f"cm5_usb_fault={int(data['cm5_usb_fault'])} "
        f"flags=0x{data['flags']:02x}"
    )


def be16(raw: bytes, offset: int) -> int:
    return int.from_bytes(raw[offset : offset + 2], "big")


def be32(raw: bytes, offset: int) -> int:
    return int.from_bytes(raw[offset : offset + 4], "big")


def signed16(value: int) -> int:
    return value - 0x10000 if value & 0x8000 else value


def decode_ina_info(raw: bytes) -> dict[str, int | bool]:
    if len(raw) < 16 or raw[0:2] != b"LI":
        raise ValueError(f"invalid INA236 info packet: {raw.hex()}")
    flags = raw[3]
    return {
        "packet_version": raw[2],
        "flags": flags,
        "address": raw[4],
        "error": raw[5],
        "manufacturer_id": be16(raw, 6),
        "device_id": be16(raw, 8),
        "configuration": be16(raw, 10),
        "calibration": be16(raw, 12),
        "mask_enable": be16(raw, 14),
        "present": bool(flags & POWER_FLAG_INA_PRESENT),
        "configured": bool(flags & POWER_FLAG_INA_CONFIGURED),
    }


def format_ina_info(raw: bytes) -> str:
    try:
        data = decode_ina_info(raw)
    except ValueError:
        return f"raw={raw.hex()}"
    return (
        f"ina={'ok' if data['configured'] else 'error'} address=0x{data['address']:02x} "
        f"manufacturer=0x{data['manufacturer_id']:04x} device=0x{data['device_id']:04x} "
        f"config=0x{data['configuration']:04x} calibration=0x{data['calibration']:04x} "
        f"mask=0x{data['mask_enable']:04x} error={data['error']}"
    )


def decode_ina_sample(raw: bytes) -> dict[str, int | float | bool]:
    if len(raw) < 18 or raw[0:2] != b"LM":
        raise ValueError(f"invalid INA236 sample packet: {raw.hex()}")
    flags = raw[3]
    shunt_raw = signed16(be16(raw, 4))
    bus_raw = be16(raw, 6)
    power_raw = be16(raw, 8)
    current_raw = signed16(be16(raw, 10))
    sample: dict[str, int | float | bool] = {
        "packet_version": raw[2],
        "flags": flags,
        "valid": bool(flags & POWER_FLAG_INA_CONFIGURED)
        and not bool(flags & POWER_FLAG_TELEMETRY_ERROR),
        "fault": bool(flags & POWER_FLAG_FAULT),
        "alert": bool(flags & POWER_FLAG_ALERT),
        "cm5_usb_fault": bool(flags & POWER_FLAG_CM5_USB_FAULT),
        "power_on": bool(flags & POWER_FLAG_ENABLED),
        "shunt_raw": shunt_raw,
        "bus_raw": bus_raw,
        "power_raw": power_raw,
        "current_raw": current_raw,
        "shunt_uv": shunt_raw * 2.5,
        "bus_mv": bus_raw * 1.6,
        "power_mw": power_raw * 1.6,
        "current_ma": current_raw * 0.05,
        "mask_enable": be16(raw, 12),
        "configuration": be16(raw, 14),
        "calibration": be16(raw, 16),
    }
    if raw[2] >= 2 and len(raw) >= 38:
        timestamp_ms = be32(raw, 22)
        now_ms = be32(raw, 26)
        sample.update(
            {
                "sequence": be32(raw, 18),
                "timestamp_ms": timestamp_ms,
                "now_ms": now_ms,
                "age_ms": (now_ms - timestamp_ms) & 0xFFFFFFFF,
                "dropped": be32(raw, 30),
                "queued": be16(raw, 34),
                "error": raw[36],
                "sampling": bool(raw[37]),
            }
        )
    return sample


def decode_ina_drain(raw: bytes) -> dict[str, object]:
    if len(raw) < INA_DRAIN_HEADER_SIZE or raw[0:2] != b"LD":
        raise ValueError(f"invalid INA236 drain packet: {raw.hex()}")
    count = raw[4]
    record_size = raw[5]
    expected = INA_DRAIN_HEADER_SIZE + count * record_size
    if record_size != INA_DRAIN_RECORD_SIZE or count > INA_DRAIN_RECORDS_PER_PACKET:
        raise ValueError(
            f"invalid INA236 drain layout: count={count} record_size={record_size}"
        )
    if len(raw) < expected:
        raise ValueError(
            f"short INA236 drain packet: expected={expected} actual={len(raw)}"
        )

    flags = raw[3]
    now_ms = be32(raw, 12)
    samples: list[dict[str, int | float | bool]] = []
    for index in range(count):
        offset = INA_DRAIN_HEADER_SIZE + index * record_size
        timestamp_ms = be32(raw, offset + 4)
        current_raw = signed16(be16(raw, offset + 8))
        bus_raw = be16(raw, offset + 10)
        power_raw = be16(raw, offset + 12)
        record_flags = raw[offset + 14]
        error = raw[offset + 15]
        valid = (
            bool(record_flags & INA_RECORD_VALID)
            and bool(flags & POWER_FLAG_INA_CONFIGURED)
            and not bool(flags & POWER_FLAG_TELEMETRY_ERROR)
            and error == 0
        )
        samples.append(
            {
                "packet_version": raw[2],
                "flags": flags,
                "record_flags": record_flags,
                "valid": valid,
                "fault": bool(flags & POWER_FLAG_FAULT),
                "alert": bool(record_flags & INA_RECORD_ALERT),
                "cm5_usb_fault": bool(flags & POWER_FLAG_CM5_USB_FAULT),
                "power_on": bool(flags & POWER_FLAG_ENABLED),
                "sequence": be32(raw, offset),
                "timestamp_ms": timestamp_ms,
                "now_ms": now_ms,
                "age_ms": (now_ms - timestamp_ms) & 0xFFFFFFFF,
                "current_raw": current_raw,
                "bus_raw": bus_raw,
                "power_raw": power_raw,
                "current_ma": current_raw * 0.05,
                "bus_mv": bus_raw * 1.6,
                "power_mw": power_raw * 1.6,
                "error": error,
            }
        )
    return {
        "packet_version": raw[2],
        "flags": flags,
        "power_on": bool(flags & POWER_FLAG_ENABLED),
        "fault": bool(flags & POWER_FLAG_FAULT),
        "cm5_usb_fault": bool(flags & POWER_FLAG_CM5_USB_FAULT),
        "telemetry_error": bool(flags & POWER_FLAG_TELEMETRY_ERROR),
        "count": count,
        "queued": be16(raw, 6),
        "dropped": be32(raw, 8),
        "now_ms": now_ms,
        "samples": samples,
    }


def format_ina_sample(sample: dict[str, int | float | bool]) -> str:
    text = (
        f"ina={'ok' if sample['valid'] else 'error'} "
        f"power={'on' if sample['power_on'] else 'off'} "
        f"current_ma={sample['current_ma']:.3f} bus_mv={sample['bus_mv']:.3f} "
        f"power_mw={sample['power_mw']:.3f} "
        f"fault={int(sample['fault'])} alert={int(sample['alert'])} "
        f"cm5_usb_fault={int(sample['cm5_usb_fault'])}"
    )
    if "shunt_uv" in sample:
        text += f" shunt_uv={sample['shunt_uv']:.3f}"
    if "mask_enable" in sample:
        text += f" mask=0x{sample['mask_enable']:04x}"
    for key in ("sequence", "timestamp_ms", "age_ms", "queued", "dropped", "error"):
        if key in sample:
            text += f" {key}={sample[key]}"
    return text


def drain_current(dev, maximum_samples: int) -> int:
    emitted = 0
    invalid = 0
    last_batch: dict[str, object] | None = None
    while emitted < maximum_samples:
        requested = min(INA_DRAIN_RECORDS_PER_PACKET, maximum_samples - emitted)
        raw = transact_payload(
            dev,
            board_payload(BOARD_SUB_INA_DRAIN, bytes([requested])),
        )
        try:
            batch = decode_ina_drain(raw)
        except ValueError as exc:
            print(str(exc), file=sys.stderr)
            return 1
        last_batch = batch
        samples = batch["samples"]
        assert isinstance(samples, list)
        for sample in samples:
            assert isinstance(sample, dict)
            print(f"sample={sample['sequence']} {format_ina_sample(sample)}")
            emitted += 1
            if not sample["valid"]:
                invalid += 1
        if not samples or int(batch["queued"]) == 0:
            break

    if last_batch is None:
        return 1
    print(
        f"drain_samples={emitted} queued={last_batch['queued']} "
        f"dropped={last_batch['dropped']} "
        f"power={'on' if last_batch['power_on'] else 'off'} "
        f"fault={int(bool(last_batch['fault']))} "
        f"cm5_usb_fault={int(bool(last_batch['cm5_usb_fault']))}"
    )
    return 3 if invalid else 0


def profile_current(dev, sample_count: int, interval_ms: int) -> int:
    samples: list[dict[str, int | float | bool]] = []
    for index in range(sample_count):
        raw = transact_payload(dev, board_payload(BOARD_SUB_INA_SAMPLE))
        try:
            sample = decode_ina_sample(raw)
        except ValueError as exc:
            print(str(exc), file=sys.stderr)
            return 1
        print(f"sample={index} {format_ina_sample(sample)}")
        if not sample["valid"]:
            return 1
        samples.append(sample)
        if index + 1 < sample_count:
            time.sleep(interval_ms / 1000.0)

    current = [float(sample["current_ma"]) for sample in samples]
    bus = [float(sample["bus_mv"]) for sample in samples]
    power = [float(sample["power_mw"]) for sample in samples]
    print(f"profile_samples={len(samples)}")
    print(f"current_avg_ma={sum(current) / len(current):.3f}")
    print(f"current_min_ma={min(current):.3f}")
    print(f"current_max_ma={max(current):.3f}")
    print(f"bus_avg_mv={sum(bus) / len(bus):.3f}")
    print(f"bus_min_mv={min(bus):.3f}")
    print(f"bus_max_mv={max(bus):.3f}")
    print(f"power_avg_mw={sum(power) / len(power):.3f}")
    print(f"fault_samples={sum(bool(sample['fault']) for sample in samples)}")
    print(f"alert_samples={sum(bool(sample['alert']) for sample in samples)}")
    print(
        "cm5_usb_fault_samples="
        f"{sum(bool(sample['cm5_usb_fault']) for sample in samples)}"
    )
    return 0


def emit_qspi_current_sample(
    dev,
    *,
    phase: str,
    address: int,
    total: int,
    minimum_powered_current_ma: float,
) -> bool:
    raw = transact_payload(dev, board_payload(BOARD_SUB_INA_SAMPLE))
    try:
        sample = decode_ina_sample(raw)
    except ValueError as exc:
        print(
            f"qspi_current_sample phase={phase} bytes={address} total={total} "
            "ina=error power=unknown",
            flush=True,
        )
        print(f"qspi current guard failed: {exc}", file=sys.stderr, flush=True)
        return False

    print(
        f"qspi_current_sample phase={phase} bytes={address} total={total} "
        + format_ina_sample(sample),
        flush=True,
    )
    if not sample["valid"]:
        print("qspi current guard failed: INA236 sample is invalid", file=sys.stderr, flush=True)
        return False
    if not sample["power_on"]:
        print("qspi current guard failed: DUT 5 V is off", file=sys.stderr, flush=True)
        return False
    if sample["fault"] or sample["cm5_usb_fault"]:
        print("qspi current guard failed: fixture power fault asserted", file=sys.stderr, flush=True)
        return False
    if float(sample["current_ma"]) < minimum_powered_current_ma:
        print(
            "qspi current guard failed: DUT current collapsed "
            f"({float(sample['current_ma']):.3f} mA < {minimum_powered_current_ma:.3f} mA)",
            file=sys.stderr,
            flush=True,
        )
        return False
    return True


def qspi_program_file(
    dev,
    image: Path,
    expected_sha256: str | None,
    minimum_powered_current_ma: float,
) -> int:
    data = image.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    if expected_sha256 and digest.lower() != expected_sha256.lower():
        print(
            f"refusing QSPI program: SHA256 {digest} != expected {expected_sha256}",
            file=sys.stderr,
        )
        return 2

    begin = transact_payload(
        dev,
        bytes([CMD_LIME_QSPI_SERVICE, QSPI_SUB_PROGRAM_BEGIN])
        + QSPI_PROGRAM_TOKEN
        + len(data).to_bytes(4, "big"),
        attempts=1,
        read_timeout_ms=60000,
    ).decode("ascii", errors="replace").rstrip("\x00\r\n")
    print(begin, flush=True)
    if "LQ prog begin" not in begin:
        return 1

    started = time.monotonic()
    last_report = started
    last_current_sample = started
    address = 0
    end = ""
    try:
        if not emit_qspi_current_sample(
            dev,
            phase="begin",
            address=address,
            total=len(data),
            minimum_powered_current_ma=minimum_powered_current_ma,
        ):
            return 1
        while address < len(data):
            page_remaining = 256 - (address & 0xFF)
            chunk_len = min(QSPI_PROGRAM_CHUNK_SIZE, page_remaining, len(data) - address)
            chunk = data[address : address + chunk_len]
            response = transact_payload(
                dev,
                qspi_program_payload(address, chunk),
                attempts=1,
                read_timeout_ms=10000,
            ).decode("ascii", errors="replace").rstrip("\x00\r\n")
            if "LQ prog ok" not in response:
                print(response, file=sys.stderr)
                return 1
            address += chunk_len
            now = time.monotonic()
            if (
                now - last_current_sample >= QSPI_CURRENT_SAMPLE_INTERVAL_S
                or address == len(data)
            ):
                if not emit_qspi_current_sample(
                    dev,
                    phase="complete" if address == len(data) else "program",
                    address=address,
                    total=len(data),
                    minimum_powered_current_ma=minimum_powered_current_ma,
                ):
                    return 1
                last_current_sample = time.monotonic()
            if now - last_report >= 2.0 or address == len(data):
                rate = address / max(now - started, 0.001)
                print(f"qspi-program {address}/{len(data)} bytes {rate:.0f} B/s", flush=True)
                last_report = now
    finally:
        end = transact_payload(
            dev,
            bytes([CMD_LIME_QSPI_SERVICE, QSPI_SUB_PROGRAM_END]) + QSPI_PROGRAM_TOKEN,
            attempts=1,
            read_timeout_ms=10000,
        ).decode("ascii", errors="replace").rstrip("\x00\r\n")
        print(end, flush=True)

    if "LQ prog end" not in end or f"n={len(data):08x}" not in end.lower():
        print("qspi-program closeout did not confirm the complete image length", file=sys.stderr)
        return 1
    print(f"qspi-program complete sha256={digest}", flush=True)
    return 0


def decode_status(raw: bytes) -> str:
    if len(raw) < 12 or raw[0:2] != b"LA":
        return f"raw={raw.hex()}"

    caps = raw[6] | (raw[7] << 8)
    cap_names = ",".join(name for bit, name in CAP_NAMES if caps & bit) or "none"
    configured = raw[5] == 0
    return (
        f"proto={raw[2]} fw={raw[3]}.{raw[4]} "
        f"configured={configured} caps=0x{caps:04x} cap_names={cap_names} "
        f"ldo_channels={raw[8]} rail_channels={raw[9]} "
        f"initialized={bool(raw[10])}"
    )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "command",
        choices=(
            "info",
            "safe",
            "status",
            "test-info",
            "bootloader",
            "qspi-info",
            "qspi-status",
            "qspi-detect",
            "qspi-vtref-diag",
            "qspi-erase",
            "qspi-program",
            "dut-power-cycle",
            "power-status",
            "power-off",
            "power-on",
            "ina-info",
            "ina-read",
            "ina-drain",
            "current-profile",
            "reset",
        ),
        help="private analog command to send",
    )
    parser.add_argument(
        "--i-accept-qspi-erase",
        action="store_true",
        help="required before sending the guarded QSPI erase subcommand",
    )
    parser.add_argument(
        "--image",
        type=Path,
        help="gateware image to program for qspi-program",
    )
    parser.add_argument(
        "--expected-sha256",
        help="optional expected SHA256 for --image",
    )
    parser.add_argument(
        "--i-accept-qspi-program",
        action="store_true",
        help="required before sending guarded QSPI program chunks",
    )
    parser.add_argument(
        "--minimum-powered-current-ma",
        type=float,
        default=QSPI_MIN_POWERED_CURRENT_MA,
        help="abort qspi-program if streamed DUT current drops below this value",
    )
    parser.add_argument(
        "--off-ms",
        type=int,
        default=1000,
        help="milliseconds to keep DUT 5 V off during dut-power-cycle",
    )
    parser.add_argument(
        "--settle-ms",
        type=int,
        default=5000,
        help="milliseconds to wait after restoring DUT 5 V",
    )
    parser.add_argument(
        "--i-accept-dut-power-cycle",
        action="store_true",
        help="required before sending the guarded DUT power-cycle command",
    )
    parser.add_argument(
        "--i-accept-dut-power-on",
        action="store_true",
        help="required before enabling the DUT 5 V load switch",
    )
    parser.add_argument(
        "--i-accept-rp2040-reset",
        action="store_true",
        help="required before a normal RP2040 watchdog reset",
    )
    parser.add_argument("--samples", type=int, default=20)
    parser.add_argument("--interval-ms", type=int, default=100)
    args = parser.parse_args()

    if args.command == "qspi-erase" and not args.i_accept_qspi_erase:
        print("refusing QSPI erase without --i-accept-qspi-erase", file=sys.stderr)
        return 2
    if args.command == "qspi-program":
        if not args.i_accept_qspi_program:
            print("refusing QSPI program without --i-accept-qspi-program", file=sys.stderr)
            return 2
        if args.image is None:
            print("qspi-program requires --image", file=sys.stderr)
            return 2
        if not args.image.is_file():
            print(f"qspi-program image not found: {args.image}", file=sys.stderr)
            return 2
    if args.command == "dut-power-cycle" and not args.i_accept_dut_power_cycle:
        print("refusing DUT power-cycle without --i-accept-dut-power-cycle", file=sys.stderr)
        return 2
    if args.command == "power-on" and not args.i_accept_dut_power_on:
        print("refusing DUT power-on without --i-accept-dut-power-on", file=sys.stderr)
        return 2
    if args.command == "reset" and not args.i_accept_rp2040_reset:
        print("refusing RP2040 reset without --i-accept-rp2040-reset", file=sys.stderr)
        return 2
    if args.samples < 1 or args.samples > 1000:
        print("--samples must be between 1 and 1000", file=sys.stderr)
        return 2
    if args.interval_ms < 20 or args.interval_ms > 10000:
        print("--interval-ms must be between 20 and 10000", file=sys.stderr)
        return 2
    if args.minimum_powered_current_ma < 0:
        print("--minimum-powered-current-ma must be non-negative", file=sys.stderr)
        return 2

    simple_cmd = {
        "info": CMD_ANALOG_INFO,
        "safe": CMD_ANALOG_SAFE,
        "status": CMD_ANALOG_STATUS,
        "test-info": CMD_LIME_TEST_INFO,
        "bootloader": CMD_GOTOBOOTLOADER,
    }.get(args.command)

    qspi_payloads = {
        "qspi-info": bytes([CMD_LIME_QSPI_SERVICE, QSPI_SUB_INFO]),
        "qspi-status": bytes([CMD_LIME_QSPI_SERVICE, QSPI_SUB_STATUS]),
        "qspi-detect": bytes([CMD_LIME_QSPI_SERVICE, QSPI_SUB_DETECT]),
        "qspi-vtref-diag": bytes([CMD_LIME_QSPI_SERVICE, QSPI_SUB_VTREF_DIAG]),
        "qspi-erase": bytes([CMD_LIME_QSPI_SERVICE, QSPI_SUB_ERASE]) + QSPI_ERASE_TOKEN,
    }

    board_payloads = {
        "power-status": board_payload(BOARD_SUB_POWER_STATUS),
        "power-off": board_payload(BOARD_SUB_POWER_OFF),
        "power-on": board_payload(BOARD_SUB_POWER_ON, DUT_POWER_ARM_TOKEN),
        "ina-info": board_payload(BOARD_SUB_INA_INFO),
        "ina-read": board_payload(BOARD_SUB_INA_SAMPLE),
    }

    device_lock_fd = open_device_lock()
    try:
        lock_flags = fcntl.LOCK_EX
        if args.command in ("ina-read", "ina-drain"):
            lock_flags |= fcntl.LOCK_NB
        fcntl.flock(device_lock_fd, lock_flags)
    except BlockingIOError:
        os.close(device_lock_fd)
        print("fixture_usb_busy=1", file=sys.stderr)
        return 75

    dev, interface = find_device()
    try:
        if args.command == "bootloader":
            send_no_response(dev, CMD_GOTOBOOTLOADER)
            raw = b""
        elif args.command == "reset":
            send_payload_no_response(dev, bytes([CMD_LIME_BOARD_RESET]) + BOARD_RESET_TOKEN)
            raw = b""
        elif args.command == "qspi-program":
            return qspi_program_file(
                dev,
                args.image,
                args.expected_sha256,
                args.minimum_powered_current_ma,
            )
        elif args.command == "qspi-erase":
            raw = transact_payload(
                dev,
                qspi_payloads[args.command],
                attempts=1,
                read_timeout_ms=190000,
            )
        elif args.command == "dut-power-cycle":
            raw = transact_payload(
                dev,
                dut_power_cycle_payload(args.off_ms, args.settle_ms),
                attempts=1,
                read_timeout_ms=args.off_ms + args.settle_ms + 5000,
            )
        elif args.command == "current-profile":
            return profile_current(dev, args.samples, args.interval_ms)
        elif args.command == "ina-drain":
            return drain_current(dev, args.samples)
        elif args.command in board_payloads:
            raw = transact_payload(dev, board_payloads[args.command])
        elif args.command in qspi_payloads:
            raw = transact_payload(dev, qspi_payloads[args.command])
        else:
            raw = transact(dev, simple_cmd)
    finally:
        try:
            usb.util.release_interface(dev, interface)
        except usb.core.USBError:
            pass
        fcntl.flock(device_lock_fd, fcntl.LOCK_UN)
        os.close(device_lock_fd)

    if args.command == "bootloader":
        print("bootloader requested")
    elif args.command == "reset":
        print("reset requested")
    elif args.command in ("info", "test-info") or args.command.startswith("qspi-"):
        print(raw.decode("ascii", errors="replace").rstrip("\x00\r\n"))
    elif args.command == "dut-power-cycle":
        text = raw.decode("ascii", errors="replace").rstrip("\x00\r\n")
        print(text)
        if "LDP cycle done" not in text:
            return 3
    elif args.command in ("power-status", "power-off", "power-on"):
        text = format_power_packet(raw)
        print(text)
        try:
            status = decode_power_packet(raw)
        except ValueError:
            return 1
        if args.command == "power-on" and (
            not status["control_available"] or status["power"] != "on" or status["fault"]
        ):
            return 3
    elif args.command == "ina-info":
        print(format_ina_info(raw))
        try:
            return 0 if decode_ina_info(raw)["configured"] else 3
        except ValueError:
            return 1
    elif args.command == "ina-read":
        try:
            sample = decode_ina_sample(raw)
        except ValueError as exc:
            print(str(exc), file=sys.stderr)
            return 1
        print(format_ina_sample(sample))
        return 0 if sample["valid"] else 3
    else:
        print(decode_status(raw))
    return 0


if __name__ == "__main__":
    sys.exit(main())
