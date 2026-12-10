#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0
"""Store an ESP Private Agents agent id and refresh token on the camera over the serial console.

    python tools/agent_token_set.py --port /dev/cu.usbmodem1201 --agent-id <agent id> token.txt
    python tools/agent_token_set.py --port /dev/cu.usbmodem1201 --status

The console line editor and the USB-serial receive buffer are 256 bytes and the
token is about 1.4 kB, so a paste never survives. This sends
"agent-token begin / add <chunk> / end" with the pacing the console needs and
checks every reply. Close idf.py monitor first: the port is exclusive.
Needs pyserial (the IDF Python environment has it).
"""
import argparse
import re
import sys
import time

try:
    import serial
except ImportError:
    sys.exit("pyserial missing: run with the ESP-IDF python environment "
             "(the one `idf.py` uses, under ~/.espressif/python_env/)")

CHUNK = 180
ANSI = re.compile(rb"\x1b\[[0-9;]*[A-Za-z]")


class Console:
    def __init__(self, port):
        self.s = serial.Serial(port, 115200, timeout=0.2)
        self.last_probe = 0.0

    def _pump(self, buf):
        d = self.s.read(4096)
        if d:
            buf += d
            if b"\x1b[6n" in d:  # the line editor probes the cursor; answer it
                self.s.write(b"\x1b[1;1R")
                self.last_probe = time.time()
        return buf

    def command(self, line, expect, timeout=8.0):
        """Send one line, return the cleaned reply text, or None if `expect` never appears."""
        buf = b""
        while time.time() - self.last_probe < 2.5:  # let the probe time out before typing
            buf = self._pump(buf)
        for ch in line + "\n":
            self.s.write(ch.encode())
            time.sleep(0.01)
        self.last_probe = time.time()
        deadline = time.time() + timeout
        buf = b""
        while time.time() < deadline:
            buf = self._pump(buf)
            text = ANSI.sub(b"", buf).decode("utf-8", "replace")
            if expect in text or "Unrecognized command" in text:
                return text
        return None


def status(con):
    reply = con.command("agent-token status", "session", timeout=10)
    if not reply:
        sys.exit("no reply from the console: is idf.py monitor still open on the port?")
    for l in reply.splitlines():
        if "refresh token :" in l or "access token" in l or "session       :" in l:
            print(" ", l.strip())
    return reply


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("token_file", nargs="?", help="file holding the refresh token (from 'Copy Refresh Token')")
    ap.add_argument("--port", required=True, help="camera console, e.g. /dev/cu.usbmodem1201")
    ap.add_argument("--status", action="store_true", help="only print the stored-token status")
    ap.add_argument("--agent-id", help="agent the camera talks to (from the agent's page in the dashboard)")
    ap.add_argument("--host", help="gateway host of your agents deployment, e.g. api.example.com (default: the firmware's)")
    a = ap.parse_args()

    con = Console(a.port)
    con.command("", "esp>", timeout=4)  # wake the prompt
    if a.host:
        reply = con.command("agent-token host " + a.host, '"status"')
        if not reply or "Agent host is now" not in reply:
            sys.exit("gateway host not stored; give a host name only (no https://), and check the firmware is current")
        print("gateway host stored")
    if a.agent_id:
        if not re.fullmatch(r"[A-Za-z0-9_-]{8,63}", a.agent_id):
            sys.exit("that does not look like an agent id (letters, digits, '-' and '_', 8 to 63 characters)")
        reply = con.command("agent-token id " + a.agent_id, '"status"')
        if not reply or "Agent id stored" not in reply:
            sys.exit("agent id not stored; is the firmware current?")
        print("agent id stored")
    if a.status or not a.token_file:
        status(con)
        return

    tok = open(a.token_file).read().strip()
    if tok.count(".") != 4 or len(tok) < 512:
        sys.exit("that does not look like a refresh token (%d chars, %d dots; expected 4 dots, over 512 chars)"
                 % (len(tok), tok.count(".")))
    chunks = [tok[i:i + CHUNK] for i in range(0, len(tok), CHUNK)]

    if not con.command("agent-token begin", "Token assembly started"):
        sys.exit("'agent-token begin' got no acknowledgement; is the firmware current?")
    sent = 0
    for n, c in enumerate(chunks, 1):
        reply = con.command("agent-token add " + c, "chars so far")
        sent += len(c)
        m = re.search(r"Token assembly: (\d+) chars", reply or "")
        if not m or int(m.group(1)) != sent:
            sys.exit("chunk %d/%d not accepted (expected %d chars so far, console said: %s)"
                     % (n, len(chunks), sent, (m.group(1) if m else "nothing")))
        print("  chunk %d/%d ok (%d chars)" % (n, len(chunks), sent))
    reply = con.command("agent-token end", '"status"')
    if not reply or "Refresh token stored" not in reply:
        sys.exit("store failed: %s" % ("\n".join(l for l in (reply or "").splitlines() if "token" in l.lower()) or "no reply"))
    print("stored %d chars" % len(tok))
    time.sleep(1)
    status(con)


if __name__ == "__main__":
    main()
