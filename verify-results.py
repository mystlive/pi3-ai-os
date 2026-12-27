"""Check phase 1 measurements offline with Python 3.11+."""
import csv
import re
from decimal import Decimal, ROUND_HALF_UP
from pathlib import Path

ROOT = Path(__file__).resolve().parent / "results"


def table(name):
    with (ROOT / name).open(encoding="utf-8", newline="") as f:
        return list(csv.DictReader(f))


def check(ok, reason):
    if not ok:
        raise ValueError(reason)


def check_boottimes():
    rows = table("boot.csv")
    check([x["stage"] for x in rows] == ["initial", "performance", "short", "quick", "rules"], "boot profiles")
    for row in rows:
        points = [int(row[k + "_ms"]) for k in
                  ("check_start", "check_done", "initialized", "submitted", "returned", "ready")]
        check(points == sorted(points), row["stage"])
    actual = (ROOT / "boot.log").read_text(encoding="utf8")
    for point, message in (("check_start", "Checking model"), ("check_done", "Model sample matched"),
                           ("initialized", "AI initialized"), ("submitted", "Boot probe submitted"),
                           ("returned", "Boot probe returned"), ("ready", "Terminal accepting input")):
        check(f"[pi3 {rows[-1][point + '_ms']} ms] {message}" in actual, point)
    final = int(rows[-1]["ready_ms"])
    check(f"[pi3 {final} ms] OS ready" in actual and "CPU temperature verified via AI" in actual, "boot.log")
    print(f"OS ready: {final / 1000:.3f} s; best observed: {min(int(r['ready_ms']) for r in rows)/1000:.3f} s")


def check_cpu():
    rows = table("threads.csv")
    trials = {(int(r["cap_mhz"]), int(r["threads"])): r for r in rows}
    check(len(rows) == len(trials) == 12, "missing or duplicate thread trial")
    check(sum(int(row["samples"]) for row in rows) == 140, "clock sample count")
    for cap in (600, 900, 1200):
        times = []
        for n in range(1, 5):
            row = trials[cap, n]
            secs = (Decimal(row["prefill_ms"]) + Decimal(row["eval_ms"])) / 1000
            elapsed = float(row["observed_end_s"]) - float(row["observed_start_s"])
            check(abs(elapsed - float(secs)) < 0.1, "inference interval")
            check(0 < int(row["alarm_samples"]) <= int(row["samples"]), "warning count")
            check(599000000 <= int(row["min_hz"]) <= int(row["max_hz"]) <= 601000000, "clock")
            times.append(str(secs.quantize(Decimal("0.001"), rounding=ROUND_HALF_UP)))
        print(f"{cap} MHz cap, 1..4 threads (s):", *times)
    power = table("power.csv")
    for keyboard in ("attached", "detached"):
        for test in ("session", "direct", "inference", "quiet", "silent_read"):
            rows = [r for r in power if r["keyboard"] == keyboard and r["test"] == test]
            check(len(rows) == (2 if test in ("direct", "inference") else 1), test)
            alarms = sum(int(r["alarm_samples"]) for r in rows)
            count = sum(int(r["samples"]) for r in rows)
            check(0 <= alarms <= count and count > 0, "power samples")
            print(keyboard, test, f"{alarms}/{count} ({100*alarms/count:.1f}%)")


def check_control(name, source, high, low, observations, ticks, delay):
    lines = (ROOT / (name + ".log")).read_text(encoding="utf8").splitlines()
    start = lines.index("ANSWER YES")
    check(any(l.startswith("CONFIRM ") and f"ON >= {high} C, OFF <= {low} C" in l
              for l in lines[:start]), "missing preview")
    check(any(l.startswith("TEXT auto=stopped virtualLED=OFF ") for l in lines[:start])
          and not any("auto=active" in l for l in lines[:start]), "state before approval")
    end = lines.index("TEXT Virtual LED OFF; automation stopped", start)
    led = False
    seen = {}
    changes = []
    for line in lines[start:end]:
        if not line.startswith("TEXT auto=active "):
            continue
        r = dict(re.findall(r"(\w+)=(\S+)", line))
        k, temp = int(r["ticks"]), int(r["last_mC"])
        check(r["source"] == source and int(r["on"]) == high and int(r["off"]) == low, "rule changed")
        check(r["missed"] == "0" and int(r["max_late_ms"]) <= delay, "timing")
        check(k in (len(seen), len(seen)+1) and k >= 1, "observation gap")
        if k in seen:
            check(seen[k] == (temp, r["virtualLED"]), "inconsistent duplicate")
            continue
        expected = True if temp >= high*1000 else False if temp <= low*1000 else led
        check(r["virtualLED"] == ("ON" if expected else "OFF"), f"incorrect transition at tick {k}")
        if expected != led:
            changes.append((k, temp, r["virtualLED"]))
        seen[k] = (temp, r["virtualLED"])
        led = expected
    stopped = [r for r in lines[end:] if r.startswith("TEXT auto=")]
    check(len(seen) == observations and len(stopped) >= 2, "missing trace")
    for row in stopped:
        check(row.startswith("TEXT auto=stopped virtualLED=OFF ") and
              f"ticks={ticks} missed=0 max_late_ms={delay} " in row, "stop state")
    if name == "cpu":
        times = re.findall(r"aid: rule input=87 output=11 prefill_ms=([\d.]+) eval_ms=([\d.]+)",
                           "\n".join(lines))
        check(len(times) == 1 and sum(map(Decimal, times[0])) == 25045, "rule generation time")
        print("CPU rule: 25.045 s")
        check(changes == [(1, 51540, "ON"), (11, 45622, "OFF"),
                          (30, 49388, "ON"), (39, 45622, "OFF")], "real temperature trace")
    print(name, f"{len(seen)} distinct observations, {ticks} controller ticks, max delay {delay} ms")


if __name__ == "__main__":
    check_boottimes()
    check_cpu()
    check_control("sim", "sim", 30, 27, 13, 14, 1)
    check_control("concurrent", "cpu", 30, 27, 32, 34, 4)
    check_control("cpu", "cpu", 49, 46, 60, 62, 1)
