#!/usr/bin/env python3
"""开机对齐 MTK 基带主协议栈 (PS1) 至实际插有 SIM 卡的物理卡槽。

背景：部分固件下基带默认 +ESIMMAP=2，导致 ModemManager 使用的 PS1 (ttyCCCI0 /
AT+ESUO=4) 指向空卡槽 2，而物理卡槽 1 的 SIM 卡挂在 PS2 上，引发 30 次 AT+CPIN?
重试超时（约 68 秒）并报 sim-missing。本脚本仅在 PS1 无卡且其它槽有卡时发送
AT+ESIMMAP=<bitmask> 对齐；任何非致命异常均返回 0，不阻断 ModemManager 启动。
"""
import csv
import io
import os
import re
import select
import sys
import termios
import time

DEV = "/dev/ttyCCCI0"


def log(msg: str) -> None:
    print(f"matisse-modem-align-sim: {msg}", flush=True)


def drain(fd: int, wait: float = 0.15) -> bytes:
    out = b""
    end = time.monotonic() + wait
    while time.monotonic() < end:
        timeout = max(0.02, end - time.monotonic())
        r, _, _ = select.select([fd], [], [], timeout)
        if not r:
            continue
        try:
            chunk = os.read(fd, 4096)
            if not chunk:
                break
            out += chunk
        except BlockingIOError:
            break
    return out


def send_at(fd: int, cmd: str, wait: float = 1.5) -> str:
    drain(fd, 0.05)
    os.write(fd, (cmd + "\r").encode("ascii"))
    buf = b""
    end = time.monotonic() + wait
    while time.monotonic() < end:
        r, _, _ = select.select([fd], [], [], min(0.15, max(0.02, end - time.monotonic())))
        if not r:
            continue
        try:
            chunk = os.read(fd, 4096)
            if chunk:
                buf += chunk
                if b"\nOK\r" in buf or b"\nOK\n" in buf or b"ERROR" in buf:
                    time.sleep(0.05)
                    buf += drain(fd, 0.05)
                    break
        except BlockingIOError:
            pass
    return buf.decode("utf-8", "replace")


def has_active_sim_cpin(resp: str) -> bool:
    for marker in ("+CPIN: READY", "+CPIN: SIM PIN", "+CPIN: SIM PUK",
                   "+CPIN: PH-SIM", "+CPIN: SIM PIN2", "+CPIN: SIM PUK2"):
        if marker in resp:
            return True
    return False


def is_absent_or_busy_cpin(resp: str) -> bool:
    low = resp.lower()
    return ("sim not inserted" in low
            or "+cme error: 10" in low
            or "sim busy" in low
            or "+cme error: 14" in low
            or "+cme error: 13" in low)


def parse_eslotsinfo(resp: str):
    """解析 +ESLOTSINFO: count, (pin_state, slot_state, logical_slot, atr, eid, iccid) * count"""
    m = re.search(r"\+ESLOTSINFO:\s*(.+)", resp)
    if not m:
        return None
    line = m.group(1).splitlines()[0].strip()
    try:
        fields = [f.strip() for f in next(csv.reader(io.StringIO(line)))]
    except Exception:
        return None
    if not fields:
        return None
    try:
        count = int(fields[0])
    except ValueError:
        return None
    if count <= 0 or len(fields) < 1 + count * 6:
        return None
    slots = []
    for i in range(count):
        base = 1 + i * 6
        slots.append({
            "slot": i + 1,
            "pin_state": fields[base],
            "slot_state": fields[base + 1],
            "logical_slot": fields[base + 2],
            "atr": fields[base + 3],
            "eid": fields[base + 4],
            "iccid": fields[base + 5],
        })
    return slots


def pick_target_slot(slots):
    ready_slots = []
    present_slots = []
    for s in slots:
        pin = s["pin_state"]
        pin_low = pin.lower()
        absent = ("+cme error: 10" in pin_low) or ("sim not inserted" in pin_low)
        if "ready" in pin_low:
            ready_slots.append(s["slot"])
        if (not absent) or bool(s["iccid"]):
            present_slots.append(s["slot"])
    if ready_slots:
        return ready_slots[0]
    if present_slots:
        return present_slots[0]
    return None


