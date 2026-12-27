"""Collect a boot snapshot via an existing verified OpenSSH host alias."""
import argparse
import pathlib
import re
import subprocess
import time


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--config", type=pathlib.Path)
    parser.add_argument("--host", default="pi3-ai")
    parser.add_argument("--previous", default="")
    parser.add_argument("--minutes", type=int, default=3)
    parser.add_argument("--output", type=pathlib.Path, required=True)
    args = parser.parse_args()
    if args.host.startswith("-") or args.minutes <= 0:
        parser.error("Invalid host or duration")
    cmd = ["ssh", "-T", "-o", "StrictHostKeyChecking=yes", "-o", "BatchMode=yes",
           "-o", "ConnectTimeout=5"]
    if args.config:
        cmd.extend(["-F", str(args.config)])
    cmd.extend([args.host, "sh -s"])
    probe = pathlib.Path(__file__).with_name("capture-boot.sh").read_bytes()
    deadline = time.monotonic() + args.minutes * 60
    while time.monotonic() < deadline:
        try:
            result = subprocess.run(cmd, input=probe, capture_output=True, timeout=380)
        except subprocess.TimeoutExpired:
            continue
        if result.returncode and (b"Host key verification failed" in result.stderr
                                  or b"Permission denied" in result.stderr
                                  or b"IDENTIFICATION HAS CHANGED" in result.stderr):
            raise SystemExit(result.stderr.decode(errors="replace"))
        text = result.stdout.decode("utf-8", "replace").replace("\r", "")
        boot = re.search(r"^BOOT_ID ([a-f0-9-]{36})$", text, re.M)
        if (result.returncode == 0 and boot and boot[1] != args.previous
                and text.rstrip().endswith("END " + boot[1])):
            args.output.mkdir(parents=True, exist_ok=True)
            path = args.output / ("pi3-boot-" + boot[1] + ".txt")
            if not path.exists():
                with path.open("x", encoding="utf-8", newline="\n") as handle:
                    handle.write(text)
            print(path)
            return
        time.sleep(4)
    raise SystemExit("No complete boot log. Check the SSH alias and boot ID.")


if __name__ == "__main__":
    main()
