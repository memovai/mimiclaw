"""Serial console driver for MimiClaw experiments.

The console is the only interface that works before the network does, and it
is the one the memory ladder is switched from, so every memory experiment
drives the device through here.
"""
import base64
import os
import re
import time

import serial

PROMPT = "mimi> "
DEFAULT_PORT = os.getenv("MIMI_PORT")


class Device:
    def __init__(self, port=DEFAULT_PORT, baud=115200, settle=2.0):
        if not port:
            raise ValueError("Set MIMI_PORT to the benchmark board's serial device")
        self.port, self.baud = port, baud
        self.ser = serial.Serial(port, baud, timeout=0.4)
        time.sleep(settle)
        self.ser.reset_input_buffer()

    def reconnect(self, attempts=12, wait=5.0):
        """Reopen the port after the device drops off the USB bus.

        A long run is otherwise lost to one transient disconnect: a 152-question
        pass died at question 120 with 'Device not configured', and the missing
        questions were all from one category, which silently biased the result.
        """
        try:
            self.ser.close()
        except Exception:  # noqa: BLE001
            pass
        for i in range(attempts):
            time.sleep(wait)
            try:
                self.ser = serial.Serial(self.port, self.baud, timeout=0.4)
                time.sleep(3.0)
                self.ser.reset_input_buffer()
                return True
            except Exception:  # noqa: BLE001
                continue
        return False

    def cmd(self, line, wait=1.0, idle=0.4, timeout=90.0):
        """Send a command and read until the console goes quiet."""
        try:
            self.ser.write((line + "\r\n").encode())
            self.ser.flush()
        except OSError:
            if not self.reconnect():
                raise
            self.ser.write((line + "\r\n").encode())
            self.ser.flush()
        time.sleep(wait)

        buf, last = b"", time.time()
        deadline = time.time() + timeout
        while time.time() < deadline:
            n = self.ser.in_waiting
            if n:
                buf += self.ser.read(n)
                last = time.time()
            elif time.time() - last > idle:
                break
            else:
                time.sleep(0.05)

        text = buf.decode(errors="replace")
        # Drop the echoed command and the trailing prompt.
        lines = [l for l in text.splitlines() if l.strip() != line.strip()]
        return "\n".join(l for l in lines if l.strip() != PROMPT.strip())

    def close(self):
        self.ser.close()


def strip_logs(text):
    """Remove ESP-IDF log lines so only console output remains."""
    return "\n".join(
        l for l in text.splitlines()
        if not re.match(r"^[IWEDV] \(\d+\)", l.strip())
    ).strip()


REPLY_RE = re.compile(r"<<<REPLY\s+(\S+)\r?\n(.*?)\r?\n>>>REPLY", re.S)
PROMPT_BYTES_RE = re.compile(r"System prompt built: (\d+) bytes")


class ChatTruncated(RuntimeError):
    """The device did not receive the message the sender built."""


class ChatTimeout(Exception):
    pass


def _clean(text):
    """Strip interleaved ESP-IDF log lines and console prompts from a reply."""
    out = []
    for line in text.splitlines():
        t = line.strip()
        if re.match(r"^[IWEDV] \(\d+\)", t) or t == PROMPT.strip():
            continue
        out.append(line)
    return "\n".join(out).strip()


def chat_verbose(dev, message, timeout=240, chat_id=None):
    """chat() plus the system-prompt size the device logged for this turn.

    Prompt bytes is the fair cost metric across ladder levels: the markdown
    baseline spends its memory budget inside the prompt too, so counting only
    rendered slot bytes would credit it with a cost of zero.

    Returns (reply, seconds, prompt_bytes or None).
    """
    reply, secs, raw = _chat_raw(dev, message, timeout, chat_id)
    sizes = PROMPT_BYTES_RE.findall(raw)
    return reply, secs, int(sizes[0]) if sizes else None


def chat(dev, message, timeout=240, chat_id=None):
    """Drive one agent turn over the console and return (reply, seconds).

    The device emits a '...is working...' placeholder before the real answer,
    so every REPLY block is collected and the working one is skipped.
    """
    reply, secs, _ = _chat_raw(dev, message, timeout, chat_id)
    return reply, secs


def _chat_raw(dev, message, timeout, chat_id):
    safe = message.replace('\\', '\\\\').replace('"', '\\"')
    cmd_line = f'chat "{safe}"' + (f' {chat_id}' if chat_id else "")
    dev.ser.reset_input_buffer()
    dev.ser.write((cmd_line + "\r\n").encode())
    dev.ser.flush()

    buf, t0 = b"", time.time()
    while time.time() - t0 < timeout:
        try:
            n = dev.ser.in_waiting
            if n:
                buf += dev.ser.read(n)
                text = buf.decode(errors="replace")
                for _, body in REPLY_RE.findall(text):
                    cleaned = _clean(body)
                    if cleaned and "is working" not in cleaned:
                        return cleaned, time.time() - t0, text
            else:
                time.sleep(0.05)
        except OSError:
            if not dev.reconnect():
                raise
            raise ChatTimeout("serial dropped; reconnected, question skipped")
    raise ChatTimeout(f"no reply in {timeout}s")


