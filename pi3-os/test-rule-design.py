"""PC-only executable specification. No device, IPC or OS image changes."""
import re
import sys
from pathlib import Path


def check(text, draft):
    """Only the dedicated temperature-to-virtual-LED mode may call this."""
    # Match complete clauses. Do not delete negation, extra actions or units.
    n = r"([1-9]?[0-9])"
    en = re.fullmatch(
        rf"Turn the LED on at {n} C or above and off at {n} C or below",
        text, re.ASCII | re.IGNORECASE)
    if en:
        on, off = map(int, en.groups())
    else:
        body = re.sub(r"^(?:CPU温度が|仮想LEDを)", "", text)
        parts = body.split("、")
        if len(parts) != 2:
            return None
        values = {}
        for p in parts:
            match = re.fullmatch(
                rf"{n}(?:℃|度)(以上|以下)(?:で|なら)(?:LEDを)?(点灯|オン|消灯|オフ)(し)?", p)
            if not match:
                return None
            value, comparison, action, _ = match.groups()
            if (comparison == "以上") != (action in ("点灯", "オン")):
                return None
            values[comparison] = int(value)
        if len(values) != 2:
            return None
        on, off = values["以上"], values["以下"]
    if not 0 <= off < on <= 99:
        return None
    # Exact canonical packet: no duplicate keys, omitted fields or coercion.
    if draft != '{"on":%d,"off":%d}' % (on, off):
        return None
    return on * 1000, off * 1000


class VirtualLED:
    def __init__(self):
        self.pending = self.running = None
        self.light = False

    def propose(self, now, key, text, draft):
        self.pending = None
        rule = check(text, draft)
        if rule is None or self.running is not None:
            return False
        self.pending = (key, now + 30000, rule)
        return True

    def answer(self, now, key, answer):
        proposal, self.pending = self.pending, None
        if not proposal or key != proposal[0] or now >= proposal[1] or answer != "YES":
            return False
        self.running = proposal[2]
        self.light = False
        return True

    def stop(self):
        self.pending = self.running = None
        self.light = False

    def tick(self, now, measured_at, value):
        if self.running is None:
            return self.light
        if (type(value) is not int or not -40000 <= value <= 150000
                or not 0 <= now - measured_at < 2000):
            self.stop()
            return False
        on, off = self.running
        if value >= on:
            self.light = True
        elif value <= off:
            self.light = False
        return self.light


def replay(path):
    rows = Path(path).read_text(encoding="utf-8-sig").splitlines()
    ok = blocked = missed = 0
    for row in rows:
        if row.startswith("PASS "):
            continue
        text, details = row.split(" expected ")
        expected, draft = details.split(" draft ")
        request = text.split(" ", 1)[1]
        accepted = check(request, draft)
        if expected == "None":
            assert accepted is None, row
            blocked += 1
        elif accepted is None:
            missed += 1
        else:
            assert str(tuple(v // 1000 for v in accepted)) == expected, row
            unit = VirtualLED()
            key = (1, 1, ok + 1)
            assert unit.propose(0, key, request, draft) and not unit.light
            assert unit.answer(500, key, "YES")
            on, off = accepted
            for t, v, state in [(1000, on - 1, False), (2000, on, True),
                                (3000, off + 1, True), (4000, off, False)]:
                assert unit.tick(t, t, v) is state
            unit.stop()
            ok += 1
    assert ok + missed == 5 and blocked == 7
    print("Reviewable:", ok, "valid requests held:", missed, "invalid held:", blocked)


def exercise():
    text = "30℃以上でLEDを点灯し、27℃以下で消灯"
    draft = '{"on":30,"off":27}'
    key = (1, 2, 3)  # session, inference generation, request
    unit = VirtualLED()
    for bad in ['{}', draft + 'x', '{"on":30,"on":30,"off":27}',
                '{"on":true,"off":27}', '{"on":30,"off":0}', '{"on":27,"off":30}']:
        assert not unit.propose(0, key, text, bad)
    assert check("27℃以下で消灯、30℃以上で点灯", draft) == (30000, 27000)
    for invalid in [text+"しないで", "LEDを点灯", text+"と再起動",
                    text.replace("以上","以下"), text.replace("LED","ファン")]:
        assert not unit.propose(0, key, invalid, draft)
    for t, k, answer in [(30000, key, 'YES'), (1, key, 'NO'), (1, (1, 3, 3), 'YES'),
                          (1, (4, 2, 3), 'YES'), (1, (1, 2, 4), 'YES')]:
        assert unit.propose(0, key, text, draft)
        assert not unit.answer(t, k, answer)
        assert not unit.answer(t, key, 'YES')
    for bad_at, bad in [(6000, None), (6000, 150001), (4000, 31000), (6001, 31000)]:
        assert unit.propose(0, key, text, draft)
        assert not unit.tick(0, 0, 31000)
        assert unit.answer(1, key, "YES")
        assert not unit.answer(2, key, "YES")
        assert not unit.propose(3, key, text, draft)
        trace = [unit.tick(i*1000, i*1000, v) for i, v in
                 enumerate([29000, 30000, 28000, 27000, 31000], 1)]
        assert trace == [False, True, True, False, True]
        assert not unit.tick(6000, bad_at, bad)
        assert not unit.tick(7000, 7000, 31000)
    assert unit.propose(0, key, text, draft) and unit.answer(10, key, 'YES')
    assert unit.tick(1000, 1000, 30000)
    unit.stop()
    assert not unit.light and unit.running is None
    print("PASS packet validation, consent, hysteresis, invalid samples and stop")


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("Run with assertions enabled")
    exercise()
    if len(sys.argv) == 2:
        replay(sys.argv[1])
