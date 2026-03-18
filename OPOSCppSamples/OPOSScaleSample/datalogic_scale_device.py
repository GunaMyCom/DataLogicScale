"""
OPOS Scale Interactive Console
- Live weight streams continuously in background
- Type commands anytime: connect, disconnect, status, read_weight, enable_live, quit
"""

import socket
import json
import threading
import sys
import time

HOST = "127.0.0.1"
PORT = 8080

stop_event  = threading.Event()
sock_lock   = threading.Lock()
g_sock      = None   # shared persistent socket


# ---------------------------------------------------------------------------
# Terminal helpers
# ---------------------------------------------------------------------------

def clear_line():
    sys.stdout.write("\r\033[2K")
    sys.stdout.flush()

def print_weight(msg: dict):
    value  = msg.get("value", 0)
    unit   = msg.get("unit", "kg")
    stable = msg.get("stable", False)
    flag   = "\033[32mSTABLE  \033[0m" if stable else "\033[33mUNSTABLE\033[0m"
    clear_line()
    sys.stdout.write(f"  ⚖  [{flag}]  {value:.3f} {unit}\n")
    sys.stdout.write("scale> ")
    sys.stdout.flush()

def print_info(msg: str):
    clear_line()
    print(f"  ℹ  {msg}")
    sys.stdout.write("scale> ")
    sys.stdout.flush()

def print_error(msg: str):
    clear_line()
    print(f"  ✗  {msg}")
    sys.stdout.write("scale> ")
    sys.stdout.flush()

def print_ok(msg: str):
    clear_line()
    print(f"  ✓  {msg}")
    sys.stdout.write("scale> ")
    sys.stdout.flush()

def print_barcode(msg: dict):
    value = msg.get("value", "")
    clear_line()
    sys.stdout.write(f"  🔍 [BARCODE]  {value}\n")
    sys.stdout.write("scale> ")
    sys.stdout.flush()


# ---------------------------------------------------------------------------
# Send helper
# ---------------------------------------------------------------------------

def send_cmd(payload: dict) -> bool:
    global g_sock
    with sock_lock:
        if g_sock is None:
            return False
        try:
            g_sock.sendall((json.dumps(payload) + "\n").encode())
            return True
        except OSError:
            return False


# ---------------------------------------------------------------------------
# Background listener — reads everything the server pushes
# ---------------------------------------------------------------------------

def listener_thread():
    global g_sock
    buf = b""
    while not stop_event.is_set():
        with sock_lock:
            s = g_sock
        if s is None:
            time.sleep(0.1)
            continue
        try:
            s.settimeout(0.5)
            chunk = s.recv(4096)
            if not chunk:
                print_info("Server closed connection.")
                with sock_lock:
                    g_sock = None
                continue
            buf += chunk
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                line = line.strip()
                if not line:
                    continue
                try:
                    msg = json.loads(line)
                    handle_push(msg)
                except json.JSONDecodeError:
                    pass
        except socket.timeout:
            continue
        except OSError:
            continue


def handle_push(msg: dict):
    t = msg.get("type", "")
    if t == "weight":
        print_weight(msg)
    elif t == "barcode":
        print_barcode(msg)
    elif t == "status":
        print_info(msg.get("message", ""))
    elif t == "error":
        print_error(msg.get("message", ""))
    elif t == "response":
        status = msg.get("status", "")
        text   = msg.get("message", json.dumps(msg))
        if status == "success":
            print_ok(text)
        elif status == "error":
            print_error(text)
        else:
            print_info(text)


# ---------------------------------------------------------------------------
# Command handlers
# ---------------------------------------------------------------------------

def cmd_connect(profile: str):
    global g_sock
    with sock_lock:
        if g_sock is None:
            try:
                s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                s.connect((HOST, PORT))
                g_sock = s
                print_ok(f"TCP connected to {HOST}:{PORT}")
            except ConnectionRefusedError:
                print_error(f"Cannot reach {HOST}:{PORT} — is the server running?")
                return

    payload = {"command": "connect"}
    if profile:
        payload["name"] = profile
    send_cmd(payload)


def cmd_help():
    clear_line()
    print("  Commands:")
    print("    connect [profile]  — connect to scale (default: TableScale)")
    print("    disconnect         — disconnect scale")
    print("    status             — check connection status")
    print("    read_weight        — read weight once")
    print("    enable_live        — (re)enable live weight stream")
    print("    quit               — exit")
    sys.stdout.write("scale> ")
    sys.stdout.flush()


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

def main():
    global g_sock

    default_profile = "TableScale"
    if len(sys.argv) > 1:
        default_profile = sys.argv[1]

    print("=" * 50)
    print("  OPOS Scale Interactive Console")
    print(f"  Server : {HOST}:{PORT}")
    print("  Type 'help' for commands, 'quit' to exit")
    print("=" * 50 + "\n")

    # Auto-connect TCP on startup
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.connect((HOST, PORT))
        with sock_lock:
            g_sock = s
        print(f"  ✓  TCP connected to {HOST}:{PORT}")
    except ConnectionRefusedError:
        print(f"  ✗  Cannot reach {HOST}:{PORT} — server not running?")

    # Start background listener
    t = threading.Thread(target=listener_thread, daemon=True)
    t.start()

    # Auto-connect scale + enable live
    if g_sock:
        time.sleep(0.3)   # let welcome message arrive
        send_cmd({"command": "connect", "name": default_profile})
        time.sleep(0.8)   # wait for connect response
        send_cmd({"command": "enable_live"})
        time.sleep(0.2)

    print()

    # ── REPL ────────────────────────────────────────────────────────────
    while not stop_event.is_set():
        try:
            sys.stdout.write("scale> ")
            sys.stdout.flush()
            line = input().strip()
        except (EOFError, KeyboardInterrupt):
            break

        if not line:
            continue

        parts = line.split(maxsplit=1)
        cmd   = parts[0].lower()
        arg   = parts[1] if len(parts) > 1 else ""

        if cmd == "quit":
            break
        elif cmd == "connect":
            cmd_connect(arg or default_profile)
        elif cmd == "disconnect":
            send_cmd({"command": "disconnect"})
        elif cmd == "status":
            send_cmd({"command": "status"})
        elif cmd == "read_weight":
            send_cmd({"command": "read_weight"})
        elif cmd == "enable_live":
            send_cmd({"command": "enable_live"})
        elif cmd == "help":
            cmd_help()
        else:
            print_error(f"Unknown command: '{cmd}'  (type 'help')")

    # ── Shutdown ─────────────────────────────────────────────────────────
    print("\n\n  Shutting down ...")
    stop_event.set()

    with sock_lock:
        s = g_sock
        g_sock = None

    if s:
        try:
            s.sendall((json.dumps({"command": "disconnect"}) + "\n").encode())
            time.sleep(0.2)
        except OSError:
            pass
        s.close()

    t.join(timeout=2.0)
    print("  Goodbye.")


if __name__ == "__main__":
    main()