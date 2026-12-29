#!/usr/bin/env python3
"""Puts your Claude API key and Wi-Fi on the Cardputer over USB. Needs pyserial (pip install pyserial).

Run it in your own terminal: what you type is hidden, is not saved on this computer, and goes only down the cable.
  python3 tools/setup.py            ask for the key and a Wi-Fi network
  python3 tools/setup.py --status   only show what is set
"""
import argparse, getpass, glob, json, sys, time
import serial


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port")
    ap.add_argument("--status", action="store_true")
    a = ap.parse_args()
    ports = [a.port] if a.port else glob.glob("/dev/cu.usbmodem*") + glob.glob("/dev/ttyACM*")
    if len(ports) != 1:
        sys.exit("No Cardputer found: is it on and plugged in?" if not ports else f"Several ports, pick one with --port: {ports}")
    s = serial.Serial()
    s.port, s.baudrate, s.timeout, s.write_timeout = ports[0], 115200, 0.5, 3
    s.dtr = s.rts = False
    s.open()

    def call(msg, wait):
        s.reset_input_buffer()
        s.write((json.dumps(msg) + "\n").encode())
        end = time.time() + wait
        while time.time() < end:
            line = s.readline().decode(errors="replace").strip()
            if line.startswith('{"app":"pocket-claude"'):
                return json.loads(line)
        return None

    # opening the port can restart the board, which then joins its Wi-Fi first
    st = next((r for r in (call({"cmd": "status"}, 3) for _ in range(15)) if r), None)
    if not st:
        sys.exit("The Cardputer does not answer: is Pocket Claude running on it?")
    print(f"Connected. API key: {'set' if st['key'] else 'missing'}, networks saved: {st['nets']}, "
          f"online: {st['online']}, model: {st['model']}, free RAM: {st['heap'] // 1024} kB")
    if a.status:
        return
    key = getpass.getpass("API key (hidden; Enter keeps the current one): ").strip()
    if key:
        r = call({"cmd": "key", "key": key}, 5)
        print("Key saved." if r and r["ok"] else "Key NOT saved: it should start with sk-ant-")
    ssid = input("Wi-Fi name (2.4 GHz; Enter to skip): ")
    if ssid:
        r = call({"cmd": "wifi", "ssid": ssid, "pass": getpass.getpass("Wi-Fi password (hidden): ")}, 5)
        print("Wi-Fi saved." if r and r["ok"] else "Wi-Fi NOT saved.")
        r = call({"cmd": "join"}, 70)
        print("Online." if r and r["online"] else "Could not get online: check the name and password.")


if __name__ == "__main__":
    main()