class LevelNotSet(Exception):
    pass


def set_level(dev, level, attempts=4):
    """Set the memory ladder level and confirm the device actually took it.

    The first command after opening the port is sometimes swallowed while the
    console is still settling. An unset level silently runs the whole arm in
    the wrong configuration, which is indistinguishable from a real result, so
    this verifies rather than assumes.
    """
    for i in range(attempts):
        dev.cmd(f"mem_level {level}", wait=1.4)
        stat = strip_logs(dev.cmd("mem_stat", wait=1.0))
        m = re.search(r"level=(\d+)", stat)
        if m and int(m.group(1)) == level:
            return
        time.sleep(0.6)
    raise LevelNotSet(f"device did not reach level {level} after {attempts} tries")


def read_slots(dev):
    """Slot count, or None when the reading cannot be trusted."""
    stat = strip_logs(dev.cmd("mem_stat", wait=1.0))
    m = re.search(r"slots=(\d+)/", stat)
    return int(m.group(1)) if m else None


def clear_memory(dev, attempts=4):
    """Clear the slot store and confirm it is empty.

    Same failure as an unset level: a swallowed command leaves the previous
    arm's state in place, and a stale store is indistinguishable from a real
    one in the results.
    """
    for _ in range(attempts):
        # Clearing now flushes the event log too, which is a SPIFFS write, so
        # the reply lands later than it used to and a short wait read a
        # half-filled buffer and called a successful clear a failure.
        dev.cmd("mem_clear", wait=2.5, idle=1.0, timeout=30)
        if read_slots(dev) == 0:
            return
        time.sleep(1.0)
    raise LevelNotSet("slot store did not clear")


CHUNK = 160   # small enough that the console link stays byte-exact


def _escape(t):
    """Escape what a quoted console argument cannot carry.

    Newlines were not escaped, and a real newline ends the command, so every
    chunk was cut at its first one. A 3140-byte conversation arrived as 1426
    bytes and the device extracted from 45% of it. Backslash first, so the
    sequences added after it are not doubled."""
    return (t.replace('\\', '\\\\')
             .replace('"', '\\"')
             .replace('\n', '\\n')
             .replace('\r', '')
             .replace('\t', '\\t'))


def chat_long(dev, message, timeout=300, chat_id=None, attempts=3):
    """Send a message too long for one console line, as one agent turn.

    The console truncates long lines and corrupts very long ones, so the text
    is accumulated on the device in small chunks and then dispatched. Chunks go
    as base64 because a raw newline ends a console command and the tokenizer
    eats backslash escapes; the device checksums what it holds and this checks
    it before dispatching.

    A chunk is occasionally corrupted on the wire, once in seventy calls in the
    traced run. Refusing to proceed is right and abandoning the session is not,
    so a failed transfer is simply sent again.

    Returns (reply, seconds, prompt_bytes or None).
    """
    want = message.encode()
    h = 2166136261
    for ch in want:
        h = ((h ^ ch) * 16777619) & 0xFFFFFFFF
    expect = f"{h:08x}"

    for attempt in range(attempts):
        dev.cmd("chat_reset", wait=0.4)
        for i in range(0, len(message), CHUNK):
            enc = base64.b64encode(message[i:i + CHUNK].encode()).decode()
            dev.cmd(f'chat_buf "b64:{enc}"', wait=0.06, idle=0.12, timeout=10)

        got = strip_logs(dev.cmd('chat_buf ""', wait=0.5, timeout=15))
        m = re.search(r"buffered (\d+) fnv ([0-9a-f]{8})", got)
        if m and int(m.group(1)) == len(want) and m.group(2) == expect:
            break
        if attempt == attempts - 1:
            raise ChatTruncated(
                f"device holds {m.group(1) if m else '?'} of {len(want)} bytes "
                f"after {attempts} attempts")
        time.sleep(0.5)

    dev.ser.reset_input_buffer()
    line = "chat_send" + (f" {chat_id}" if chat_id else "")
    dev.ser.write((line + "\r\n").encode())
    dev.ser.flush()

    buf, t0 = b"", time.time()
    while time.time() - t0 < timeout:
        n = dev.ser.in_waiting
        if n:
            buf += dev.ser.read(n)
            text = buf.decode(errors="replace")
            for _, body in REPLY_RE.findall(text):
                cleaned = _clean(body)
                if cleaned and "is working" not in cleaned:
                    sizes = PROMPT_BYTES_RE.findall(text)
                    return cleaned, time.time() - t0, (int(sizes[0]) if sizes else None)
        else:
            time.sleep(0.05)
    raise ChatTimeout(f"no reply in {timeout}s")


def set_temperature(dev, t=0.0):
    """Pin sampling temperature so a run can be repeated.

    At the provider default the same conversation stored between 69 and 92
    facts from one run to the next, which is larger than any effect these
    experiments measure, so every measured run pins it.
    """
    out = dev.cmd(f"llm_temp {t}", wait=1.0, timeout=20)
    return "temperature" in out
