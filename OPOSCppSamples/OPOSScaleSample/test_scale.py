import socket
import json
import time

HOST = '127.0.0.1'
PORT = 8080

def read_line(sock):
    """Read one complete line (ended by \n) from socket."""
    buf = b''
    while True:
        ch = sock.recv(1)
        if not ch:
            return None
        if ch == b'\n':
            return buf.decode().strip()
        buf += ch

def send_command(sock, cmd):
    msg = json.dumps(cmd) + '\n'
    sock.sendall(msg.encode())
    time.sleep(0.3)
    line = read_line(sock)
    if line:
        try:
            parsed = json.loads(line)
            print(f"  Response: {json.dumps(parsed, indent=2)}")
            return parsed
        except json.JSONDecodeError:
            print(f"  Raw: {line}")
    return None

with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
    s.connect((HOST, PORT))
    print("Connected to scale server")

    # Read welcome message
    welcome = read_line(s)
    print(f"Server: {welcome}")

    # 1. Connect to scale
    print("\n[1] Connecting to scale...")
    send_command(s, {"action": "connect"})
    time.sleep(1)

    # 2. Check status
    print("\n[2] Checking status...")
    send_command(s, {"action": "status"})

    # 3. Enable live weight
    print("\n[3] Enabling live weight...")
    send_command(s, {"action": "enable_live"})

    # 4. Listen for live weight broadcasts
    print("\n[4] Listening for weight data (place item on scale, Ctrl+C to stop)...\n")
    s.settimeout(30)

    last_weight = None

    try:
        while True:
            line = read_line(s)
            if not line:
                print("Connection closed by server.")
                break

            try:
                data = json.loads(line)
            except json.JSONDecodeError:
                print(f"  [raw] {line}")
                continue

            msg_type = data.get('type', '')

            if msg_type == 'weight':
                weight = data.get('value', 0)
                unit   = data.get('unit', '?')
                stable = data.get('stable', False)
                status = "STABLE ✓" if stable else "unstable..."

                # Only print if weight changed
                if weight != last_weight or stable:
                    print(f"  Weight: {weight:.3f} {unit}  [{status}]")
                    last_weight = weight

            elif msg_type == 'status':
                print(f"  [status] {data.get('message', '')}")

            elif msg_type == 'error':
                print(f"  [ERROR]  {data.get('message', '')}")

            elif msg_type == 'response':
                print(f"  [resp]   status={data.get('status')} msg={data.get('message','')}")

            else:
                print(f"  [?] {line}")

    except socket.timeout:
        print("\nTimeout - no data received for 30 seconds.")
    except KeyboardInterrupt:
        print("\nStopped by user.")