def parse_esimmap(resp: str):
    m = re.search(r"\+ESIMMAP:\s*(0x[0-9a-fA-F]+|\d+)", resp)
    if not m:
        return None
    try:
        return int(m.group(1), 0)
    except ValueError:
        return None


def main() -> int:
    if not os.path.exists(DEV):
        log(f"{DEV} does not exist, skipping")
        return 0

    fd = -1
    try:
        fd = os.open(DEV, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            attrs = termios.tcgetattr(fd)
            attrs[3] &= ~(termios.ECHO | termios.ICANON)
            termios.tcsetattr(fd, termios.TCSANOW, attrs)
        except Exception as e:
            log(f"termios setup skipped: {e}")

        # 等待 AT 信道就绪（最多 5 秒）
        at_ok = False
        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline:
            resp = send_at(fd, "AT", wait=0.8)
            if "OK" in resp:
                at_ok = True
                break
            time.sleep(0.2)
        if not at_ok:
            log("AT did not respond OK within 5s, skipping")
            return 0

        # 快速路径：PS1 已有卡则零开销直接退出
        cpin = send_at(fd, "AT+CPIN?", wait=1.2)
        if has_active_sim_cpin(cpin):
            log("PS1 already has active SIM")
            return 0

        if not is_absent_or_busy_cpin(cpin):
            log(f"unexpected AT+CPIN? response: {cpin.strip()!r}")

        # 轮询 AT+ESLOTSINFO?（最多 6 秒）
        slots = None
        deadline = time.monotonic() + 6.0
        while time.monotonic() < deadline:
            sresp = send_at(fd, "AT+ESLOTSINFO?", wait=1.5)
            parsed = parse_eslotsinfo(sresp)
            if parsed:
                slots = parsed
                if pick_target_slot(slots) is not None:
                    break
            time.sleep(0.5)

        if not slots:
            log("no valid +ESLOTSINFO response, skipping")
            return 0

        target_slot = pick_target_slot(slots)
        if target_slot is None:
            log("all SIM slots report absent (true no-sim)")
            return 0

        want_map = 1 << (target_slot - 1)
        mresp = send_at(fd, "AT+ESIMMAP?", wait=1.2)
        cur_map = parse_esimmap(mresp)
        log(f"detected active SIM in slot {target_slot} (cur ESIMMAP={cur_map}, want={want_map})")

        if cur_map != want_map:
            set_resp = send_at(fd, f"AT+ESIMMAP={want_map}", wait=2.5)
            log(f"sent AT+ESIMMAP={want_map} => {set_resp.strip().replace(chr(13), '').replace(chr(10), ' | ')}")
            if "OK" not in set_resp:
                log("AT+ESIMMAP command did not return OK")
                return 0

            # 等待 SIM 协议栈切换完成后确认 PS1 看到 +CPIN:
            deadline = time.monotonic() + 10.0
            final_cpin = ""
            while time.monotonic() < deadline:
                final_cpin = send_at(fd, "AT+CPIN?", wait=1.2)
                if "+CPIN:" in final_cpin:
                    log(f"PS1 aligned: {final_cpin.strip().replace(chr(13), '').replace(chr(10), ' | ')}")
                    break
                time.sleep(0.4)
            else:
                log(f"timeout waiting for +CPIN: on PS1 (last={final_cpin.strip()!r})")

        new_map = send_at(fd, "AT+ESIMMAP?", wait=1.0).strip().replace("\r", "").replace("\n", " | ")
        imei = send_at(fd, "AT+EGMR=0,7", wait=1.0).strip().replace("\r", "").replace("\n", " | ")
        log(f"post-check ESIMMAP=[{new_map}] IMEI=[{imei}]")
        return 0
    except Exception as e:
        log(f"non-fatal error: {e}")
        return 0
    finally:
        if fd >= 0:
            try:
                os.close(fd)
            except OSError:
                pass


if __name__ == "__main__":
    sys.exit(main())
