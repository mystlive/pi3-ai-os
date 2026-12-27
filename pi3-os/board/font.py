from pathlib import Path
import sys

font = bytearray(65536*32)
for line in Path('/usr/share/unifont/unifont_jp.hex').read_text().splitlines():
    code, data = line.split(':')
    pos = int(code,16)
    if pos>0xffff: continue
    glyph=bytes.fromhex(data)
    if len(glyph)==16:
        glyph=b''.join((x<<4).to_bytes(2,'big') for x in glyph)
    if len(glyph)!=32: continue
    font[pos*32:pos*32+32]=glyph
for char in '日本語CPU温度操作起動':
    if not any(font[ord(char)*32:ord(char)*32+32]):
        raise SystemExit('Missing glyph: '+char)
Path(sys.argv[1]).write_bytes(font)
