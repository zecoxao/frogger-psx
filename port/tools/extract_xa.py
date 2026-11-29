#!/usr/bin/env python3
# Extract a CD-XA interleaved .STR file from a raw PSX CD image as RAW 2352-byte
# sectors (preserving the Mode2 subheader the XA audio decoder needs), and print
# a short map of its interleaved channels so you can see the layout.
#
#   python3 extract_xa.py Frogger.bin out_dir L_TUNES3.STR
#
# The port's host XA player (port_xa.c) reads the raw .STR this writes.
import sys, os

RAW = 2352
USER = 2048
HDR = 24  # sync(12)+header(4)+subheader(8) before the 2048 user bytes (Form1)

def read_user(f, lba, count=1):
    out = b""
    for i in range(count):
        f.seek((lba + i) * RAW + HDR)
        out += f.read(USER)
    return out

def u32le(b, o): return b[o] | (b[o+1] << 8) | (b[o+2] << 16) | (b[o+3] << 24)

def parse_dir(f, lba, length):
    data = read_user(f, lba, (length + USER - 1) // USER)
    entries, p = [], 0
    while p < length:
        rlen = data[p]
        if rlen == 0:
            p = ((p // USER) + 1) * USER
            if p >= length: break
            continue
        ext = u32le(data, p + 2)
        dlen = u32le(data, p + 10)
        flags = data[p + 25]
        nlen = data[p + 32]
        name = data[p + 33:p + 33 + nlen].decode("ascii", "replace")
        entries.append((name, ext, dlen, flags))
        p += rlen
    return entries

def main():
    if len(sys.argv) < 4:
        print("usage: extract_xa.py <image.bin> <out_dir> <NAME.STR>"); return 1
    img, out, want = sys.argv[1], sys.argv[2], sys.argv[3].upper()
    os.makedirs(out, exist_ok=True)
    with open(img, "rb") as f:
        pvd = read_user(f, 16)
        assert pvd[1:6] == b"CD001", "not an ISO9660 image"
        root = pvd[156:156+34]
        for name, ext, dlen, flags in parse_dir(f, u32le(root, 2), u32le(root, 10)):
            if flags & 0x02:
                continue
            base = name.split(";")[0]
            if base.upper() != want:
                continue
            # XA files are recorded with 2336-byte sector units; fall back to 2048.
            if dlen % 2336 == 0:
                nsec = dlen // 2336
            else:
                nsec = (dlen + USER - 1) // USER
            print("%s: lba=%d dlen=%d -> %d raw sectors" % (base, ext, dlen, nsec))
            chan_count = {}
            dst = os.path.join(out, base)
            with open(dst, "wb") as g:
                for i in range(nsec):
                    f.seek((ext + i) * RAW)
                    sec = f.read(RAW)
                    if len(sec) < RAW:
                        break
                    g.write(sec)
                    sub_ch = sec[17]; submode = sec[18]; coding = sec[19]
                    if submode & 0x04:  # audio
                        chan_count[sub_ch] = chan_count.get(sub_ch, 0) + 1
                    if i < 24:
                        print("  sec %3d: file=%d chan=%d submode=0x%02x coding=0x%02x" %
                              (i, sec[16], sub_ch, submode, coding))
            print("audio sectors per channel:", dict(sorted(chan_count.items())))
            # Decode the coding byte of the first audio sector of each channel.
            print("wrote", dst)
            return 0
    print("not found:", want)
    return 1

sys.exit(main())
