"""Test USB status and I/O with synthetic devices on Linux with a C compiler."""
import subprocess
import tempfile
from pathlib import Path


def mask(*codes):
    bits = sum(1 << code for code in codes)
    words = []
    while bits:
        words.append(format(bits % (1 << 64), "x"))
        bits >>= 64
    return " ".join(reversed(words)) or "0"


def device(number, keys, rel=(), led=(), bus="0003"):
    base = root / f"event{number}/device"
    for name, value in {
        "id/bustype": bus, "id/vendor": "0123", "id/product": "abcd",
        "capabilities/key": mask(*keys), "capabilities/rel": mask(*rel),
        "capabilities/led": mask(*led),
    }.items():
        path = base / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(value + "\n")


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    script = root / "pi3-status"
    source = Path(__file__).with_name("board").joinpath("pi3-status").read_text()
    script.write_text(source.replace("root=/sys/class/input", f"root={root}"))
    cmd = ["sh", str(script)]
    subprocess.run(["sh", "-n", str(script)], check=True)
    device(0, [28, 30, 44], bus="0005")
    device(1, [113, 114, 115])
    empty = "USB keyboard/mouse: none identified"
    assert subprocess.check_output(cmd + ["--usb"], text=True).strip() == empty
    device(2, [28, 30, 44, 63, 64, 125], led=[0, 2])
    device(3, range(272, 277), rel=[0, 1, 6, 8])
    expected = [
        "event2 USB 0123:abcd keyboard keycodes(1-255)=6 LEDs=NumLock,ScrollLock",
        "event3 USB 0123:abcd mouse axes=X,Y buttons=5(left,right,middle,side,extra) wheel=1 hwheel=1",
    ]
    assert subprocess.check_output(cmd + ["--usb"], text=True).splitlines() == expected
    with subprocess.Popen(cmd + ["--usb-watch"], stdout=subprocess.PIPE, text=True) as p:
        try:
            assert p.stdout.readline().strip() == "--- USB inputs ---"
            assert [p.stdout.readline().strip() for _ in expected] == expected
            (root / "event3").rename(root / "removed")
            assert p.stdout.readline().strip() == "--- USB inputs ---"
            assert p.stdout.readline().strip() == expected[0]
        finally:
            p.terminate()
    print("USB input tests passed")
    binary = root / "test-usb-io"
    subprocess.run(["cc", "-Wall", "-Wextra", "-Werror",
                    str(Path(__file__).with_name("test-usb-io.c")), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True, timeout=5)
