"""Capture serial output from the vinyl display (COM3) with a reset pulse.

Usage: python capture_serial.py <seconds> <outfile>
Resets the board over DTR/RTS, then timestamps and records every line.
"""
import sys
import time
import serial

PORT = "COM3"
BAUD = 115200

def main():
    secs = int(sys.argv[1]) if len(sys.argv) > 1 else 90
    out = sys.argv[2] if len(sys.argv) > 2 else "capture.log"

    ser = serial.Serial(PORT, BAUD, timeout=1)
    # Reset pulse (ESP32-S3 USB-serial-JTAG responds to DTR/RTS)
    ser.dtr = False
    ser.rts = True
    time.sleep(0.1)
    ser.rts = False
    time.sleep(0.1)
    ser.reset_input_buffer()

    t0 = time.time()
    with open(out, "w", encoding="utf-8", errors="replace") as f:
        while time.time() - t0 < secs:
            line = ser.readline()
            if not line:
                continue
            ts = time.time() - t0
            try:
                text = line.decode("utf-8", errors="replace").rstrip()
            except Exception:
                continue
            f.write(f"[{ts:8.3f}] {text}\n")
            f.flush()
    ser.close()
    print(f"captured {secs}s to {out}")

if __name__ == "__main__":
    main()